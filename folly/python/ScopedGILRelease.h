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

#pragma once

#include <folly/python/Weak.h>

#if defined(__APPLE__)
#include <TargetConditionals.h> // @manual
#endif

namespace folly::python {

#if defined(__APPLE__) && (TARGET_OS_SIMULATOR || TARGET_OS_IPHONE)
// Apple mobile OSes ship no Python interpreter; there is no GIL to release.
// The class below requires it.
#else
/**
 * RAII helper to release the Python GIL for the duration of a scope.
 * Releases only if the current thread holds the GIL (in free-threaded builds,
 * is attached); otherwise it does nothing. Safe to use in code that may or may
 * not be called from Python, including non-Python threads in services that
 * embed Python (e.g., C++ services receiving Thrift RPCs that also link Python
 * for subinterpreters or other purposes).
 *
 * Example usage:
 *   void expensiveBlockingOperation() {
 *     ScopedGILRelease gilRelease;
 *     // GIL is released here, allowing other Python threads to run
 *     doBlockingIO();
 *   } // GIL is automatically reacquired when gilRelease goes out of scope
 */
class ScopedGILRelease {
 public:
  ScopedGILRelease() : tState_(holdsGIL() ? PyEval_SaveThread() : nullptr) {}

  ~ScopedGILRelease() {
    if (tState_) {
#if defined(__GLIBC__)
      try {
        PyEval_RestoreThread(tState_);
      } catch (...) {
        // Before 3.14, CPython ends any thread other than the finalizing one
        // that re-takes a GIL once finalization has begun, with `pthread_exit`,
        // whose unwind cannot leave this destructor and so aborts the process.
        // The only unwind that can reach here is glibc's forced unwind
        // (`pthread_exit` or thread cancellation). Park the thread for good
        // instead, as CPython itself does from 3.14 (gh-87135).
        for (;;) {
          pause();
        }
      }
#else
      PyEval_RestoreThread(tState_);
#endif
    }
  }

  ScopedGILRelease(const ScopedGILRelease&) = delete;
  ScopedGILRelease& operator=(const ScopedGILRelease&) = delete;
  ScopedGILRelease(ScopedGILRelease&&) = delete;
  ScopedGILRelease& operator=(ScopedGILRelease&&) = delete;

 private:
  static bool holdsGIL() {
#if PY_VERSION_HEX >= 0x030e0000 // >= 3.14
    // Once finalization begins only the finalizing thread can be attached,
    // and it can re-take the GIL like any other time.
    return attachedThreadState() != nullptr;
#elif PY_VERSION_HEX >= 0x030c0000 // >= 3.12
    // Any other thread that re-takes a GIL after finalization begins is made
    // to exit, so do not release then. The helper goes first because it is
    // the check that tolerates Python not being linked.
    return (attachedThreadState() != nullptr) && (Py_IsInitialized() != 0) &&
        !Py_IsFinalizing();
#else
    // The helper cannot tell a thread attached through a thread state other
    // than its `PyGILState` one, which may release, from one that has
    // released the GIL; no API can without reading another thread's state.
    // These checks keep releasing for the former and, once a subinterpreter
    // has existed, also accept the latter, which then fails in
    // `PyEval_SaveThread()`.
    return isLinked() && (Py_IsInitialized() != 0) && !Py_IsFinalizing() &&
        (PyGILState_GetThisThreadState() != nullptr) &&
        (PyGILState_Check() != 0);
#endif
  }

  PyThreadState* tState_;
};

#endif // Apple mobile OSes ship no Python interpreter

} // namespace folly::python
