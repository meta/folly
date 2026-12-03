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

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>

#include <folly/python/AsyncioExecutor.h>
#include <folly/python/Weak.h>
#include <folly/python/iobuf_ext.h>

#if defined(__APPLE__)
#include <TargetConditionals.h> // @manual
#endif

namespace folly::python {

#if defined(__APPLE__) && (TARGET_OS_SIMULATOR || TARGET_OS_IPHONE)
// Apple mobile OSes ship no Python interpreter; the definition below
// requires it. The buffer-copy helpers after it stay available.
#else

namespace {

struct PyBufferData {
  // At most one of these is set. `weakHandle` is the safe form: it survives its
  // executor and reports that it has gone. `executor` is the raw form kept for
  // callers that guarantee their executor outlives the buffer.
  std::shared_ptr<AsyncioExecutorWeakHandle> weakHandle;
  folly::Executor* executor{nullptr};
  PyObject* py_object{nullptr};
  // The interpreter the buffer was wrapped under, by ID rather than address:
  // once an interpreter ends, a later one can be allocated where it was. A
  // thread attached to a different one holds that interpreter's lock, not
  // this object's. CPython never reuses an ID while its runtime is live, fork
  // children included: IDs come from a counter that only increases, and a
  // child keeps it while deleting every interpreter but the main one. Only
  // `Py_Initialize()` after `Py_Finalize()` starts again from 0, and an object
  // left over from a finalized runtime cannot be released safely by any path.
  int64_t interpId{-1};
};

// False when no executor is available any more, so the caller must fall back.
bool scheduleDecref(const PyBufferData& py_data, PyObject* pyObject) {
  auto decref = [pyObject]() {
    if (!Py_IsFinalizing()) {
      PyGILState_STATE gil_state = PyGILState_Ensure();
      Py_DECREF(pyObject);
      PyGILState_Release(gil_state);
    }
  };

  if (py_data.weakHandle) {
    std::lock_guard guard(py_data.weakHandle->mutex);
    if (auto* executor = py_data.weakHandle->executor) {
      executor->add(std::move(decref));
      return true;
    }
    return false;
  }

  if (py_data.executor != nullptr) {
    py_data.executor->add(std::move(decref));
    return true;
  }

  return false;
}

void releasePyBuffer(void* /* buf */, void* userData) {
  auto* py_data = (PyBufferData*)userData;
  auto* pyObject = py_data->py_object;
  // First of all make sure python is not finalizing, in that case don't
  // bother taking care of memory the process is about to die anyway.
  if (!Py_IsFinalizing()) {
    // Only a thread attached to the interpreter that owns the object may
    // decref it inline. `PyGILState_Check()` cannot tell: CPython stops
    // checking once any subinterpreter has been created and then reports true
    // on every thread.
    if (isAttachedToInterpreter(py_data->interpId)) {
      // if we have the GIL, we can just decref the object.
      Py_DECREF(pyObject);
    } else if (!scheduleDecref(*py_data, pyObject)) {
      // No executor. Both remaining routes reach the main interpreter --
      // Py_AddPendingCall runs only there, and PyGILState_Ensure attaches
      // there -- so neither can release an object another interpreter owns.
      if (py_data->interpId !=
          PyInterpreterState_GetID(PyInterpreterState_Main())) {
        delete py_data;
        return;
      }
      // The task must take the GIL itself: deallocating without it is
      // undefined behavior (faults on Windows).
      /*
        This is the last ditch effort. We don't have the GIL and we have
        no asyncio executor.  In this case we will attempt to use the
        pendingCall interface to cpython.  This is likely to fail under
        heavy load due to lock contention.
      */
      int ret = Py_AddPendingCall(
          [](void* userData1) {
            Py_DECREF((PyObject*)userData1);
            return 0;
          },
          (void*)pyObject);
      if (ret == -1) {
        // That failed, we are out of options
        // Grab the gil and decref the object
        // This is better than leaking memory
        PyGILState_STATE gil_state = PyGILState_Ensure();
        Py_DECREF(pyObject);
        PyGILState_Release(gil_state);
      }
    }
  }
  delete py_data;
}

std::unique_ptr<folly::IOBuf> takeOwnershipOfPyBuffer(
    PyBufferData* py_data, PyObject* py_object, void* buf, uint64_t length) {
  Py_INCREF(py_object);
  py_data->py_object = py_object;
  // -1 only if a caller ever wraps while unattached: no thread matches it, so
  // the decref is never made inline.
  PyThreadState* tstate = attachedThreadState();
  py_data->interpId = tstate != nullptr
      ? PyInterpreterState_GetID(PyThreadState_GetInterpreter(tstate))
      : -1;
  return folly::IOBuf::takeOwnership(buf, length, releasePyBuffer, py_data);
}

} // namespace

std::unique_ptr<folly::IOBuf> iobuf_from_memoryview(
    folly::Executor* executor,
    PyObject* py_object,
    void* buf,
    uint64_t length) {
  auto* pyUserData = new PyBufferData();
  pyUserData->executor = executor;
  return takeOwnershipOfPyBuffer(pyUserData, py_object, buf, length);
}

std::unique_ptr<folly::IOBuf> iobuf_from_asyncio_memoryview(
    AsyncioExecutor* executor,
    PyObject* py_object,
    void* buf,
    uint64_t length) {
  auto* pyUserData = new PyBufferData();
  if (executor != nullptr) {
    pyUserData->weakHandle = executor->weakHandle();
  }
  return takeOwnershipOfPyBuffer(pyUserData, py_object, buf, length);
}

#endif // Apple mobile OSes ship no Python interpreter

std::unique_ptr<folly::IOBuf> iobuf_copy_from_buffer(
    const void* buf, std::size_t length) {
  // Create an IOBuf that OWNS a copy of the data. Unlike
  // iobuf_from_memoryview (which shares the Python buffer via Py_INCREF),
  // this function copies data into IOBuf-managed memory. Use this when the
  // IOBuf may outlive the Python buffer (e.g., thrift transport retains the
  // IOBuf after the Python caller has dropped its references).
  auto iobuf = folly::IOBuf::create(length);
  std::memcpy(iobuf->writableData(), buf, length);
  iobuf->append(length);
  return iobuf;
}

std::unique_ptr<folly::IOBuf> create_iobuf(std::size_t capacity) {
  return folly::IOBuf::create(capacity);
}

} // namespace folly::python
