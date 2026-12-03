/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <Python.h>

#include <thread>

#include <folly/Portability.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/portability/GTest.h>
#include <folly/python/iobuf_ext.h>

namespace folly::python {
namespace {

struct IOBufExtTest : public testing::Test {
  void SetUp() override {
    Py_Initialize();
    gstate_ = PyGILState_Ensure();
  }

  void TearDown() override { PyGILState_Release(gstate_); }

 protected:
  PyGILState_STATE gstate_{PyGILState_UNLOCKED};
};

// Regression test: When the executor passed to
// iobuf_from_memoryview is destroyed before the IOBuf, the free callback
// dereferences a dangling Executor* pointer.
// DISABLED: This test crashes (ASAN heap-use-after-free) until the fix lands.
TEST_F(
    IOBufExtTest, DISABLED_testFreeCallbackShouldSurviveExecutorDestruction) {
  // Create a Python bytes object to serve as the backing buffer.
  PyObject* pyBytes = PyBytes_FromStringAndSize("hello", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  std::unique_ptr<folly::IOBuf> iobuf;
  {
    // Create an executor with a limited lifetime.
    auto executor = std::make_unique<folly::ManualExecutor>();

    // Wrap the Python buffer in an IOBuf, passing the executor.
    // iobuf_from_memoryview does Py_INCREF internally.
    iobuf = iobuf_from_memoryview(
        executor.get(),
        pyBytes,
        PyBytes_AS_STRING(pyBytes),
        PyBytes_GET_SIZE(pyBytes));
    ASSERT_NE(iobuf, nullptr);
    EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

    // Executor is destroyed here while IOBuf still holds a raw pointer to it.
  }

  // Destroy the IOBuf from a thread that has never held the GIL, just like
  // the ServiceRouter fiber thread in production. Before the fix, this
  // crashed (SIGSEGV) via executor->add() on the dangling pointer. After
  // the fix, it falls through to Py_AddPendingCall.
  std::thread([&iobuf]() { iobuf.reset(); }).join();

  // Py_AddPendingCall queues the decref; flush it.
  Py_MakePendingCalls();

  // The Python object's refcount should be back to the initial value.
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback with GIL held — takes the direct Py_DECREF fast path.
TEST_F(IOBufExtTest, testFreeCallbackShouldDecrefDirectlyWhenGILHeld) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("hello", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  {
    auto iobuf = iobuf_from_memoryview(
        nullptr,
        pyBytes,
        PyBytes_AS_STRING(pyBytes),
        PyBytes_GET_SIZE(pyBytes));
    ASSERT_NE(iobuf, nullptr);
    EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);
    // IOBuf destroyed here while GIL is held — direct Py_DECREF.
  }

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback with null executor and no GIL — takes the Py_AddPendingCall /
// PyGILState_Ensure fallback path.
TEST_F(IOBufExtTest, testFreeCallbackShouldUsePendingCallWithoutExecutor) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("world", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto iobuf = iobuf_from_memoryview(
      nullptr, pyBytes, PyBytes_AS_STRING(pyBytes), PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  // Destroy from a non-GIL thread with no executor — exercises the
  // Py_AddPendingCall / PyGILState_Ensure fallback.
  std::thread([&iobuf]() { iobuf.reset(); }).join();

  // Py_AddPendingCall queues the decref; flush it.
  Py_MakePendingCalls();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback with a live executor and no GIL — exercises the
// executor->add() path when the executor is still valid.
TEST_F(IOBufExtTest, testFreeCallbackShouldScheduleDecrefOnLiveExecutor) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("test!", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto executor = std::make_unique<folly::ManualExecutor>();
  auto iobuf = iobuf_from_memoryview(
      executor.get(),
      pyBytes,
      PyBytes_AS_STRING(pyBytes),
      PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  // Destroy from a non-GIL thread — executor is alive, so it schedules
  // the Py_DECREF via executor->add().
  std::thread([&iobuf]() { iobuf.reset(); }).join();

  // The decref is queued on the executor, not yet executed.
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  // Drain the executor to run the queued Py_DECREF.
  executor->drain();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// A thread that owns a thread state but has released the interpreter lock must
// not decref inline. This is the ordinary `with nogil` shape, and it is the
// property the attached-state check exists for: a check that merely asks
// whether this thread has ever had a thread state passes here while corrupting
// the refcount.
TEST_F(IOBufExtTest, testFreeCallbackShouldDeferDecrefWhenLockReleased) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("nogil", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto executor = std::make_unique<folly::ManualExecutor>();
  auto iobuf = iobuf_from_memoryview(
      executor.get(),
      pyBytes,
      PyBytes_AS_STRING(pyBytes),
      PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  PyGILState_Release(gstate_);
  PyThreadState* saved = PyEval_SaveThread();

  // Same thread that created the buffer, but holding nothing.
  iobuf.reset();

  PyEval_RestoreThread(saved);
  gstate_ = PyGILState_Ensure();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  executor->drain();
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback when Py_AddPendingCall fails (queue full) — forces the
// PyGILState_Ensure + Py_DECREF last-resort fallback (lines 75-77).
TEST_F(IOBufExtTest, testFreeCallbackShouldAcquireGILWhenPendingCallQueueFull) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("fallback", 8);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto iobuf = iobuf_from_memoryview(
      nullptr, pyBytes, PyBytes_AS_STRING(pyBytes), PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  // Saturate the pending calls queue so the next Py_AddPendingCall returns -1.
  auto noop = +[](void*) -> int { return 0; };
  while (Py_AddPendingCall(noop, nullptr) == 0) {
  }

  // Release GIL fully so the destruction thread can acquire it via
  // PyGILState_Ensure when Py_AddPendingCall fails.
  PyGILState_Release(gstate_);
  auto* tstate = PyEval_SaveThread();

  // Destroy from a non-GIL thread. Py_AddPendingCall will fail (queue full),
  // so the callback falls back to PyGILState_Ensure + Py_DECREF.
  std::thread([&iobuf]() { iobuf.reset(); }).join();

  // Re-acquire GIL.
  PyEval_RestoreThread(tstate);
  gstate_ = PyGILState_Ensure();

  // Flush dummy pending calls.
  Py_MakePendingCalls();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback during Python finalization — skips all refcount management,
// just deletes the PyBufferData (line 49 false branch, line 81).
TEST_F(IOBufExtTest, testFreeCallbackShouldSkipDecrefDuringFinalization) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("final", 5);
  ASSERT_NE(pyBytes, nullptr);

  auto iobuf = iobuf_from_memoryview(
      nullptr, pyBytes, PyBytes_AS_STRING(pyBytes), PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);

  // Release GIL state before finalizing.
  PyGILState_Release(gstate_);

  // Begin finalization — Py_IsFinalizing() will return true.
  // pyBytes is invalidated during finalization; we cannot check refcounts.
  Py_FinalizeEx();

  // Destroy the IOBuf while Python is finalizing. The free callback should
  // see Py_IsFinalizing() == true and skip Py_DECREF, just deleting py_data.
  iobuf.reset(); // Must not crash.

  // Re-initialize Python for subsequent tests and TearDown.
  Py_Initialize();
  gstate_ = PyGILState_Ensure();
}

// A buffer wrapped by a thread with no thread state records no owner, which is
// -1 and never 0, the main interpreter's ID. Released by a thread attached to
// main, it must not be decref'd inline as if main owned it.
TEST_F(IOBufExtTest, testUnownedBufferShouldNotBeTreatedAsMainOwned) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("noowner", 7);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);
  std::unique_ptr<folly::IOBuf> iobuf;
  PyGILState_Release(gstate_);
  PyThreadState* saved = PyEval_SaveThread();
  // Nothing else runs Python meanwhile, so the wrap's incref cannot race.
  std::thread([&]() {
    iobuf =
        iobuf_from_memoryview(nullptr, pyBytes, PyBytes_AS_STRING(pyBytes), 7);
  }).join();
  PyEval_RestoreThread(saved);
  gstate_ = PyGILState_Ensure();
  ASSERT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  iobuf.reset(); // attached to main
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1)
      << "decref'd inline as if main owned it";
  Py_MakePendingCalls();
  for (auto i = Py_REFCNT(pyBytes) - initialRefcnt; i > 0; --i) {
    Py_DECREF(pyBytes);
  }
  Py_DECREF(pyBytes);
}

// Every case below this line creates a subinterpreter. The first one created
// stops CPython checking PyGILState_Check() for the rest of the runtime, which
// changes what the cases above observe when one process runs them all. Keep
// them together at the end of the file, and add cases above this line unless
// they create a subinterpreter too.

// A thread attached only to an isolated subinterpreter holds that
// interpreter's lock, not the one that owns the object, so being attached is
// not on its own a licence to decref. Without the interpreter comparison this
// loses the decrement.
#if PY_VERSION_HEX >= 0x030c0000 // >= 3.12, own-GIL subinterpreters
TEST_F(IOBufExtTest, testFreeCallbackShouldDeferDecrefFromOtherInterpreter) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("isolat", 6);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto executor = std::make_unique<folly::ManualExecutor>();
  auto iobuf = iobuf_from_memoryview(
      executor.get(),
      pyBytes,
      PyBytes_AS_STRING(pyBytes),
      PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  PyGILState_Release(gstate_);
  PyThreadState* saved = PyEval_SaveThread();

  std::thread([&iobuf]() {
    PyInterpreterConfig config = _PyInterpreterConfig_INIT;
    PyThreadState* sub = nullptr;
    ASSERT_FALSE(
        PyStatus_Exception(Py_NewInterpreterFromConfig(&sub, &config)));
    ASSERT_NE(sub, nullptr);
    // Attached, but to an interpreter that does not own the object.
    iobuf.reset();
    Py_EndInterpreter(sub);
  }).join();

  PyEval_RestoreThread(saved);
  gstate_ = PyGILState_Ensure();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  executor->drain();
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}
#endif

// After a subinterpreter, a thread whose PyGILState slot is bound but which
// has released the lock (a `with nogil` block) must defer, not decref inline.
// PyGILState_Check() reports true on this thread, so a check built on it --
// as `ScopedGILRelease` once was -- decrefs without the lock.
TEST_F(
    IOBufExtTest,
    testFreeCallbackShouldDeferDecrefWhenLockReleasedAfterSubinterpreter) {
  PyThreadState* mainState = PyThreadState_Get();
  PyThreadState* subState = Py_NewInterpreter();
  ASSERT_NE(subState, nullptr) << "subinterpreters unavailable in this build";
  Py_EndInterpreter(subState);
  PyThreadState_Swap(mainState);

  PyObject* pyBytes = PyBytes_FromStringAndSize("nogil2", 6);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);
  auto executor = std::make_unique<folly::ManualExecutor>();
  auto iobuf = iobuf_from_memoryview(
      executor.get(), pyBytes, PyBytes_AS_STRING(pyBytes), 6);
  ASSERT_NE(iobuf, nullptr);

  PyGILState_Release(gstate_);
  PyThreadState* saved = PyEval_SaveThread();
  iobuf.reset(); // this thread, slot bound, holding nothing
  PyEval_RestoreThread(saved);
  gstate_ = PyGILState_Ensure();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1)
      << "decref'd inline without the lock";
  executor->drain();
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Free callback after a subinterpreter has existed, on a thread that never had
// a thread state. CPython disables PyGILState_Check() process-wide the first
// time one is created, so the old check reported that the destroying thread
// held the interpreter lock and the decref happened inline, on a thread
// holding nothing.
TEST_F(IOBufExtTest, testFreeCallbackShouldDeferDecrefAfterSubinterpreter) {
  PyThreadState* mainState = PyThreadState_Get();
  PyThreadState* subState = Py_NewInterpreter();
  ASSERT_NE(subState, nullptr) << "subinterpreters unavailable in this build";
  Py_EndInterpreter(subState);
  PyThreadState_Swap(mainState);

  int checkOnForeignThread = -1;
  std::thread([&checkOnForeignThread]() {
    checkOnForeignThread = PyGILState_Check();
  }).join();
  ASSERT_EQ(checkOnForeignThread, 1)
      << "premise of this test: PyGILState_Check() now lies on every thread";

  PyObject* pyBytes = PyBytes_FromStringAndSize("subint", 6);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  auto executor = std::make_unique<folly::ManualExecutor>();
  auto iobuf = iobuf_from_memoryview(
      executor.get(),
      pyBytes,
      PyBytes_AS_STRING(pyBytes),
      PyBytes_GET_SIZE(pyBytes));
  ASSERT_NE(iobuf, nullptr);
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  std::thread([&iobuf]() { iobuf.reset(); }).join();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);

  executor->drain();
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// An interpreter's address can be reused once it has ended, which is why the
// owner is recorded by ID. A thread attached to a later interpreter at the same
// address must not decref an object the ended one owned.
TEST_F(IOBufExtTest, testFreeCallbackShouldNotMistakeAReusedInterpreter) {
  if (folly::kIsSanitizeAddress) {
    GTEST_SKIP() << "ASan's quarantine keeps the address from being reused";
  }
  constexpr Py_ssize_t kSize = 8192;
  PyObject* pyBytes = PyBytes_FromStringAndSize(nullptr, kSize);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);
  PyThreadState* mainState = PyThreadState_Get();
  bool reused = false;
  // Few enough rounds that the releases made at other addresses, which go to
  // pending calls, never fill the ring.
  for (int round = 0; round < 16 && !reused; ++round) {
    // Legacy subinterpreters share the main allocator, so an object wrapped
    // under one stays readable after it ends.
    PyThreadState* owner = Py_NewInterpreter();
    ASSERT_NE(owner, nullptr) << "subinterpreters unavailable in this build";
    PyInterpreterState* ownerAddress = owner->interp;
    auto iobuf = iobuf_from_memoryview(
        nullptr, pyBytes, PyBytes_AS_STRING(pyBytes), kSize);
    Py_EndInterpreter(owner);
    PyThreadState_Swap(mainState);

    PyThreadState* later = Py_NewInterpreter();
    ASSERT_NE(later, nullptr);
    reused = later->interp == ownerAddress;
    auto before = Py_REFCNT(pyBytes);
    iobuf.reset(); // attached to the later interpreter
    auto after = Py_REFCNT(pyBytes);
    Py_EndInterpreter(later);
    PyThreadState_Swap(mainState);
    if (reused) {
      EXPECT_EQ(after, before)
          << "decref'd by a later interpreter at the ended one's address";
    }
  }
  Py_MakePendingCalls();
  for (auto i = Py_REFCNT(pyBytes) - initialRefcnt; i > 0; --i) {
    Py_DECREF(pyBytes);
  }
  Py_DECREF(pyBytes);
  if (!reused) {
    // Optimized builds reuse the address on the second round; others may map
    // every interpreter afresh.
    GTEST_SKIP() << "no later interpreter reused an ended one's address";
  }
}

} // namespace
} // namespace folly::python
