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

#include <stdexcept>
#include <string>
#include <vector>

#include <folly/Portability.h>

#include <gtest/gtest-death-test.h>

#include <folly/coro/GmockHelpers.h>
#include <folly/coro/GtestHelpers.h>

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>

#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>

#if FOLLY_HAS_COROUTINES

using namespace ::testing;
using namespace folly::coro::gmock_helpers;

namespace {
class Foo {
 public:
  virtual ~Foo() = default;
  virtual folly::coro::movable_task<std::vector<std::string>> getValues() = 0;

  virtual folly::coro::movable_task<std::string> getString() = 0;
  virtual folly::coro::movable_task<std::string> getStringArg(std::string) = 0;

  virtual folly::coro::movable_task<void> getVoid() = 0;
};

class MockFoo : Foo {
 public:
  MOCK_METHOD(
      folly::coro::movable_task<std::vector<std::string>>, getValues, ());

  MOCK_METHOD(folly::coro::movable_task<std::string>, getString, ());
  MOCK_METHOD(
      folly::coro::movable_task<std::string>, getStringArg, (std::string));
  MOCK_METHOD(folly::coro::movable_task<void>, getVoid, ());
};

class ExplicitlyCopyableString : public std::string {
 public:
  explicit ExplicitlyCopyableString(const char* cstr) : std::string(cstr) {}
  explicit ExplicitlyCopyableString(const ExplicitlyCopyableString&) = default;
  ExplicitlyCopyableString(ExplicitlyCopyableString&&) = default;
  ExplicitlyCopyableString& operator=(const ExplicitlyCopyableString&) = delete;
  [[maybe_unused]] ExplicitlyCopyableString& operator=(
      ExplicitlyCopyableString&&) = default;
};
} // namespace

TEST(CoroGTestHelpers, CoInvokeAvoidsDanglingReferences) {
  MockFoo mock;

  const std::vector<std::string> values{"1", "2", "3"};
  EXPECT_CALL(mock, getValues())
      .WillRepeatedly(CoInvoke(
          [&values]() -> folly::coro::movable_task<std::vector<std::string>> {
            co_return values;
          }));

  auto ret = folly::coro::blockingWait(mock.getValues());
  EXPECT_EQ(ret, values);

  auto ret2 = folly::coro::blockingWait(mock.getValues());
  EXPECT_EQ(ret2, values);
}

TEST(CoroGTestHelpers, CoInvokeWithoutArgsTest) {
  MockFoo mock;
  int numCalls = 0;

  EXPECT_CALL(mock, getString())
      .WillRepeatedly(CoInvokeWithoutArgs(
          [&numCalls]() -> folly::coro::movable_task<std::string> {
            if (numCalls++ == 0) {
              co_return "123";
            } else {
              co_return "abc";
            }
          }));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "123");
  EXPECT_EQ(numCalls, 1);

  ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
  EXPECT_EQ(numCalls, 2);
}

TEST(CoroGTestHelpers, CoReturnTest) {
  MockFoo mock;

  EXPECT_CALL(mock, getString()).WillRepeatedly(CoReturn(std::string("abc")));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");

  ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
}

TEST(CoroGTestHelpers, CoReturnExplicitCopyTest) {
  MockFoo mock;

  EXPECT_CALL(mock, getString())
      .WillRepeatedly(CoReturn(ExplicitlyCopyableString("abc")));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");

  ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
}

TEST(CoroGTestHelpers, CoReturnWithImplicitConversionTest) {
  MockFoo mock;

  EXPECT_CALL(mock, getString()).WillRepeatedly(CoReturn("abc"));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");

  ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
}

TEST(CoroGTestHelpers, CoReturnByMoveTest) {
  MockFoo mock;

  EXPECT_CALL(mock, getString())
      .WillRepeatedly(CoReturnByMove(std::string("abc")));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
}

