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

#include <type_traits>

#include <folly/Traits.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Coroutine.h>
#include <folly/coro/Task.h>
#include <folly/debugging/exception_tracer/SmartExceptionTracer.h>
#include <folly/portability/GTest.h>

#if FOLLY_HAS_COROUTINES

namespace folly {
namespace detail {

template <typename Out>
inline auto gtestLogCurrentException(Out&& out) {
  auto ew = exception_wrapper(std::current_exception());
#ifdef FOLLY_HAVE_SMART_EXCEPTION_TRACER
  auto trace = folly::exception_tracer::getAsyncTrace(ew);
  out << ew << ", async stack trace: " << trace;
#else
  out << ew;
#endif
}

// Supports googletest both before and after AddTestName() became AddTest().
struct GtestRegisteredTestCompat {
  const char* name;
  const char* file;
  int line;
  void* next;
};

template <typename State>
using gtest_registered_test_t = typename State::RegisteredTest;

using GtestRegisteredTest = detected_or_t<
    GtestRegisteredTestCompat,
    gtest_registered_test_t,
    ::testing::internal::TypedTestSuitePState>;

inline constexpr bool kGtestHasAddTest =
    !std::is_same_v<GtestRegisteredTest, GtestRegisteredTestCompat>;

template <typename State>
bool gtestAddTypedTest(
    State& state, GtestRegisteredTest& test, const char* suiteName) {
  if constexpr (kGtestHasAddTest) {
    return state.AddTest(&test, suiteName);
  } else {
    return state.AddTestName(test.file, test.line, suiteName, test.name);
  }
}

} // namespace detail
} // namespace folly

/**
 * This is based on the GTEST_TEST_ macro from gtest-internal.h. It seems that
 * gtest doesn't yet support coro tests, so this macro adds a way to define a
 * test case written as a coroutine using folly::coro::movable_task. It will be
 * called using folly::coro::blockingWait().
 *
 * Note that you cannot use ASSERT macros in coro tests. See below for
 * CO_ASSERT_*.
 */
#define CO_TEST_(                                                              \
    test_suite_name,                                                           \
    test_name,                                                                 \
    parent_class,                                                              \
    parent_id,                                                                 \
    body_coro_t,                                                               \
    unwrap_body)                                                               \
  static_assert(                                                               \
      sizeof(GTEST_STRINGIFY_(test_suite_name)) > 1,                           \
      "test_suite_name must not be empty");                                    \
  static_assert(                                                               \
      sizeof(GTEST_STRINGIFY_(test_name)) > 1, "test_name must not be empty"); \
  class GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                     \
      : public parent_class {                                                  \
   public:                                                                     \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)() = default;            \
    ~GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)() override = default;  \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                         \
    (const GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &) = delete;     \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) & operator=(            \
        const GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &) =          \
        delete; /* NOLINT */                                                   \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                         \
    (GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &&) noexcept = delete; \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) & operator=(            \
        GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &&) noexcept =      \
        delete; /* NOLINT */                                                   \
                                                                               \
   private:                                                                    \
    void TestBody() override;                                                  \
    body_coro_t co_TestBody();                                                 \
    static ::testing::TestInfo* const test_info_ [[maybe_unused]];             \
  };                                                                           \
                                                                               \
  ::testing::TestInfo* const GTEST_TEST_CLASS_NAME_(                           \
      test_suite_name, test_name)::test_info_ =                                \
      ::testing::internal::MakeAndRegisterTestInfo(                            \
          #test_suite_name,                                                    \
          #test_name,                                                          \
          nullptr,                                                             \
          nullptr,                                                             \
          ::testing::internal::CodeLocation(__FILE__, __LINE__),               \
          (parent_id),                                                         \
          ::testing::internal::SuiteApiResolver<                               \
              parent_class>::GetSetUpCaseOrSuite(__FILE__, __LINE__),          \
          ::testing::internal::SuiteApiResolver<                               \
              parent_class>::GetTearDownCaseOrSuite(__FILE__, __LINE__),       \
          new ::testing::internal::TestFactoryImpl<GTEST_TEST_CLASS_NAME_(     \
              test_suite_name, test_name)>);                                   \
  void GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)::TestBody() {        \
    unwrap_body(co_TestBody);                                                  \
  }                                                                            \
  body_coro_t GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)::co_TestBody()

