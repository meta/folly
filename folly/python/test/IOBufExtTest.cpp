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

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <folly/Portability.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/portability/GTest.h>
#include <folly/python/AsyncioExecutor.h>
#include <folly/python/iobuf_ext.h>

namespace folly::python {
namespace {

struct IOBufExtTest : public testing::Test {
  void SetUp() override { gstate_ = PyGILState_Ensure(); }

  void TearDown() override { PyGILState_Release(gstate_); }

 protected:
  PyGILState_STATE gstate_{PyGILState_UNLOCKED};
};

// Regression: the free callback used to keep a raw Executor* and call add()
// on it after the loop that owned the executor had gone.
TEST_F(IOBufExtTest, testFreeCallbackShouldSurviveExecutorDestruction) {
  PyObject* pyBytes = PyBytes_FromStringAndSize("hello", 5);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  std::unique_ptr<folly::IOBuf> iobuf;
  {
    auto executor = NotificationQueueAsyncioExecutor::create();
    iobuf = iobuf_from_asyncio_memoryview(
        executor.get(),
        pyBytes,
        PyBytes_AS_STRING(pyBytes),
        PyBytes_GET_SIZE(pyBytes));
    ASSERT_NE(iobuf, nullptr);
    EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);
    // drop() runs here, and with it delete this.
  }

  std::thread([&iobuf]() { iobuf.reset(); }).join();

  Py_MakePendingCalls();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// An executor installed by setExecutorForLoop is owned by its C++ caller, not
// by the Python wrapper, so its drop() is driven from outside folly.
TEST_F(IOBufExtTest, testFreeCallbackShouldSurviveExternallyOwnedExecutor) {
  struct ExternalExecutor : public DroppableAsyncioExecutor<ExternalExecutor> {
    void add(folly::Func) override {}
    void drive() noexcept override {}
  };

  PyObject* pyBytes = PyBytes_FromStringAndSize("extern", 6);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  std::unique_ptr<folly::IOBuf> iobuf;
  {
    auto executor = ExternalExecutor::create();
    iobuf = iobuf_from_asyncio_memoryview(
        executor.get(),
        pyBytes,
        PyBytes_AS_STRING(pyBytes),
        PyBytes_GET_SIZE(pyBytes));
    ASSERT_NE(iobuf, nullptr);
    EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt + 1);
  }

  std::thread([&iobuf]() { iobuf.reset(); }).join();

  Py_MakePendingCalls();

  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

// Releases that straddle the executor's destruction. The ordering and the
// locking are both load-bearing: reading the pointer under the lock but
// enqueuing after unlocking, or invalidating only in the base destructor,
// are both wrong and are both invisible to a test that releases strictly
// before or strictly after teardown.
template <typename ExecutorT>
void raceReleaseAgainstDrop(PyGILState_STATE& gstate) {
  constexpr int kRounds = 200;
  constexpr int kBuffers = 200;

  PyObject* pyBytes = PyBytes_FromStringAndSize("race", 4);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  for (int round = 0; round < kRounds; ++round) {
    auto executor = ExecutorT::create();
    std::vector<std::unique_ptr<folly::IOBuf>> buffers;
    buffers.reserve(kBuffers);
    for (int i = 0; i < kBuffers; ++i) {
      buffers.push_back(iobuf_from_asyncio_memoryview(
          executor.get(),
          pyBytes,
          PyBytes_AS_STRING(pyBytes),
          PyBytes_GET_SIZE(pyBytes)));
    }

    std::atomic<int> released{0};
    // The releasing thread needs the GIL for the fallback decref, and the
    // pending-call queue is small, so this thread must not hold it while
    // joining.
    PyGILState_Release(gstate);
    PyThreadState* saved = PyEval_SaveThread();
    {
      std::thread releaser([&buffers, &released]() {
        for (auto& buffer : buffers) {
          buffer.reset();
          released.fetch_add(1, std::memory_order_release);
          released.notify_one();
        }
      });
      int v;
      while ((v = released.load(std::memory_order_acquire)) < kBuffers / 4) {
        released.wait(v, std::memory_order_acquire);
      }
      executor.reset(); // drop()
      releaser.join();
    }
    PyEval_RestoreThread(saved);
    gstate = PyGILState_Ensure();
    Py_MakePendingCalls();
  }

  Py_MakePendingCalls();
  // Decrefs already queued on the executor when it is destroyed are discarded
  // with its queue, so some references survive the round. That is pre-existing
  // and identical on the raw-pointer route; what must never happen is a
  // reference going missing, which is what a use-after-free here would look
  // like once the memory were reused.
  auto finalRefcnt = Py_REFCNT(pyBytes);
  EXPECT_GE(finalRefcnt, initialRefcnt);
  for (auto i = finalRefcnt - initialRefcnt; i > 0; --i) {
    Py_DECREF(pyBytes);
  }
  Py_DECREF(pyBytes);
}

// Everything the executor is handed, kept past its death so the test can run
// it and account for every reference. Without this the oracle can only be
// "nothing went missing", which cannot tell a decref discarded with the queue
// at teardown from one a live executor was asked to run and never enqueued.
struct DecrefSink {
  std::mutex mutex;
  std::vector<folly::Func> queued;
};

struct SinkExecutor : public DroppableAsyncioExecutor<SinkExecutor> {
  explicit SinkExecutor(std::shared_ptr<DecrefSink> sink)
      : sink_(std::move(sink)) {}

