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

// Microbenchmarks sensitive to `Task` promise result storage: value, error,
// and stopped completions, observed via `co_await`, `co_awaitTry`, and
// `value_or_error*`.  Per-iteration work is kept minimal so that storage and
// conversion deltas are not drowned out.

#include <folly/Benchmark.h>
#include <folly/ExceptionWrapper.h>
#include <folly/Executor.h>
#include <folly/OperationCancelled.h>
#include <folly/Portability.h>
#include <folly/Try.h>

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Error.h>
#include <folly/coro/Invoke.h>
#include <folly/coro/Nothrow.h>
#include <folly/coro/ScopeExit.h>
#include <folly/coro/Task.h>
#include <folly/coro/ValueOrError.h>
#include <folly/coro/ViaIfAsync.h>
#include <folly/result/coro.h>
#include <folly/result/result.h>

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#if FOLLY_HAS_COROUTINES

using folly::coro::Task;

namespace {

// The `co_error` children reuse 1 prebuilt error, so their rows exclude
// allocating it.
const folly::exception_wrapper& errEw() {
  static const auto ew =
      folly::make_exception_wrapper<std::runtime_error>("bench error");
  return ew;
}

int gInt = 0;

FOLLY_NOINLINE Task<int> valueInt() {
  co_return 42;
}
FOLLY_NOINLINE Task<void> valueVoid() {
  co_return;
}
FOLLY_NOINLINE Task<std::string> valueString() {
  co_return std::string{"short"};
}
FOLLY_NOINLINE Task<int&> valueRef() {
  co_return gInt;
}

template <typename T>
FOLLY_NOINLINE Task<T> coError() {
  co_yield folly::coro::co_error(errEw());
}
FOLLY_NOINLINE Task<int> throwInt() {
  throw std::runtime_error("bench throw");
  co_return 0;
}
FOLLY_NOINLINE Task<int> orUnwindErrorInt() {
  // Prebuilt, like `errEw()`
  static const folly::result<int> err{
      folly::error_or_stopped{std::runtime_error{"bench error"}}};
  co_return co_await folly::or_unwind(err);
}
// `co_stopped_may_throw` converts to `co_error` of a new `OperationCancelled`,
// so it takes the same path but allocates on each completion.
FOLLY_NOINLINE Task<int> stoppedInt() {
  // Prebuilt, like `errEw()`
  static const auto ew =
      folly::make_exception_wrapper<folly::OperationCancelled>();
  co_yield folly::coro::co_error(ew);
}

FOLLY_NOINLINE Task<int> scopeExitCoErrorInt() {
  co_await folly::coro::co_scope_exit([]() -> Task<void> { co_return; });
  co_yield folly::coro::co_error(errEw());
}

// `co_nothrow` routes the child's error through `getErrorHandle`, completing
// this task with the error without a rethrow.  Rows using it run 2 coroutine
// frames per iteration.
FOLLY_NOINLINE Task<int> nothrowPropagate() {
  co_return co_await folly::coro::co_nothrow(coError<int>());
}

// `Error` means the children's `std::runtime_error`, and `Stopped` means
// `OperationCancelled`; any other error is `Unexpected`.  An empty `Try` aborts
// the run instead: `Try::exception()` throws.
enum class Outcome { Value, Error, Stopped, Unexpected };

template <typename T>
Outcome outcomeOf(const folly::Try<T>& t) {
  if (t.hasValue()) {
    return Outcome::Value;
  }
  const auto& ew = t.exception();
  if (ew.template get_exception<folly::OperationCancelled>()) {
    return Outcome::Stopped;
  }
  return ew.template get_exception<std::runtime_error>()
      ? Outcome::Error
      : Outcome::Unexpected;
}

template <typename T>
Outcome outcomeOf(const folly::result<T>& r) {
  if (r.has_value()) {
    return Outcome::Value;
  }
  if (r.has_stopped()) {
    return Outcome::Stopped;
  }
  return folly::get_exception<std::runtime_error>(r)
      ? Outcome::Error
      : Outcome::Unexpected;
}

const auto coAwaitTry = [](auto task) {
  return folly::coro::co_awaitTry(std::move(task));
};
const auto valueOrError = [](auto task) {
  return folly::coro::value_or_error(std::move(task));
};

// Times `co_await awaiter(makeTask())`.  An untimed first await checks that
// the row completes with `expected`.
template <typename Awaiter, typename MakeTask>
void loopAwait(
    size_t iters, Outcome expected, Awaiter awaiter, MakeTask makeTask) {
  folly::coro::blockingWait([&]() -> Task<void> {
    {
      folly::BenchmarkSuspender untimed;
      CHECK(outcomeOf(co_await awaiter(makeTask())) == expected);
    }
    for (size_t i = 0; i < iters; ++i) {
      folly::doNotOptimizeAway(co_await awaiter(makeTask()));
    }
  }());
}

// Runs a function added from inside a running one after that one returns, so
// a loop of executor hops neither locks nor deepens the stack.  `Task`
// rejects `QueuedImmediateExecutor`, which works the same way.  Unlike most
// executors, only for use on 1 thread.
class TrampolineExecutor final : public folly::Executor {
 public:
  void add(folly::Func f) override {
    CHECK(!next_); // The `co_viaIfAsync` rows schedule 1 step at a time
    next_ = std::move(f);
    if (std::exchange(running_, true)) {
      return;
    }
    while (next_) {
      std::exchange(next_, nullptr)();
    }
    running_ = false;
  }

