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

#include <folly/coro/Coroutine.h>

#if FOLLY_HAS_COROUTINES

namespace folly::coro {

/// `movable_task` is a coroutine whose task can be moved, stored, and awaited
/// later.  That is also its hazard: the task does not keep alive anything its
/// coroutine refers to.  Reference and pointer arguments, `this`, and lambda
/// captures by reference must outlive the task, which is easy to break once the
/// task is stored, passed along, or started later.  Prefer `now_task`, which
/// must be awaited in the expression that creates it, so those references stay
/// valid; see `Task.h` and `safe/NowTask.h`.
template <typename T = void>
class movable_task;

/// `Task` is the deprecated name for `movable_task`. DO NOT USE IN NEW CODE.
template <typename T = void>
using Task = movable_task<T>;

/// A `movable_task` bound to an executor, as returned by `co_withExecutor`.
/// It has the same lifetime hazard: it keeps nothing its coroutine refers to
/// alive, so reference and pointer arguments, `this`, and lambda captures by
/// reference must outlive it, including after it is started or stored.
template <typename T = void>
class movable_task_with_executor;

/// `TaskWithExecutor` is the deprecated name for `movable_task_with_executor`.
/// DO NOT USE IN NEW CODE.
template <typename T = void>
using TaskWithExecutor = movable_task_with_executor<T>;

} // namespace folly::coro

#endif // FOLLY_HAS_COROUTINES
