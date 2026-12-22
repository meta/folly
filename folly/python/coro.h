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
 *  This file serves as a helper for bridging folly::coro::movable_task and
 * python asyncio.future.
 */

#pragma once

#include <folly/CancellationToken.h>
#include <folly/Executor.h>
#include <folly/Portability.h>
#include <folly/coro/Task.h>
#include <folly/python/AsyncioExecutor.h>
#include <folly/python/Weak.h>
#include <folly/python/executor.h>

#if FOLLY_HAS_COROUTINES

namespace folly {
namespace python {

/*
 *  Lifetime contract for the bridge helpers below.
 *
 *  Only userData is kept alive here: it is Py_IncRef'd until the callback
 *  runs or the task is destroyed unrun. A null executor is rejected first:
 *  bridgeCoroTask throws FutureNoExecutor (a RuntimeError through the
 *  `.pxd`'s `except +`) before taking that reference, and the callback never
 *  runs. The task or future is started, not awaited, so everything else it
 *  touches must outlive it on its own. That covers arguments bound by
 *  reference, captured locals, and the object a member coroutine runs on.
 *
 *  A coroutine parameter declared `&`, `&&` or `const&` stores a reference in
 *  the coroutine frame, so an argument passed by reference must outlive the
 *  task. A caller that passes a local needs a coroutine that takes that
 *  parameter by value; in Cython a `cdef` local lives in the enclosing
 *  function's frame (or its coroutine closure) and is freed when that function
 *  returns or the coroutine is cancelled, before the task's first read. An
 *  object a member coroutine needs, including the one it runs on, must be kept
 *  alive by the caller, for example by putting it in userData.
 *
 *  The callback must not throw. bridgeCoroTask starts the task with
 *  TaskWithExecutor::start, whose startImpl catches an exception that escapes
 *  the callback and calls the callback again with that exception, so a
 *  throwing callback runs twice. A callback that resolves an asyncio Future
 *  must check future.done() first: the Future may have been cancelled while
 *  the task ran, and set_result or set_exception on it then raises
 *  InvalidStateError, which a nanobind or pybind11 callback turns into a C++
 *  exception. A Python exception raised in a Cython `cdef` callback is
 *  reported as unraisable and does not reach C++, but a C++ exception from a
 *  call declared without `except +` (for example `Try.value()` on a failed
 *  result) still propagates through it.
 */
template <typename T>
void bridgeCoroTask(
    folly::Executor* executor,
    folly::coro::movable_task<T>&& coroFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData,
    folly::CancellationToken&& cancellationToken) {
  // co_withExecutor only DCHECKs the executor; a null one would be
  // dereferenced when the task is first scheduled.
  detail::requireExecutor(executor);
  // We are handing over a pointer to a python object to c++ and need
  // to make sure it isn't removed by python in that time.
  Py_IncRef(userData);
  auto guard = folly::makeGuard([=] { Py_DecRef(userData); });
  co_withExecutor(executor, std::move(coroFrom))
      .start(
          [callback = std::move(callback), userData, guard = std::move(guard)](
              folly::Try<T>&& result) mutable {
            callback(std::move(result), userData);
          },
          std::move(cancellationToken));
}

template <typename T>
void bridgeCoroTask(
    folly::Executor* executor,
    folly::coro::movable_task<T>&& coroFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  bridgeCoroTask(
      executor,
      std::move(coroFrom),
      std::move(callback),
      userData,
      folly::CancellationToken());
}

template <typename T>
void bridgeCoroTask(
    folly::coro::movable_task<T>&& coroFrom,
    folly::Function<void(folly::Try<T>&&, PyObject*)> callback,
    PyObject* userData) {
  bridgeCoroTask(
      getExecutor(), std::move(coroFrom), std::move(callback), userData);
}

} // namespace python
} // namespace folly

#endif