 private:
  folly::Func next_;
  bool running_ = false;
};

// Like `loopAwait` with `coAwaitTry`, but awaits
// `co_withExecutor(ex, makeTask())` from a `Task` on the same executor.
// `co_viaIfAsync(TaskWithExecutor)` wraps the child in a second `Task`, which
// forwards the outcome via `co_yield co_result(co_await co_awaitTry(...))`,
// then hops back to `ex`.
template <typename MakeTask>
void loopViaIfAsync(size_t iters, Outcome expected, MakeTask makeTask) {
  TrampolineExecutor ex;
  auto ka = folly::getKeepAliveToken(ex);
  folly::coro::blockingWait(co_withExecutor(ka, [&]() -> Task<void> {
    {
      folly::BenchmarkSuspender untimed;
      CHECK(
          outcomeOf(co_await coAwaitTry(co_withExecutor(ka, makeTask()))) ==
          expected);
    }
    for (size_t i = 0; i < iters; ++i) {
      folly::doNotOptimizeAway(
          co_await coAwaitTry(co_withExecutor(ka, makeTask())));
    }
  }()));
}

template <typename MakeTask>
void loopCoAwait(size_t iters, MakeTask makeTask) {
  folly::coro::blockingWait([&]() -> Task<void> {
    for (size_t i = 0; i < iters; ++i) {
      if constexpr (std::is_void_v<folly::coro::semi_await_result_t<
                        decltype(makeTask())>>) {
        co_await makeTask();
      } else {
        folly::doNotOptimizeAway(co_await makeTask());
      }
    }
  }());
}

} // namespace

// Value completion, plain `co_await`
BENCHMARK(Value_Int_CoAwait, n) {
  loopCoAwait(n, valueInt);
}
BENCHMARK(Value_Void_CoAwait, n) {
  loopCoAwait(n, valueVoid);
}
BENCHMARK(Value_String_CoAwait, n) {
  loopCoAwait(n, valueString);
}
BENCHMARK(Value_Ref_CoAwait, n) {
  loopCoAwait(n, valueRef);
}