  void add(folly::Func func) override {
    std::lock_guard guard(sink_->mutex);
    sink_->queued.push_back(std::move(func));
  }
  void drive() noexcept override {}

 private:
  std::shared_ptr<DecrefSink> sink_;
  // Destroyed before the base destructor runs, so an invalidation that only
  // happens there is too late.
  std::vector<std::string> members_{64, std::string(64, 'x')};
};

TEST_F(IOBufExtTest, testFreeCallbackShouldRaceOwnedExecutorDrop) {
  constexpr int kRounds = 200;
  constexpr int kBuffers = 200;

  PyObject* pyBytes = PyBytes_FromStringAndSize("race", 4);
  ASSERT_NE(pyBytes, nullptr);
  auto initialRefcnt = Py_REFCNT(pyBytes);

  for (int round = 0; round < kRounds; ++round) {
    auto sink = std::make_shared<DecrefSink>();
    auto executor = SinkExecutor::create(sink);
    std::vector<std::unique_ptr<folly::IOBuf>> buffers;
    buffers.reserve(kBuffers);
    for (int i = 0; i < kBuffers; ++i) {
      buffers.push_back(iobuf_from_asyncio_memoryview(
          executor.get(),
          pyBytes,
          PyBytes_AS_STRING(pyBytes),
          PyBytes_GET_SIZE(pyBytes)));
    }

    std::atomic<int> released{0};
    PyGILState_Release(gstate_);
    PyThreadState* saved = PyEval_SaveThread();
    {
      std::thread releaser([&buffers, &released]() {
        for (auto& buffer : buffers) {
          buffer.reset();
          released.fetch_add(1, std::memory_order_release);
          released.notify_one();
        }
      });
      int v;
      while ((v = released.load(std::memory_order_acquire)) < kBuffers / 4) {
        released.wait(v, std::memory_order_acquire);
      }
      executor.reset(); // drop()
      releaser.join();
    }
    PyEval_RestoreThread(saved);
    gstate_ = PyGILState_Ensure();

    for (auto& func : sink->queued) {
      func();
    }
    Py_MakePendingCalls();
  }

  // Every reference taken is accounted for: the sink outlives the executor, so
  // nothing is discarded and the count must come back exactly.
  EXPECT_EQ(Py_REFCNT(pyBytes), initialRefcnt);
  Py_DECREF(pyBytes);
}

TEST_F(IOBufExtTest, testFreeCallbackShouldRaceNotificationQueueExecutorDrop) {
  raceReleaseAgainstDrop<NotificationQueueAsyncioExecutor>(gstate_);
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
// ASan's quarantine, or HWASan's pointer tags, keeps a reused address from
// comparing equal.
#ifndef FOLLY_SANITIZE_ADDRESS
TEST_F(IOBufExtTest, testFreeCallbackShouldNotMistakeAReusedInterpreter) {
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
#endif

// With no executor, both remaining routes reach the main interpreter, so a
// buffer another interpreter owns must be left alone rather than decref'd
// there. That includes a legacy subinterpreter sharing the main lock, which the
// fallback used to release safely: telling the two apart needs internal API,
// so it is leaked too.
void noExecutorSubOwned(PyGILState_STATE& gstate, bool legacy) {
  std::unique_ptr<folly::IOBuf> iobuf;
  PyObject* subBytes = nullptr;
  Py_ssize_t subInitial = 0;
  Py_ssize_t subAfter = -1;
  std::atomic<int> phase{0};

  PyGILState_Release(gstate);
  PyThreadState* saved = PyEval_SaveThread();

  std::thread owner([&]() {
    PyThreadState* sub = nullptr;
    PyGILState_STATE ownerGil{};
    PyThreadState* ownerMain = nullptr;
    if (legacy) {
      ownerGil = PyGILState_Ensure();
      ownerMain = PyThreadState_Get();
      sub = Py_NewInterpreter();
    } else {
#if PY_VERSION_HEX >= 0x030c0000
      PyInterpreterConfig config = _PyInterpreterConfig_INIT;
      if (PyStatus_Exception(Py_NewInterpreterFromConfig(&sub, &config))) {
        sub = nullptr;
      }
#endif
    }
    if (sub == nullptr) {
      if (legacy) {
        PyThreadState_Swap(ownerMain);
        PyGILState_Release(ownerGil);
      }
      phase.store(9, std::memory_order_release);
      phase.notify_all();
      return;
    }
    subBytes = PyBytes_FromStringAndSize("noexec", 6);
    subInitial = Py_REFCNT(subBytes);
    // No executor at all: the release goes straight to the fallback.
    iobuf = iobuf_from_memoryview(
        nullptr, subBytes, PyBytes_AS_STRING(subBytes), 6);
    phase.store(1, std::memory_order_release);
    phase.notify_all();
    PyThreadState* parked = PyEval_SaveThread();
    phase.wait(1, std::memory_order_acquire);
    PyEval_RestoreThread(parked);
    subAfter = Py_REFCNT(subBytes);
    for (auto i = subAfter; i > 0; --i) {
      Py_DECREF(subBytes);
    }
    Py_EndInterpreter(sub);
    if (legacy) {
      PyThreadState_Swap(ownerMain);
      PyGILState_Release(ownerGil);
    }
  });

  phase.wait(0, std::memory_order_acquire);
  if (phase.load(std::memory_order_acquire) == 9) {
    owner.join();
    PyEval_RestoreThread(saved);
    gstate = PyGILState_Ensure();
    FAIL() << "could not create a subinterpreter";
  }

  std::thread([&iobuf]() { iobuf.reset(); }).join();

  PyEval_RestoreThread(saved);
  gstate = PyGILState_Ensure();
  Py_MakePendingCalls();
  PyGILState_Release(gstate);
  saved = PyEval_SaveThread();

  phase.store(3, std::memory_order_release);
  phase.notify_all();
  owner.join();
  PyEval_RestoreThread(saved);
  gstate = PyGILState_Ensure();

  // Leaked rather than decref'd under an interpreter that does not own it.
  EXPECT_EQ(subAfter, subInitial + 1);
}

#if PY_VERSION_HEX >= 0x030c0000 // >= 3.12, own-GIL subinterpreters
TEST_F(IOBufExtTest, testNoExecutorSubOwnedReleaseIsNotRunInMainInterpreter) {
  noExecutorSubOwned(gstate_, /* legacy */ false);
}
#endif

TEST_F(IOBufExtTest, testNoExecutorLegacySubOwnedReleaseIsLeaked) {
  noExecutorSubOwned(gstate_, /* legacy */ true);
}

} // namespace
} // namespace folly::python

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  Py_Initialize();
  return RUN_ALL_TESTS();
}
