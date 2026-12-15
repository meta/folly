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

#include <folly/algorithm/bisect.h>

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

#include <folly/portability/GTest.h>

namespace {

template <typename Policy>
class BisectTest : public testing::Test {};

using BisectPolicies = testing::Types<
    std::integral_constant<
        folly::bisect_policy,
        folly::bisect_policy::BranchFull>,
    std::integral_constant<
        folly::bisect_policy,
        folly::bisect_policy::BranchFree>>;
TYPED_TEST_SUITE(BisectTest, BisectPolicies);

TYPED_TEST(BisectTest, BoundsMatchStandardAlgorithms) {
  constexpr auto policy = TypeParam::value;
  constexpr std::array values{0, 0, 2, 4, 4, 4, 6, 8};
  auto const first = values.begin();
  for (auto last = first;; ++last) {
    for (int key = -1; key <= 9; ++key) {
      SCOPED_TRACE(
          testing::Message() << "size " << last - first << ", key " << key);
      EXPECT_EQ(
          folly::bisect_lower_bound<policy>(first, last, key),
          std::lower_bound(first, last, key));
      EXPECT_EQ(
          folly::bisect_upper_bound<policy>(first, last, key),
          std::upper_bound(first, last, key));
      EXPECT_EQ(
          folly::bisect_equal_range<policy>(first, last, key),
          std::equal_range(first, last, key));
    }
    if (last == values.end()) {
      break;
    }
  }
}

TYPED_TEST(BisectTest, PartitionPointOnUnsortedPartitions) {
  constexpr auto policy = TypeParam::value;
  constexpr std::array values{4, 0, 2, 9, 8, 7};
  auto const first = values.begin();
  auto const last = values.end();
  EXPECT_EQ(
      folly::bisect_partition_point<policy>(
          first, last, [](int x) { return x < 5; }),
      first + 3);
}

TYPED_TEST(BisectTest, ProjectedBoundsOnSegmentedIterators) {
  constexpr auto policy = TypeParam::value;
  struct Entry {
    short key;
  };
  std::deque<Entry> values;
  for (int i = 0; i < 2048; ++i) {
    values.push_back({static_cast<short>(1023 - i / 2)});
  }
  auto const first = values.cbegin();
  auto const last = values.cend();
  static_assert(std::random_access_iterator<decltype(values.cbegin())>);
  static_assert(!std::contiguous_iterator<decltype(values.cbegin())>);
  constexpr long key = 510;
  EXPECT_EQ(
      folly::bisect_lower_bound<policy>(
          first, last, key, std::greater<>{}, &Entry::key),
      first + 1026);
  EXPECT_EQ(
      folly::bisect_upper_bound<policy>(
          first, last, key, std::greater<>{}, &Entry::key),
      first + 1028);
  EXPECT_EQ(
      folly::bisect_equal_range<policy>(
          first, last, key, std::greater<>{}, &Entry::key),
      std::pair(first + 1026, first + 1028));
}

TYPED_TEST(BisectTest, BoundsAcceptReferencedCallables) {
  constexpr auto policy = TypeParam::value;
  struct Compare {
    std::unique_ptr<int> calls = std::make_unique<int>();

    bool operator()(int lhs, int rhs) & {
      ++*calls;
      return lhs < rhs;
    }
  };
  struct Projection {
    std::unique_ptr<int> calls = std::make_unique<int>();

    int operator()(int value) & {
      ++*calls;
      return value / 2;
    }
  };

  constexpr std::array values{2, 6, 7, 16};
  auto const first = values.begin();
  auto const last = values.end();
  Compare comp;
  Projection proj;
  EXPECT_EQ(
      folly::bisect_lower_bound<policy>(
          first, last, 3, std::ref(comp), std::ref(proj)),
      first + 1);
  EXPECT_EQ(
      folly::bisect_upper_bound<policy>(
          first, last, 3, std::ref(comp), std::ref(proj)),
      first + 3);
  EXPECT_EQ(
      folly::bisect_equal_range<policy>(
          first, last, 3, std::ref(comp), std::ref(proj)),
      std::pair(first + 1, first + 3));
  EXPECT_GT(*comp.calls, 0);
  EXPECT_GT(*proj.calls, 0);
}

TYPED_TEST(BisectTest, BoundsAreConstexpr) {
  constexpr auto policy = TypeParam::value;
  static_assert([] {
    constexpr std::array values{1, 3, 3, 8};
    auto const first = values.begin();
    auto const last = values.end();
    return folly::bisect_lower_bound<policy>(first, last, 3) == first + 1 &&
        folly::bisect_upper_bound<policy>(first, last, 3) == first + 3 &&
        folly::bisect_equal_range<policy>(first, last, 3) ==
        std::pair(first + 1, first + 3);
  }());
}

} // namespace