#define CO_UNWRAP_BODY(body)                                    \
  try {                                                         \
    folly::coro::blockingWait(body());                          \
  } catch (...) {                                               \
    folly::detail::gtestLogCurrentException(GTEST_LOG_(ERROR)); \
    throw;                                                      \
  }

/**                                    \
 * TEST() for coro tests.              \
 */
#define CO_TEST(test_case_name, test_name)  \
  CO_TEST_(                                 \
      test_case_name,                       \
      test_name,                            \
      ::testing::Test,                      \
      ::testing::internal::GetTestTypeId(), \
      folly::coro::movable_task<void>,      \
      CO_UNWRAP_BODY)

/**
 * TEST_F() for coro tests.
 */
#define CO_TEST_F(test_fixture, test_name)            \
  CO_TEST_(                                           \
      test_fixture,                                   \
      test_name,                                      \
      test_fixture,                                   \
      ::testing::internal::GetTypeId<test_fixture>(), \
      folly::coro::movable_task<void>,                \
      CO_UNWRAP_BODY)

/**
 * Base macro for TEST_P() coro tests with configurable body execution.
 * The unwrap_body parameter controls how co_TestBody() is executed,
 * similar to how CO_TEST_ works for CO_TEST / CO_TEST_F.
 */
#define CO_TEST_P_(test_suite_name, test_name, unwrap_body)                    \
  class GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                     \
      : public test_suite_name {                                               \
   public:                                                                     \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)() {}                    \
    ~GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)() override = default;  \
    void TestBody() override;                                                  \
    folly::coro::movable_task<void> co_TestBody();                             \
                                                                               \
   private:                                                                    \
    static int AddToRegistry() {                                               \
      ::testing::UnitTest::GetInstance()                                       \
          ->parameterized_test_registry()                                      \
          .GetTestSuitePatternHolder<test_suite_name>(                         \
              GTEST_STRINGIFY_(test_suite_name),                               \
              ::testing::internal::CodeLocation(__FILE__, __LINE__))           \
          ->AddTestPattern(                                                    \
              GTEST_STRINGIFY_(test_suite_name),                               \
              GTEST_STRINGIFY_(test_name),                                     \
              new ::testing::internal::TestMetaFactory<GTEST_TEST_CLASS_NAME_( \
                  test_suite_name, test_name)>(),                              \
              ::testing::internal::CodeLocation(__FILE__, __LINE__));          \
      return 0;                                                                \
    }                                                                          \
    static int gtest_registering_dummy_ [[maybe_unused]];                      \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                         \
    (const GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &) = delete;     \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)                         \
    (GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &&) = delete;          \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) & operator=(            \
        const GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &) =          \
        delete; /* NOLINT */                                                   \
    GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) & operator=(            \
        GTEST_TEST_CLASS_NAME_(test_suite_name, test_name) &&) =               \
        delete; /* NOLINT */                                                   \
  };                                                                           \
  int GTEST_TEST_CLASS_NAME_(                                                  \
      test_suite_name, test_name)::gtest_registering_dummy_ =                  \
      GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)::AddToRegistry();     \
  void GTEST_TEST_CLASS_NAME_(test_suite_name, test_name)::TestBody() {        \
    unwrap_body(co_TestBody);                                                  \
  }                                                                            \
  folly::coro::movable_task<void> GTEST_TEST_CLASS_NAME_(                      \
      test_suite_name, test_name)::co_TestBody()

/**
 * TEST_P() for coro tests.
 */
#define CO_TEST_P(test_suite_name, test_name) \
  CO_TEST_P_(test_suite_name, test_name, CO_UNWRAP_BODY)

