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

/*
 *  This file serves as a helper for bridging folly::future and python
 *  asyncio.future.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/futures/Future.h>
#include <folly/python/AsyncioExecutor.h>
#include <folly/python/Weak.h>
#include <folly/python/executor.h>

namespace folly {
namespace python {

/*
 *  Lifetime contract for the bridge helpers below.
 *
 *  Only userData is kept alive here: it is Py_IncRef'd until the callback
 *  runs or the future is destroyed without completing. A null executor is
 *  rejected first: bridgeFuture and bridgeSemiFuture throw FutureNoExecutor
 *  (a RuntimeError through the `.pxd`'s `except +`) before taking that
 *  reference, and the callback never runs. The future is attached to, not
 *  awaited, so everything else its continuation touches must outlive it on its
 *  own. That covers arguments bound by reference, captured locals, and the
 *  object a member function runs on.
 *
 *  A parameter declared `&`, `&&` or `const&` binds a reference, so a caller
 *  that passes a local must instead let the callee take it by value; in Cython
 *  a `cdef` local lives in the enclosing function's frame (or its coroutine
 *  closure) and is freed when that function returns or the coroutine is
 *  cancelled, which can precede the continuation. An object the continuation
 *  needs, including the one a member function runs on, must be kept alive by
 *  the caller, for example by putting it in userData.
 *
 *  The callback must not throw: it runs in a `.then` continuation whose future
 *  is discarded, so its exception is swallowed and a Python future it has not
 *  resolved stays pending. In a Cython `cdef` callback a Python exception is
 *  reported as unraisable, but a C++ exception from a call not declared
 *  `except +` still escapes.
 */
template <typename T>
void bridgeFuture(
    folly::Executor* executor,
    folly::Future<T>&& futureFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  // Unlike SemiFuture::via, Future::via accepts a null executor, and the
  // callback would then run on whichever thread completes the future, without
  // the GIL.
  detail::requireExecutor(executor);
  // We are handing over a pointer to a python object to c++ and need
  // to make sure it isn't removed by python in that time.
  Py_IncRef(userData);
  auto guard = folly::makeGuard([=] { Py_DecRef(userData); });
  // Handle the lambdas for cython
  // run callback from our Q
  futureFrom.via(executor).then(
      [callback = std::move(callback), userData, guard = std::move(guard)](
          folly::Try<T>&& res) mutable {
        // This will run from inside the gil, called by the asyncio add_reader
        callback(std::move(res), userData);
        // guard goes out of scope here, and its stored function is called
      });
}

template <typename T>
void bridgeFuture(
    folly::Future<T>&& futureFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  bridgeFuture(
      getExecutor(), std::move(futureFrom), std::move(callback), userData);
}

template <typename T>
void bridgeSemiFuture(
    folly::Executor* executor,
    folly::SemiFuture<T>&& semiFutureFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  folly::Future<T> futureFrom = std::move(semiFutureFrom).via(executor);
  bridgeFuture(executor, std::move(futureFrom), std::move(callback), userData);
}

template <typename T>
void bridgeSemiFuture(
    folly::SemiFuture<T>&& semiFutureFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  bridgeSemiFuture(
      getExecutor(), std::move(semiFutureFrom), std::move(callback), userData);
}

} // namespace python
} // namespace folly
