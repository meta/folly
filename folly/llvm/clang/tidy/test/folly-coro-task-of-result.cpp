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

// RUN: %check_clang_tidy -check-suffixes=,TRY %s folly-coro-task-of-result %t -- -- -std=c++20
// RUN: %check_clang_tidy -check-suffixes=,EXPECTED %s folly-coro-task-of-result %t -- \
// RUN:   -config="{CheckOptions: {folly-coro-task-of-result.ValueOrErrorTypes: 'folly::result;folly::Expected'}}" \
// RUN:   -- -std=c++20

// `tupleOfResults()` checks that a nested `result` doesn't trigger a warning.
// LLVM 21's `check_clang_tidy.py` passes `-nostdinc++`, hiding `<tuple>`.
namespace std {
template <typename... T>
class tuple {};
} // namespace std

namespace folly {
template <typename T>
class result {};
template <typename T>
class Try {};
template <typename T, typename E>
class Expected {};

namespace coro {
template <typename T = void>
class movable_task {};
template <typename T = void>
using Task = movable_task<T>;
template <typename T>
class now_task {};
template <typename T>
using NowTask = now_task<T>;
enum class safe_alias { maybe_value };
template <safe_alias, typename T>
class safe_task {};
template <typename T>
using value_task = safe_task<safe_alias::maybe_value, T>;
template <typename T = void>
class movable_task_with_executor {};
template <typename T = void>
using TaskWithExecutor = movable_task_with_executor<T>;
template <typename T>
class now_task_with_executor {};
template <safe_alias, typename T>
class safe_task_with_executor {};
} // namespace coro
} // namespace folly

using folly::result;
using folly::coro::Task;

Task<result<int>> declared();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'movable_task' can throw or return an error in 'result'; remove the wrapper and let the task propagate errors [folly-coro-task-of-result]
// The definition must not repeat the warning on the declaration.
Task<result<int>> declared() {
  return {};
}

// The warning names the classes behind direct aliases of the task or value.
folly::coro::NowTask<result<int>> nowTask();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'now_task' can throw or return an error in 'result'
folly::coro::value_task<result<int>> valueTask();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'safe_task' can throw or return an error in 'result'
// A typo in `TaskTypes` can disable warnings for just one executor variant.
folly::coro::TaskWithExecutor<result<int>> taskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'movable_task_with_executor' can throw or return an error in 'result'
folly::coro::now_task_with_executor<result<int>> nowTaskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'now_task_with_executor' can throw or return an error in 'result'
folly::coro::safe_task_with_executor<folly::coro::safe_alias::maybe_value, result<int>> safeTaskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'safe_task_with_executor' can throw or return an error in 'result'
using IntResult = result<int>;
Task<IntResult> innerAlias();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'movable_task' can throw or return an error in 'result'

// An alias for the whole type gets one warning, regardless of its uses.
using RTask = Task<result<int>>;
// CHECK-MESSAGES: :[[@LINE-1]]:7: warning: awaiting 'movable_task' can throw or return an error in 'result'
RTask viaAlias();
template <typename T>
using RTaskOf = Task<result<T>>;
// CHECK-MESSAGES: :[[@LINE-1]]:7: warning: awaiting 'movable_task' can throw or return an error in 'result'
RTaskOf<int> viaAliasTemplate();
// The check must follow `Id` to `RTask` to avoid a second warning here.
template <typename T>
using Id = T;
Id<RTask> viaGenericAliasOfRTask();

// Only `generic` declares a task of `result`. Instantiating `passThrough`
// with `result<int>` must not introduce a warning.
template <typename T>
Task<result<T>> generic() {
  return {};
}
// CHECK-MESSAGES: :[[@LINE-3]]:1: warning: awaiting 'movable_task' can throw or return an error in 'result'
template <typename T>
Task<T> passThrough() {
  return {};
}
void instantiate() {
  generic<int>();
  passThrough<result<int>>();
}

auto lambda = []() -> Task<result<int>> { return {}; };
// CHECK-MESSAGES: :[[@LINE-1]]:23: warning: awaiting 'movable_task' can throw or return an error in 'result'

// The derived method must not repeat the warning, even without `override`.
struct Base {
  virtual Task<result<int>> method();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: awaiting 'movable_task' can throw or return an error in 'result'
  // `virtual ... final` can introduce a method.
  virtual Task<result<int>> newFinal() final;
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: awaiting 'movable_task' can throw or return an error in 'result'
};
struct Derived : Base {
  Task<result<int>> method();
};
template <typename B>
struct DependentDerived : B {
  Task<result<int>> method() override;
  Task<result<int>> other() final;
};

// Only `lvalueRef` warns. Without `result`, the other two tasks would return
// rvalue references, which `TaskPromise` rejects.
Task<result<int&&>> rvalueRef();
template <typename T>
Task<result<T&&>> dependentRvalueRef();
Task<result<int&>> lvalueRef();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: awaiting 'movable_task' can throw or return an error in 'result'

// Neither declaration explicitly returns a task whose value is a `result`.
Task<std::tuple<result<int>>> tupleOfResults();
auto deduced() {
  return Task<result<int>>{};
}

// The second run replaces `Try` with `Expected` in `ValueOrErrorTypes`.
// Appending to the defaults would warn on `taskOfTry` in both runs.
Task<folly::Try<int>> taskOfTry();
// CHECK-MESSAGES-TRY: :[[@LINE-1]]:1: warning: awaiting 'movable_task' can throw or return an error in 'Try'
Task<folly::Expected<int, int>> taskOfExpected();
// CHECK-MESSAGES-EXPECTED: :[[@LINE-1]]:1: warning: awaiting 'movable_task' can throw or return an error in 'Expected'