#define CO_TYPED_TEST(CaseName, TestName)                                     \
  static_assert(                                                              \
      sizeof(GTEST_STRINGIFY_(TestName)) > 1, "test-name must not be empty"); \
  template <typename gtest_TypeParam_>                                        \
  class GTEST_TEST_CLASS_NAME_(CaseName, TestName)                            \
      : public CaseName<gtest_TypeParam_> {                                   \
   private:                                                                   \
    typedef CaseName<gtest_TypeParam_> TestFixture;                           \
    typedef gtest_TypeParam_ TypeParam;                                       \
    void TestBody() override;                                                 \
    folly::coro::movable_task<void> co_TestBody();                            \
  };                                                                          \
  static const bool gtest_##CaseName##_##TestName##_registered_               \
      [[maybe_unused]] = ::testing::internal::TypeParameterizedTest<          \
          CaseName,                                                           \
          ::testing::internal::TemplateSel<GTEST_TEST_CLASS_NAME_(            \
              CaseName, TestName)>,                                           \
          GTEST_TYPE_PARAMS_(CaseName)>::                                     \
          Register(                                                           \
              "",                                                             \
              ::testing::internal::CodeLocation(__FILE__, __LINE__),          \
              GTEST_STRINGIFY_(CaseName),                                     \
              GTEST_STRINGIFY_(TestName),                                     \
              0,                                                              \
              ::testing::internal::GenerateNames<                             \
                  GTEST_NAME_GENERATOR_(CaseName),                            \
                  GTEST_TYPE_PARAMS_(CaseName)>());                           \
  template <typename gtest_TypeParam_>                                        \
  void GTEST_TEST_CLASS_NAME_(                                                \
      CaseName, TestName)<gtest_TypeParam_>::TestBody() {                     \
    try {                                                                     \
      folly::coro::blockingWait(co_TestBody());                               \
    } catch (...) {                                                           \
      folly::detail::gtestLogCurrentException(GTEST_LOG_(ERROR));             \
      throw;                                                                  \
    }                                                                         \
  }                                                                           \
  template <typename gtest_TypeParam_>                                        \
  folly::coro::movable_task<void> GTEST_TEST_CLASS_NAME_(                     \
      CaseName, TestName)<gtest_TypeParam_>::co_TestBody()

/**
 * Base macro for TYPED_TEST_P() coro tests with configurable body execution.
 * The unwrap_body parameter controls how co_TestBody() is executed,
 * similar to how CO_TEST_ works for CO_TEST / CO_TEST_F.
 */
#define CO_TYPED_TEST_P_(SuiteName, TestName, unwrap_body)          \
  namespace GTEST_SUITE_NAMESPACE_(SuiteName) {                     \
  template <typename gtest_TypeParam_>                              \
  class TestName : public SuiteName<gtest_TypeParam_> {             \
   private:                                                         \
    typedef SuiteName<gtest_TypeParam_> TestFixture;                \
    typedef gtest_TypeParam_ TypeParam;                             \
    void TestBody() override;                                       \
    folly::coro::movable_task<> co_TestBody();                      \
  };                                                                \
  static ::folly::detail::GtestRegisteredTest                       \
      gtest_##TestName##_registered_test_ = {                       \
          GTEST_STRINGIFY_(TestName), __FILE__, __LINE__, nullptr}; \
  [[maybe_unused]] static bool gtest_##TestName##_defined_ =        \
      ::folly::detail::gtestAddTypedTest(                           \
          GTEST_TYPED_TEST_SUITE_P_STATE_(SuiteName),               \
          gtest_##TestName##_registered_test_,                      \
          GTEST_STRINGIFY_(SuiteName));                             \
  }                                                                 \
  template <typename gtest_TypeParam_>                              \
  void GTEST_SUITE_NAMESPACE_(                                      \
      SuiteName)::TestName<gtest_TypeParam_>::TestBody() {          \
    unwrap_body(co_TestBody);                                       \
  }                                                                 \
  template <typename gtest_TypeParam_>                              \
  folly::coro::movable_task<void> GTEST_SUITE_NAMESPACE_(           \
      SuiteName)::TestName<gtest_TypeParam_>::co_TestBody()

/**
 * TYPED_TEST_P() for coro tests.
 */
