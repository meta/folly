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

// RUN: %check_clang_tidy %s folly-coro-task-of-result %t -- -- -std=c++20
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
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'movable_task' and its 'result' value can report errors; remove the 'result' wrapper and let the task propagate errors [folly-coro-task-of-result]
// The definition must not repeat the warning on the declaration.
Task<result<int>> declared() {
  return {};
}

// The warning names the classes behind direct aliases of the task or value.
folly::coro::NowTask<result<int>> nowTask();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'now_task' and its 'result' value
folly::coro::value_task<result<int>> valueTask();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'safe_task' and its 'result' value
// A typo in `TaskTypes` can disable warnings for just one executor variant.
folly::coro::TaskWithExecutor<result<int>> taskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'movable_task_with_executor' and its 'result' value
folly::coro::now_task_with_executor<result<int>> nowTaskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'now_task_with_executor' and its 'result' value
folly::coro::safe_task_with_executor<folly::coro::safe_alias::maybe_value, result<int>> safeTaskWithExecutor();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'safe_task_with_executor' and its 'result' value
using IntResult = result<int>;
Task<IntResult> innerAlias();
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'movable_task' and its 'result' value

// An alias for the whole type gets one warning, regardless of its uses.
using RTask = Task<result<int>>;
// CHECK-MESSAGES: :[[@LINE-1]]:7: warning: both 'movable_task' and its 'result' value
RTask viaAlias();
template <typename T>
using RTaskOf = Task<result<T>>;
// CHECK-MESSAGES: :[[@LINE-1]]:7: warning: both 'movable_task' and its 'result' value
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
// CHECK-MESSAGES: :[[@LINE-3]]:1: warning: both 'movable_task' and its 'result' value
template <typename T>
Task<T> passThrough() {
  return {};
}
void instantiate() {
  generic<int>();
  passThrough<result<int>>();
}

auto lambda = []() -> Task<result<int>> { return {}; };
// CHECK-MESSAGES: :[[@LINE-1]]:23: warning: both 'movable_task' and its 'result' value

// The derived method must not repeat the warning, even without `override`.
struct Base {
  virtual Task<result<int>> method();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: both 'movable_task' and its 'result' value
  // `virtual ... final` can introduce a method.
  virtual Task<result<int>> newFinal() final;
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: both 'movable_task' and its 'result' value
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
// CHECK-MESSAGES: :[[@LINE-1]]:1: warning: both 'movable_task' and its 'result' value can report errors

// Neither declaration explicitly returns a task whose value is a `result`.
Task<std::tuple<result<int>>> tupleOfResults();
auto deduced() {
  return Task<result<int>>{};
}

// The second run adds only `Expected` to the default list.
Task<folly::Try<int>> taskOfTry();
Task<folly::Expected<int, int>> taskOfExpected();
// CHECK-MESSAGES-EXPECTED: :[[@LINE-1]]:1: warning: both 'movable_task' and its 'Expected' value
