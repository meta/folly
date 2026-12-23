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

#include <source_location>

#include <folly/Benchmark.h>
#include <folly/ExceptionWrapper.h>
#include <folly/result/immortal_rich_error.h>
#include <folly/result/rich_error.h>
#include <folly/result/rich_exception_ptr.h>
#include <folly/result/test/benchmark_common.h>

#include <vector>

#if FOLLY_HAS_RESULT

namespace folly::test {

TEST(RichExceptionPtrBench, benchmarksDoNotCrash) {
  runBenchmarksAsTest();
}

struct MyErr : rich_error_base {
  std::source_location sl_;
  explicit constexpr MyErr(std::source_location sl) : sl_{sl} {}
  explicit constexpr MyErr(const std::source_location* sl) : sl_{*sl} {}
  std::source_location source_location() const noexcept override { return sl_; }
  // As noted in the `rich_error_with_partial_message` doc, using the default
  // `partial_message()` implementation makes `dynamic_cast` slower.  Since the
  // benchmark's goal is to model realistic usage, let's not pay that cost
  // here.  The above doc discusses available tradeoffs.
  const char* partial_message() const noexcept override { return "MyErr"; }
  using folly_get_exception_hint_types = rich_error_hints<MyErr>;
};

// Public base that is neither rich nor `std::exception`, e.g. a category tag
struct ErrMixin {};
struct MixinErr : MyErr, ErrMixin {
  using MyErr::MyErr;
  using folly_get_exception_hint_types = rich_error_hints<MixinErr>;
};

// Rich error unrelated to `MyErr` for testing `get_exception` "misses".
struct OtherErr : rich_error_base {
  using folly_get_exception_hint_types = rich_error_hints<OtherErr>;
  // Per above, speeds up some of the "falls back to RTTI" benchmarks.
  const char* partial_message() const noexcept override { return "OtherErr"; }
};

FOLLY_ALWAYS_INLINE auto bench_copy_and_compare(size_t iters, auto ep) {
  folly::BenchmarkSuspender suspender;
  bool all_same = true;
  suspender.dismissing([&] {
    while (iters--) {
      auto epCopy = ep;
      folly::compiler_must_not_predict(epCopy);
      all_same = all_same && (ep == epCopy);
    }
  });
  CHECK(all_same);
}

FOLLY_ALWAYS_INLINE void bench_compare_equal(size_t iters, auto lhs, auto rhs) {
  folly::BenchmarkSuspender suspender;
  bool all_same = true;
  suspender.dismissing([&] {
    while (iters--) {
      folly::compiler_must_not_predict(lhs);
      folly::compiler_must_not_predict(rhs);
      all_same = all_same && (lhs == rhs);
    }
  });
  CHECK(all_same);
}

BENCHMARK(copyAndCompare_exceptionWrapper, n) {
  bench_copy_and_compare(
      n,
      make_exception_wrapper<rich_error<MyErr>>(
          std::source_location::current()));
}

BENCHMARK(copyAndCompare_dynamicRichExceptionPtr, n) {
  bench_copy_and_compare(
      n,
      rich_exception_ptr{rich_error<MyErr>{std::source_location::current()}});
}

BENCHMARK(copyAndCompare_immortalRichExceptionPtr, n) {
  static constexpr auto sl = std::source_location::current();
  bench_copy_and_compare(n, immortal_rich_error<MyErr, &sl>.ptr());
}

BENCHMARK(compare_immortalLhs_ownedRhsRichExceptionPtr, n) {
  static constexpr auto sl = std::source_location::current();
  const auto immortal = immortal_rich_error<MyErr, &sl>.ptr();
  const auto owned = rich_exception_ptr::from_exception_ptr_slow(
      immortal.to_exception_ptr_slow());
  bench_compare_equal(n, immortal, owned);
}

BENCHMARK(compare_ownedLhs_immortalRhsRichExceptionPtr, n) {
  static constexpr auto sl = std::source_location::current();
  const auto immortal = immortal_rich_error<MyErr, &sl>.ptr();
  const auto owned = rich_exception_ptr::from_exception_ptr_slow(
      immortal.to_exception_ptr_slow());
  bench_compare_equal(n, owned, immortal);
}

BENCHMARK_DRAW_LINE();

static constexpr auto src_loc = std::source_location::current();

// The `reingest` rows convert `std::exception_ptr` back into
// `rich_exception_ptr`. Suspending the timer around each few-ns conversion
// makes folly's overhead compensation over-subtract, so this suspends only
// once per run: to make `iters` inputs, and to check and destroy the outputs.
template <typename Ex>
FOLLY_ALWAYS_INLINE void bench_reingest_exception(size_t iters, auto makeEptr) {
  folly::BenchmarkSuspender suspender;
  std::vector<std::exception_ptr> eptrs(iters);
  for (auto& eptr : eptrs) {
    eptr = makeEptr();
  }
  std::vector<rich_exception_ptr> reps;
  reps.reserve(iters);
  suspender.dismissing([&] {
    for (auto& eptr : eptrs) {
      folly::compiler_must_not_predict(eptr);
      reps.emplace_back(
          rich_exception_ptr::from_exception_ptr_slow(std::move(eptr)));
    }
  });
  for (const auto& rep : reps) {
    CHECK(rep.template get_outer_exception<Ex>());
  }
}

BENCHMARK(reingest_fresh_rich_exception, n) {
  bench_reingest_exception<MyErr>(n, [] {
    return std::make_exception_ptr(rich_error<MyErr>{src_loc});
  });
}

// Round-trips an `exception_ptr` that a `rich_exception_ptr` exported.
BENCHMARK(reingest_exported_rich_exception, n) {
  bench_reingest_exception<MyErr>(n, [] {
    return rich_exception_ptr{rich_error<MyErr>{src_loc}}
        .to_exception_ptr_slow();
  });
}

BENCHMARK(reingest_non_rich_exception, n) {
  bench_reingest_exception<std::logic_error>(n, [] {
    return std::make_exception_ptr(std::logic_error{"error"});
  });
}

const auto same_src_line = [](const auto& ex) {
  return ex->source_location().line() == src_loc.line();
};
const auto is_nullptr = [](const auto& ex) { return ex == nullptr; };
const auto is_not_nullptr = [](const auto& ex) { return ex != nullptr; };
const auto has_what = [](const auto& ex) { return ex->what() != nullptr; };

BENCHMARK_DRAW_LINE();

template <typename QueryError, template <typename> typename GetExceptionFn>
void addQueryBenchmark(const std::string& name, auto checkFn, auto makeEptr) {
  addBenchmark(__FILE__, name, [=](size_t n) {
    auto contains_ex = makeEptr();
    folly::BenchmarkSuspender suspender;
    size_t numOkay = 0;
    suspender.dismissing([&] {
      for (size_t i = 0; i < n; ++i) {
        auto ex = GetExceptionFn<QueryError>{}(contains_ex);
        folly::compiler_must_not_predict(ex);
        numOkay += checkFn(ex);
      }
    });
    CHECK_EQ(n, numOkay);
    return n;
  });
}

template <template <typename> typename GetExceptionFn, typename QueryError>
void addQueryBenchmarkPair(
    const std::string& prefix,
    const std::string& suffix,
    auto checkFn,
    auto makeEptr) {
  addQueryBenchmark<QueryError, GetExceptionFn>(
      prefix + "_userErr_from_" + suffix, checkFn, makeEptr);
  addQueryBenchmark<rich_error<QueryError>, GetExceptionFn>(
      prefix + "_wrappedUserErr_from_" + suffix, checkFn, makeEptr);
}

template <template <typename> typename GetExceptionFn>
void addQueryBenchmarks(const std::string& getKind) {
  // `rich_error_base` hit benchmarks: successfully access it from rich errors
  addQueryBenchmark<rich_error_base, GetExceptionFn>(
      "get" + getKind + "_richErrorBase_from_exceptionWrapper",
      same_src_line,
      []() { return make_exception_wrapper<rich_error<MyErr>>(src_loc); });
  addQueryBenchmark<rich_error_base, GetExceptionFn>(
      "get" + getKind + "_richErrorBase_from_dynamicRichExceptionPtr",
      same_src_line,
      []() { return rich_exception_ptr{rich_error<MyErr>{src_loc}}; });
  addQueryBenchmark<rich_error_base, GetExceptionFn>(
      "get" + getKind + "_richErrorBase_from_immortalRichExceptionPtr",
      same_src_line,
      []() { return immortal_rich_error<MyErr, &src_loc>.ptr(); });
  addBenchmark(__FILE__, "-", []() { return 0; });

  // `rich_error_base` miss benchmarks: look for it in plain exceptions
  addQueryBenchmark<rich_error_base, GetExceptionFn>(
      "miss" + getKind + "_richErrorBase_from_exceptionWrapperPlain",
      is_nullptr,
      []() { return make_exception_wrapper<std::logic_error>("hi"); });
  addQueryBenchmark<rich_error_base, GetExceptionFn>(
      "miss" + getKind + "_richErrorBase_from_dynamicRichExceptionPtrPlain",
      is_nullptr,
      []() { return rich_exception_ptr{std::logic_error{"hi"}}; });
  // Future: Add `miss_richErrorBase_from_immortalRichExceptionPtr` here,
  // once C++ allows us to have immortals that aren't rich errors.
  addBenchmark(__FILE__, "-", []() { return 0; });

  // Hit benchmarks - successfully find the exception
  addQueryBenchmarkPair<GetExceptionFn, MyErr>(
      "get" + getKind, "exceptionWrapper", same_src_line, []() {
        return make_exception_wrapper<rich_error<MyErr>>(src_loc);
      });
  addQueryBenchmarkPair<GetExceptionFn, MyErr>(
      "get" + getKind, "dynamicRichExceptionPtr", same_src_line, []() {
        return rich_exception_ptr{rich_error<MyErr>{src_loc}};
      });
  addQueryBenchmarkPair<GetExceptionFn, MyErr>(
      "get" + getKind, "immortalRichExceptionPtr", same_src_line, []() {
        return immortal_rich_error<MyErr, &src_loc>.ptr();
      });
  addBenchmark(__FILE__, "-", []() { return 0; });

  // Miss benchmarks 1: Fail to find exception in plain (non-rich) exception
  addQueryBenchmarkPair<GetExceptionFn, MyErr>(
      "miss" + getKind, "exceptionWrapperPlain", is_nullptr, []() {
        return make_exception_wrapper<std::logic_error>("hi");
      });
  addQueryBenchmarkPair<GetExceptionFn, MyErr>(
      "miss" + getKind, "dynamicRichExceptionPtrPlain", is_nullptr, []() {
        return rich_exception_ptr{std::logic_error{"hi"}};
      });
  // Future: As above, add `immortalRichExceptionPtrPlain` counterpart.
  addBenchmark(__FILE__, "-", []() { return 0; });

  // Miss benchmarks 2: Different rich exceptions. These are slower than round 1
  // since the RTTI fallback needs to do a longer walk in the hierarchy.
  addQueryBenchmarkPair<GetExceptionFn, OtherErr>(
      "miss" + getKind, "exceptionWrapper", is_nullptr, []() {
        return make_exception_wrapper<rich_error<MyErr>>(src_loc);
      });
  addQueryBenchmarkPair<GetExceptionFn, OtherErr>(
      "miss" + getKind, "dynamicRichExceptionPtr", is_nullptr, []() {
        return rich_exception_ptr{rich_error<MyErr>{src_loc}};
      });
  addQueryBenchmarkPair<GetExceptionFn, OtherErr>(
      "miss" + getKind, "immortalRichExceptionPtr", is_nullptr, []() {
        return immortal_rich_error<MyErr, &src_loc>.ptr();
      });
  addBenchmark(__FILE__, "-", []() { return 0; });

  // `std::exception::what()` benchmarks
  addQueryBenchmark<std::exception, GetExceptionFn>(
      "get" + getKind + "_stdExceptionWhat_from_exceptionWrapper",
      has_what,
      []() { return make_exception_wrapper<rich_error<MyErr>>(src_loc); });
  addQueryBenchmark<std::exception, GetExceptionFn>(
      "get" + getKind + "_stdExceptionWhat_from_dynamicRichExceptionPtr",
      has_what,
      []() { return rich_exception_ptr{rich_error<MyErr>{src_loc}}; });
  addQueryBenchmark<std::exception, GetExceptionFn>(
      "get" + getKind + "_stdExceptionWhat_from_immortalRichExceptionPtr",
      has_what,
      []() { return immortal_rich_error<MyErr, &src_loc>.ptr(); });
  addBenchmark(__FILE__, "-", []() { return 0; });

  // Mixin base benchmarks: immortals `dynamic_cast` from `rich_error_base`,
  // owned errors use RTTI to upcast from the stored type
  addQueryBenchmark<ErrMixin, GetExceptionFn>(
      "get" + getKind + "_mixin_from_dynamicRichExceptionPtr",
      is_not_nullptr,
      []() { return rich_exception_ptr{rich_error<MixinErr>{src_loc}}; });
  addQueryBenchmark<ErrMixin, GetExceptionFn>(
      "get" + getKind + "_mixin_from_immortalRichExceptionPtr",
      is_not_nullptr,
      []() { return immortal_rich_error<MixinErr, &src_loc>.ptr(); });
}

void registerBenchmarks() {
  addBenchmark(__FILE__, "-", []() { return 0; });
  addQueryBenchmarks<get_exception_fn>("");
  addBenchmark(__FILE__, "-", []() { return 0; });
  addQueryBenchmarks<get_mutable_exception_fn>("Mutable");
  addBenchmark(__FILE__, "-", []() { return 0; });
}

} // namespace folly::test

int main(int argc, char** argv) {
  return folly::test::benchmarkMain(
      argc, argv, folly::test::registerBenchmarks);
}

#else // FOLLY_HAS_RESULT

int main() {
  return -1;
}

#endif // FOLLY_HAS_RESULT
