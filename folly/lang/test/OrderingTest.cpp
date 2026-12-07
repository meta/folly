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

#include <folly/lang/Ordering.h>

#include <compare>
#include <limits>

#include <folly/portability/GTest.h>

using namespace folly;

template <typename T>
struct OddCompare {
  constexpr ordering operator()(T const& a, T const& b) const {
    return b < a ? ordering::lt : a < b ? ordering::gt : ordering::eq;
  }
};

template <typename T>
struct OddStdCompare {
  constexpr std::strong_ordering operator()(T const& a, T const& b) const {
    return (b <=> a);
  }
};

struct PartialDoubleCompare {
  constexpr std::partial_ordering operator()(double a, double b) const {
    return (a <=> b);
  }
};

class OrderingTest : public testing::Test {};

TEST_F(OrderingTest, ordering) {
  EXPECT_EQ(-1, int(ordering::lt));
  EXPECT_EQ(0, int(ordering::eq));
  EXPECT_EQ(+1, int(ordering::gt));
}

TEST_F(OrderingTest, to_ordering) {
  EXPECT_EQ(ordering::lt, to_ordering(int(ordering::lt)));
  EXPECT_EQ(ordering::eq, to_ordering(int(ordering::eq)));
  EXPECT_EQ(ordering::gt, to_ordering(int(ordering::gt)));

  EXPECT_EQ(ordering::lt, to_ordering(-22));
  EXPECT_EQ(ordering::eq, to_ordering(0));
  EXPECT_EQ(ordering::gt, to_ordering(+44));
}

TEST_F(OrderingTest, to_ordering_category) {
  EXPECT_EQ(std::weak_ordering::less, to_ordering<std::weak_ordering>(-22));
  EXPECT_EQ(std::weak_ordering::equivalent, to_ordering<std::weak_ordering>(0));
  EXPECT_EQ(std::weak_ordering::greater, to_ordering<std::weak_ordering>(+44));
  EXPECT_EQ(std::strong_ordering::less, to_ordering<std::strong_ordering>(-22));
  EXPECT_EQ(std::strong_ordering::equal, to_ordering<std::strong_ordering>(0));
  EXPECT_EQ(
      std::strong_ordering::greater, to_ordering<std::strong_ordering>(+44));
  EXPECT_EQ(
      std::partial_ordering::less, to_ordering<std::partial_ordering>(-22));
  EXPECT_EQ(
      std::partial_ordering::equivalent, to_ordering<std::partial_ordering>(0));
  EXPECT_EQ(
      std::partial_ordering::greater, to_ordering<std::partial_ordering>(+44));
}

TEST_F(OrderingTest, compare_equal_to) {
  compare_equal_to<OddCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_not_equal_to) {
  compare_not_equal_to<OddCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_less) {
  compare_less<OddCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_less_equal) {
  compare_less_equal<OddCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_greater) {
  compare_greater<OddCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_greater_equal) {
  compare_greater_equal<OddCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_equal_to_std) {
  compare_equal_to<OddStdCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_not_equal_to_std) {
  compare_not_equal_to<OddStdCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_less_std) {
  compare_less<OddStdCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_less_equal_std) {
  compare_less_equal<OddStdCompare<int>> op;
  EXPECT_FALSE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_TRUE(op(4, 3));
}

TEST_F(OrderingTest, compare_greater_std) {
  compare_greater<OddStdCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_FALSE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_greater_equal_std) {
  compare_greater_equal<OddStdCompare<int>> op;
  EXPECT_TRUE(op(3, 4));
  EXPECT_TRUE(op(3, 3));
  EXPECT_FALSE(op(4, 3));
}

TEST_F(OrderingTest, compare_std_partial_unordered) {
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE((compare_equal_to<PartialDoubleCompare>{}(nan, 1.0)));
  EXPECT_TRUE((compare_not_equal_to<PartialDoubleCompare>{}(nan, 1.0)));
  EXPECT_FALSE((compare_less<PartialDoubleCompare>{}(nan, 1.0)));
  EXPECT_FALSE((compare_less_equal<PartialDoubleCompare>{}(nan, 1.0)));
  EXPECT_FALSE((compare_greater<PartialDoubleCompare>{}(nan, 1.0)));
  EXPECT_FALSE((compare_greater_equal<PartialDoubleCompare>{}(nan, 1.0)));
}

TEST_F(OrderingTest, partial_ordering) {
  EXPECT_EQ(partial_ordering::less, ordering::lt);
  EXPECT_EQ(partial_ordering::greater, ordering::gt);
  EXPECT_EQ(partial_ordering::equivalent, ordering::eq);

  EXPECT_NE(partial_ordering::unordered, ordering::lt);
  EXPECT_NE(partial_ordering::unordered, ordering::gt);
  EXPECT_NE(partial_ordering::unordered, ordering::eq);

  EXPECT_EQ(ordering::lt, static_cast<ordering>(partial_ordering::less));
  EXPECT_EQ(ordering::gt, static_cast<ordering>(partial_ordering::greater));
  EXPECT_EQ(ordering::eq, static_cast<ordering>(partial_ordering::equivalent));
  EXPECT_THROW(
      void(static_cast<ordering>(partial_ordering::unordered)),
      std::out_of_range);
}
