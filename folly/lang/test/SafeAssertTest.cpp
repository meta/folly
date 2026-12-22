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

#include <folly/lang/SafeAssert.h>

#include <cstdint>
#include <type_traits>

#include <glog/logging.h>

#include <folly/Benchmark.h>
#include <folly/Conv.h>
#include <folly/lang/Keep.h>
#include <folly/portability/GTest.h>

extern "C" FOLLY_KEEP void check_folly_safe_check(bool cond) {
  FOLLY_SAFE_CHECK(cond, "the condition failed");
  folly::detail::keep_sink();
}

extern "C" FOLLY_KEEP void check_folly_safe_pcheck(bool cond) {
  FOLLY_SAFE_PCHECK(cond, "the condition failed");
  folly::detail::keep_sink();
}

// clang-format off
[[noreturn]] void fail() {
  FOLLY_SAFE_CHECK(0 + 0, "hello");
}
// clang-format on

void succeed() {
  FOLLY_SAFE_CHECK(1, "world");
}

namespace {

constexpr uint64_t check_cx(uint64_t value) {
  FOLLY_SAFE_CHECK_CX(value != 0, value);
  FOLLY_SAFE_DCHECK_CX(value != 0, value);
  FOLLY_SAFE_PCHECK_CX(value != 0, value);
  FOLLY_SAFE_DPCHECK_CX(value != 0, value);
  if (value == 1) {
    FOLLY_SAFE_FATAL_CX();
  }
  if (value == 2) {
    FOLLY_SAFE_DFATAL_CX();
  }
  return value;
}

static_assert(check_cx(7) == 7);

template <uint64_t Value>
concept CheckIsConstantExpression = requires {
  typename std::integral_constant<uint64_t, check_cx(Value)>;
};

static_assert(!CheckIsConstantExpression<0>);

[[noreturn]] void fail_with_caller_message() {
  const auto& function = __func__;
  const uint64_t metadata = 17;
  FOLLY_SAFE_CHECK_CX(false, function, " ", metadata, " ", __func__);
}

} // namespace

TEST(SafeAssert, AssertionFailurePreservesCallerContext) {
  EXPECT_DEATH(
      fail_with_caller_message(), "Function: fail_with_caller_message");
  EXPECT_DEATH(
      fail_with_caller_message(),
      "Message: fail_with_caller_message 17 fail_with_caller_message");
}

TEST(SafeAssert, DirectTerminationUsesStoredFunction) {
  static constexpr auto msg_type = folly::detail::safe_assert_msg_type::term;
  constexpr folly::detail::safe_assert_arg metadata{
      nullptr, __FILE__, __LINE__, "direct_termination", &msg_type};
  EXPECT_DEATH(
      folly::detail::safe_assert_terminate<0>(&metadata),
      "Function: direct_termination");
}

TEST(SafeAssert, AssertionFailure) {
  succeed();
  EXPECT_DEATH(fail(), "Assertion failure: 0 \\+ 0");
  EXPECT_DEATH(fail(), "Message: hello");
}

TEST(SafeAssert, AssertionFailureVariadicFormattedArgs) {
  FOLLY_SAFE_CHECK(true);
  EXPECT_DEATH( //
      ([] { FOLLY_SAFE_CHECK(false); }()), //
      "Assertion failure: false");
  EXPECT_DEATH( //
      ([] { FOLLY_SAFE_CHECK(false, 17ull, " < ", 18ull); }()), //
      "Message: 17 < 18");
}

TEST(SafeAssert, AssertionFailureErrno) {
  EXPECT_DEATH(
      ([] { FOLLY_SAFE_PCHECK((errno = EINVAL) && false, "hello"); }()),
      folly::to<std::string>("Error: ", EINVAL, " \\(EINVAL\\)"));
  EXPECT_DEATH(
      ([] { FOLLY_SAFE_PCHECK((errno = 999) && false, "hello"); }()),
      folly::to<std::string>("Error: 999 \\(<unknown>\\)"));
}

TEST(SafeAssert, Fatal) {
  EXPECT_DEATH( //
      ([] { FOLLY_SAFE_FATAL("hello"); })(),
      "Message: hello");
}