#define CO_TYPED_TEST_P(SuiteName, TestName) \
  CO_TYPED_TEST_P_(SuiteName, TestName, CO_UNWRAP_BODY)

/**
 * Coroutine versions of GTests's Assertion predicate macros. Use these in place
 * of ASSERT_* in CO_TEST or coroutine functions.
 */
#define CO_GTEST_FATAL_FAILURE_(message) \
  co_return GTEST_MESSAGE_(message, ::testing::TestPartResult::kFatalFailure)

#define CO_ASSERT_PRED_FORMAT1(pred_format, v1) \
  GTEST_PRED_FORMAT1_(pred_format, v1, CO_GTEST_FATAL_FAILURE_)
#define CO_ASSERT_PRED_FORMAT2(pred_format, v1, v2) \
  GTEST_PRED_FORMAT2_(pred_format, v1, v2, CO_GTEST_FATAL_FAILURE_)

#define CO_ASSERT_TRUE(condition) \
  GTEST_TEST_BOOLEAN_(            \
      (condition), #condition, false, true, CO_GTEST_FATAL_FAILURE_)
// GTEST_TEST_BOOLEAN_ checks that the expression is true before
// GoogleTest 1.18, and that it matches the expected value from 1.18 on. A
// negated CO_ASSERT_TRUE works with both.
#define CO_ASSERT_FALSE(condition) CO_ASSERT_TRUE(!(condition))

#if defined(GTEST_IS_NULL_LITERAL_)
#define CO_ASSERT_EQ(val1, val2)                                            \
  CO_ASSERT_PRED_FORMAT2(                                                   \
      ::testing::internal::EqHelper<GTEST_IS_NULL_LITERAL_(val1)>::Compare, \
      val1,                                                                 \
      val2)
#else
#define CO_ASSERT_EQ(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::EqHelper::Compare, val1, val2)
#endif

#define CO_ASSERT_NE(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::CmpHelperNE, val1, val2)
#define CO_ASSERT_LE(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::CmpHelperLE, val1, val2)
#define CO_ASSERT_LT(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::CmpHelperLT, val1, val2)
#define CO_ASSERT_GE(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::CmpHelperGE, val1, val2)
#define CO_ASSERT_GT(val1, val2) \
  CO_ASSERT_PRED_FORMAT2(::testing::internal::CmpHelperGT, val1, val2)

#define CO_ASSERT_THROW(statement, expected_exception) \
  GTEST_TEST_THROW_(statement, expected_exception, CO_GTEST_FATAL_FAILURE_)
#define CO_ASSERT_NO_THROW(statement) \
  GTEST_TEST_NO_THROW_(statement, CO_GTEST_FATAL_FAILURE_)
#define CO_ASSERT_ANY_THROW(statement) \
  GTEST_TEST_ANY_THROW_(statement, CO_GTEST_FATAL_FAILURE_)

/**
 * coroutine version of FAIL() which is defined as GTEST_FAIL()
 * GTEST_FATAL_FAILURE_("Failed")
 */
#define CO_FAIL() CO_GTEST_FATAL_FAILURE_("Failed")

/**
 * Coroutine version of SKIP() which is defined as GTEST_SKIP()
 */
#define CO_SKIP(message) \
  co_return GTEST_MESSAGE_(message, ::testing::TestPartResult::kSkip)

/**
 * Coroutine version of SKIP_IF()
 */
#define CO_SKIP_IF(expr, message) \
  GTEST_AMBIGUOUS_ELSE_BLOCKER_   \
  if (!(expr)) {                  \
  } else                          \
    CO_SKIP(message)

/**
 * Coroutine version of SUCCEED() which is defined as GTEST_SUCCEED()
 */
#define CO_SUCCEED(message) \
  co_return GTEST_MESSAGE_(message, ::testing::TestPartResult::kSuccess)

/**
 * Coroutine version
 */
#define CO_SUCCEED_IF(expr, message) \
  GTEST_AMBIGUOUS_ELSE_BLOCKER_      \
  if (!(expr)) {                     \
  } else                             \
    CO_SUCCEED(message)

#endif // FOLLY_HAS_COROUTINES