// Value completion, boundary awaiters
BENCHMARK(Value_Int_CoAwaitTry, n) {
  loopAwait(n, Outcome::Value, coAwaitTry, valueInt);
}
BENCHMARK(Value_Void_CoAwaitTry, n) {
  loopAwait(n, Outcome::Value, coAwaitTry, valueVoid);
}
BENCHMARK(Value_String_CoAwaitTry, n) {
  loopAwait(n, Outcome::Value, coAwaitTry, valueString);
}
BENCHMARK(Value_Int_ValueOrError, n) {
  loopAwait(n, Outcome::Value, valueOrError, valueInt);
}
BENCHMARK(Value_String_ValueOrError, n) {
  loopAwait(n, Outcome::Value, valueOrError, valueString);
}

BENCHMARK_DRAW_LINE();

// Error completion without a throw
BENCHMARK(Error_Int_CoError_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, coError<int>);
}
BENCHMARK(Error_Void_CoError_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, coError<void>);
}
BENCHMARK(Error_String_CoError_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, coError<std::string>);
}
BENCHMARK(Error_Int_CoError_ValueOrError, n) {
  loopAwait(n, Outcome::Error, valueOrError, coError<int>);
}
BENCHMARK(Error_Int_OrUnwind_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, orUnwindErrorInt);
}
BENCHMARK(Error_Int_OrUnwind_ValueOrError, n) {
  loopAwait(n, Outcome::Error, valueOrError, orUnwindErrorInt);
}
BENCHMARK(Error_Int_CoNothrow_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, nothrowPropagate);
}
// The task's error is copied for its `co_scope_exit` cleanup, which offers it
// to the awaiting coroutine's error handler before that coroutine resumes.
BENCHMARK(Error_Int_ScopeExitCoError_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, scopeExitCoErrorInt);
}

// Error completion paying 1 C++ throw per iteration, for context: the parent
// rethrows a `co_error`, or the child throws
BENCHMARK(Error_Int_CoError_CoAwaitCatch, n) {
  size_t caught = 0;
  folly::coro::blockingWait([&]() -> Task<void> {
    for (size_t i = 0; i < n; ++i) {
      try {
        folly::doNotOptimizeAway(co_await coError<int>());
      } catch (const std::runtime_error& ex) {
        folly::doNotOptimizeAway(&ex);
        ++caught;
      }
    }
  }());
  CHECK_EQ(caught, n);
}
BENCHMARK(Error_Int_Throw_CoAwaitTry, n) {
  loopAwait(n, Outcome::Error, coAwaitTry, throwInt);
}

BENCHMARK_DRAW_LINE();

// Stopped completion
BENCHMARK(Stopped_Int_CoAwaitTry, n) {
  loopAwait(n, Outcome::Stopped, coAwaitTry, stoppedInt);
}
BENCHMARK(Stopped_Int_ValueOrErrorOrStopped, n) {
  loopAwait(
      n,
      Outcome::Stopped,
      [](auto task) {
        return folly::coro::value_or_error_or_stopped(std::move(task));
      },
      stoppedInt);
}

BENCHMARK_DRAW_LINE();

// `co_invoke` wraps the lambda's `Task<int>` in a second `Task`, which
// forwards the outcome via `co_yield co_result(co_await co_awaitTry(...))`.
// `task_bench` times this only for `Task<void>`.
BENCHMARK(CoInvokeLambda_Int, n) {
  folly::coro::blockingWait([&]() -> Task<void> {
    auto lambda = [&]() -> Task<int> { co_return static_cast<int>(n); };
    for (size_t i = 0; i < n; ++i) {
      folly::doNotOptimizeAway(co_await folly::coro::co_invoke(lambda));
    }
  }());
}

BENCHMARK(ViaIfAsync_Value_Int, n) {
  loopViaIfAsync(n, Outcome::Value, valueInt);
}
BENCHMARK(ViaIfAsync_Error_Int, n) {
  loopViaIfAsync(n, Outcome::Error, coError<int>);
}

BENCHMARK(BlockingWait_Int, n) {
  for (size_t i = 0; i < n; ++i) {
    folly::doNotOptimizeAway(folly::coro::blockingWait(valueInt()));
  }
}

#endif // FOLLY_HAS_COROUTINES

int main(int argc, char** argv) {
  folly::gflags::ParseCommandLineFlags(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}