TEST(CoroGTestHelpers, CoReturnByMoveWithImplicitConversionTest) {
  MockFoo mock;

  struct ImplicitToStringMoveOnly {
    constexpr ImplicitToStringMoveOnly() noexcept = default;
    ImplicitToStringMoveOnly(const ImplicitToStringMoveOnly&) = delete;
    ImplicitToStringMoveOnly& operator=(const ImplicitToStringMoveOnly&) =
        delete;

    ImplicitToStringMoveOnly(ImplicitToStringMoveOnly&&) = default;
    [[maybe_unused]] ImplicitToStringMoveOnly& operator=(
        ImplicitToStringMoveOnly&&) = default;

    operator std::string() { return "abc"; }
  };

  EXPECT_CALL(mock, getString())
      .WillRepeatedly(CoReturnByMove(ImplicitToStringMoveOnly{}));

  auto ret = folly::coro::blockingWait(mock.getString());
  EXPECT_EQ(ret, "abc");
}

TEST(CoroGTestHelpers, CoVoidReturnTypeTest) {
  MockFoo mock;

  EXPECT_CALL(mock, getVoid()).WillRepeatedly(CoReturn());

  EXPECT_NO_THROW(folly::coro::blockingWait(mock.getVoid()));
}

TEST(CoroLambdaGtest, CoThrowTest) {
  MockFoo mock;

  std::runtime_error ex("error");
  EXPECT_CALL(mock, getVoid())
      .WillOnce(CoThrow<void>(ex))
      .WillOnce(CoThrow<void>(std::out_of_range("range error")));

  EXPECT_THROW(folly::coro::blockingWait(mock.getVoid()), std::runtime_error);
  EXPECT_THROW(folly::coro::blockingWait(mock.getVoid()), std::out_of_range);

  EXPECT_CALL(mock, getString()).WillOnce(CoThrow<std::string>(ex));
  EXPECT_THROW(folly::coro::blockingWait(mock.getString()), std::runtime_error);
}

CO_TEST(CoAssertThat, CoAssertThat) {
  CO_ASSERT_THAT(1, Gt(0));
}

CO_TEST(CoroGTestHelpers, CoInvokeMemberFunction) {
  struct S {
    folly::coro::movable_task<std::string> arg(std::string x) {
      co_return x + " bar";
    }
    folly::coro::movable_task<std::string> noArg() { co_return "foo"; }
  } s;

  MockFoo mock;
  EXPECT_CALL(mock, getStringArg(_))
      .WillOnce(CoInvoke(&s, &S::arg))
      .WillOnce(CoInvokeWithoutArgs(&s, &S::noArg));

  EXPECT_EQ(co_await mock.getStringArg("baz"), "baz bar");
  EXPECT_EQ(co_await mock.getStringArg(""), "foo");
}

TEST(CoroGTestHelpers, CoThrowsMatcherBasic) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<void> {
        throw std::runtime_error("test error message");
        co_return;
      }(),
      CoThrows<std::runtime_error>());
}

TEST(CoroGTestHelpers, CoThrowsMatcherWithExceptionMatcher) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<int> {
        throw std::runtime_error("specific error");
        co_return 42;
      }(),
      CoThrows<std::runtime_error>(
          Property(&std::runtime_error::what, HasSubstr("specific"))));
}

TEST(CoroGTestHelpers, CoThrowsMessageMatcher) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<void> {
        throw std::runtime_error("database connection failed");
        co_return;
      }(),
      CoThrowsMessage<std::runtime_error>(HasSubstr("connection failed")));
}

TEST(CoroGTestHelpers, CoThrowsMessageMatcherExactMatch) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<std::string> {
        throw std::invalid_argument("invalid input");
        co_return "never reached";
      }(),
      CoThrowsMessage<std::invalid_argument>(Eq("invalid input")));
}

TEST(CoroGTestHelpers, CoThrowsNoExceptionFails) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<void> { co_return; }(),
      Not(CoThrows<std::runtime_error>()));
}

TEST(CoroGTestHelpers, CoThrowsWrongExceptionTypeFails) {
  EXPECT_THAT(
      []() -> folly::coro::movable_task<void> {
        throw std::logic_error("wrong type");
        co_return;
      }(),
      Not(CoThrows<std::runtime_error>()));
}

#endif // FOLLY_HAS_COROUTINES
