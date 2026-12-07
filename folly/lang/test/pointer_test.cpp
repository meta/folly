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

#include <folly/lang/pointer.h>

#include <array>
#include <span>
#include <string>

#include <folly/portability/GTest.h>

TEST(PointerTest, InRange) {
  std::array<int, 4> a = {1, 2, 3, 4};
  auto const* const f = a.data();
  auto const* const l = f + a.size();
  EXPECT_TRUE(folly::pointer_in_range(f, l, f));
  EXPECT_TRUE(folly::pointer_in_range(f, l, f + 3));
  EXPECT_FALSE(folly::pointer_in_range(f, l, l)); // one-past-the-end
  EXPECT_FALSE(folly::pointer_in_range(f, l, f - 1));
  int other = 0;
  EXPECT_FALSE(folly::pointer_in_range(f, l, &other));
  EXPECT_FALSE(folly::pointer_in_range(f, f, f)); // empty range
}

TEST(PointerTest, InRangeMixedTypes) {
  std::string s = "hello";
  auto const* const p = static_cast<void const*>(s.data() + 1);
  EXPECT_TRUE(folly::pointer_in_range(s.data(), s.data() + s.size(), p));
  EXPECT_FALSE(folly::pointer_in_range(s.data(), s.data() + s.size(), nullptr));
}

TEST(PointerTest, InRangeSpan) {
  std::array<int, 4> a = {1, 2, 3, 4};
  std::span<int const> s{a};
  EXPECT_TRUE(folly::pointer_in_range(s, a.data()));
  EXPECT_TRUE(folly::pointer_in_range(s, a.data() + 3));
  EXPECT_FALSE(folly::pointer_in_range(s, a.data() + 4));
  int other = 0;
  EXPECT_FALSE(folly::pointer_in_range(s, &other));
}

TEST(PointerTest, Overlapping) {
  std::array<int, 8> a = {};
  auto const* const f = a.data();
  EXPECT_TRUE(folly::overlapping_range(f, f + 4, f + 2, f + 6));
  EXPECT_TRUE(folly::overlapping_range(f, f + 8, f + 2, f + 6)); // containment
  EXPECT_TRUE(
      folly::overlapping_range(f + 2, f + 6, f + 2, f + 6)); // identical
  EXPECT_FALSE(folly::overlapping_range(f, f + 4, f + 4, f + 8)); // adjacent
  EXPECT_FALSE(folly::overlapping_range(f, f + 2, f + 4, f + 8)); // disjoint
  EXPECT_FALSE(folly::overlapping_range(f, f, f, f)); // both empty
  EXPECT_FALSE(folly::overlapping_range(f, f, f, f + 8)); // one empty
  EXPECT_FALSE(
      folly::overlapping_range(f + 4, f + 4, f, f + 8)); // empty inside
  int other = 0;
  EXPECT_FALSE(folly::overlapping_range(f, f + 8, &other, &other + 1));
}

TEST(PointerTest, OverlappingSpan) {
  std::array<int, 8> a = {};
  std::span<int const> s{a};
  std::span<int const> inner(a.data() + 2, 4);
  std::span<int const> tail(a.data() + 6, 2);
  EXPECT_TRUE(folly::overlapping_range(s, inner));
  EXPECT_FALSE(folly::overlapping_range(inner, tail));
  std::span<int const> empty(a.data() + 4, 0);
  EXPECT_FALSE(folly::overlapping_range(s, empty));
}
