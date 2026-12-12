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

#include <folly/concurrency/container/atomic_grow_array.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <numeric>
#include <ranges>
#include <vector>

#include <folly/lang/Keep.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/testing/DeterministicSchedule.h>

extern "C" FOLLY_KEEP int check_folly_atomic_grow_array_index(
    folly::atomic_grow_array<int>& array, size_t const index) {
  return array[index];
}

static_assert( //
    std::is_nothrow_default_constructible_v< //
        folly::atomic_grow_array<int>::iterator>);
static_assert( //
    std::is_nothrow_default_constructible_v<
        folly::atomic_grow_array<int>::const_iterator>);
static_assert( //
    std::is_nothrow_copy_constructible_v<
        folly::atomic_grow_array<int>::iterator>);
static_assert( //
    std::is_nothrow_copy_constructible_v<
        folly::atomic_grow_array<int>::const_iterator>);
static_assert( //
    std::is_nothrow_constructible_v<
        folly::atomic_grow_array<int>::const_iterator,
        folly::atomic_grow_array<int>::iterator const&>);
static_assert( //
    std::is_nothrow_copy_assignable_v< //
        folly::atomic_grow_array<int>::iterator>);
static_assert( //
    std::is_nothrow_copy_assignable_v<
        folly::atomic_grow_array<int>::const_iterator>);
static_assert( //
    std::is_nothrow_assignable_v<
        folly::atomic_grow_array<int>::const_iterator,
        folly::atomic_grow_array<int>::iterator const&>);

static_assert( //
    std::random_access_iterator<folly::atomic_grow_array<int>::iterator>);
static_assert( //
    std::random_access_iterator<folly::atomic_grow_array<int>::const_iterator>);

static_assert( //
    std::ranges::random_access_range<folly::atomic_grow_array<int>::view>);
static_assert( //
    std::ranges::random_access_range<
        folly::atomic_grow_array<int>::const_view>);

static_assert( //
    std::is_nothrow_default_constructible_v<
        folly::atomic_grow_array<int>::view>);
static_assert( //
    std::is_nothrow_default_constructible_v<
        folly::atomic_grow_array<int>::const_view>);
static_assert( //
    std::is_nothrow_copy_constructible_v< //
        folly::atomic_grow_array<int>::view>);
static_assert( //
    std::is_nothrow_copy_constructible_v<
        folly::atomic_grow_array<int>::const_view>);
static_assert( //
    std::is_nothrow_constructible_v<
        folly::atomic_grow_array<int>::const_view,
        folly::atomic_grow_array<int>::view const&>);
static_assert( //
    std::is_nothrow_copy_assignable_v< //
        folly::atomic_grow_array<int>::view>);
static_assert( //
    std::is_nothrow_copy_assignable_v<
        folly::atomic_grow_array<int>::const_view>);
static_assert( //
    std::is_nothrow_assignable_v<
        folly::atomic_grow_array<int>::const_view,
        folly::atomic_grow_array<int>::view const&>);

struct AtomicGrowArrayTest : testing::Test {
  struct policy_base {
    template <typename V>
    using atom = std::atomic<V>;
  };

  using dsched = folly::test::DeterministicSchedule;
  template <typename V>
  using dsched_atom = folly::test::DeterministicAtomic<V>;
  struct dsched_policy_base {
    template <typename V>
    using atom = dsched_atom<V>;
  };
  using dsched_array = folly::atomic_grow_array<
      int,
      folly::atomic_grow_array_policy_default<int, dsched_atom>>;

  static constexpr size_t dsched_num_seeds = 256;
};

TEST_F(AtomicGrowArrayTest, example) {
  static constexpr size_t max_size = 36;
  struct policy_t : policy_base {
    mutable size_t size_counter{0};
    mutable int item_counter{0};
    size_t grow(size_t /* curr */, size_t /* index */) const {
      if (size_counter < max_size) {
        ++size_counter;
      }
      return size_counter;
    }
    int make() const { return item_counter++; }
  };

  folly::atomic_grow_array<int, policy_t> array{};
  EXPECT_EQ(0, array.size());

  for (size_t i = 0; i < max_size; ++i) {
    EXPECT_EQ(i, array[i]);
    EXPECT_LT(i, array.size());
  }

  EXPECT_EQ(max_size, array.size());
  EXPECT_EQ(max_size, array.as_view().size());
  EXPECT_EQ(max_size, std::as_const(array).as_view().size());
  EXPECT_FALSE(array.empty());
  EXPECT_FALSE(array.as_view().empty());
  EXPECT_FALSE(std::as_const(array).as_view().empty());
}

TEST_F(AtomicGrowArrayTest, empty) {
  folly::atomic_grow_array<std::atomic<int>> array;
  EXPECT_EQ(0, array.size());
  EXPECT_EQ(0, array.as_view().size());
  EXPECT_EQ(0, std::as_const(array).as_view().size());
  EXPECT_TRUE(array.empty());
  EXPECT_TRUE(array.as_view().empty());
  EXPECT_TRUE(std::as_const(array).as_view().empty());

  auto const expected = 0;
  auto const count = [](auto& v) {
    return std::accumulate(v.begin(), v.end(), 0);
  };
  auto const countp = [](auto& v) {
    auto const sum = [](auto a, auto* b) { return a + *b; };
    return std::accumulate(v.begin(), v.end(), 0, sum);
  };
  {
    auto view = array.as_view();
    EXPECT_EQ(expected, count(view));
    auto span = array.as_ptr_span();
    EXPECT_EQ(expected, countp(span));
  }
  {
    auto const view = array.as_view();
    EXPECT_EQ(expected, count(view));
    auto const span = array.as_ptr_span();
    EXPECT_EQ(expected, countp(span));
  }
  {
    auto view = std::as_const(array).as_view();
    EXPECT_EQ(expected, count(view));
    auto span = std::as_const(array).as_ptr_span();
    EXPECT_EQ(expected, countp(span));
  }
  {
    auto const view = std::as_const(array).as_view();
    EXPECT_EQ(expected, count(view));
    auto const span = std::as_const(array).as_ptr_span();
    EXPECT_EQ(expected, countp(span));
  }
}

TEST_F(AtomicGrowArrayTest, iterator) {
  folly::atomic_grow_array<int> array;
  for (int i = 0; i < 4; ++i) {
    array[i] = 3 - i;
  }
  auto view = array.as_view();
  ASSERT_EQ(4, view.size());
  std::ranges::sort(view);
  EXPECT_EQ(
      (std::vector<int>{0, 1, 2, 3}),
      (std::vector<int>(view.begin(), view.end())));

  auto const check = [](auto const b, auto const e) {
    EXPECT_EQ(0, *b);
    EXPECT_EQ(&*b, b.operator->());
    EXPECT_EQ(1, *(b + 1));
    EXPECT_EQ(1, *(1 + b));
    EXPECT_EQ(2, *(e - 2));
    EXPECT_EQ(2, b[2]);
    EXPECT_EQ(4, e - b);

    EXPECT_TRUE(b < e);
    EXPECT_FALSE(e < b);
    EXPECT_FALSE(b < b);
    EXPECT_TRUE(b <= e);
    EXPECT_TRUE(b <= b);
    EXPECT_FALSE(e <= b);
    EXPECT_TRUE(e > b);
    EXPECT_FALSE(b > e);
    EXPECT_FALSE(b > b);
    EXPECT_TRUE(e >= b);
    EXPECT_TRUE(b >= b);
    EXPECT_FALSE(b >= e);

    auto it = e;
    EXPECT_EQ(3, *--it);
    EXPECT_EQ(3, *it--);
    EXPECT_EQ(2, *it);
  };
  check(view.begin(), view.end());
  check(view.cbegin(), view.cend());
}

TEST_F(AtomicGrowArrayTest, stress) {
  constexpr size_t num_iters = size_t(1) << 6;
  constexpr size_t num_threads = size_t(1) << 5;
  constexpr size_t max_size = size_t(1) << 10;

  for (size_t i = 0; i < num_iters; ++i) {
    folly::atomic_grow_array<std::atomic<int>> array;
    std::vector<std::thread> threads(num_threads);
    for (auto& th : threads) {
      th = std::thread([&] {
        for (size_t j = 0; j < max_size; ++j) {
          array[j]++;
        }
      });
    }
    for (auto& th : threads) {
      th.join();
    }
    auto const expected = max_size * num_threads;
    auto const count = [](auto& v) {
      return std::accumulate(v.begin(), v.end(), 0);
    };
    {
      auto view = array.as_view();
      EXPECT_EQ(expected, count(view));
    }
    {
      auto const view = array.as_view();
      EXPECT_EQ(expected, count(view));
    }
    {
      auto view = std::as_const(array).as_view();
      EXPECT_EQ(expected, count(view));
    }
    {
      auto const view = std::as_const(array).as_view();
      EXPECT_EQ(expected, count(view));
    }
  }
}

TEST_F(AtomicGrowArrayTest, dsched_size_matches_capacity_after_racing_growth) {
  for (size_t seed = 0; seed < dsched_num_seeds; ++seed) {
    SCOPED_TRACE(seed);
    dsched sched{dsched::uniform(seed)};
    dsched_array array;
    std::vector<std::thread> threads;
    for (size_t index : {0u, 1u, 3u}) {
      threads.push_back(dsched::thread([&, index] { array[index]; }));
    }
    for (auto& th : threads) {
      dsched::join(th);
    }
    EXPECT_EQ(array.as_view().size(), array.size());
  }
}

TEST_F(AtomicGrowArrayTest, dsched_grow_sees_current_size_after_lost_race) {
  struct policy_t : dsched_policy_base {
    size_t grow(size_t curr, size_t index) const {
      return std::max(2 * curr, index + 1);
    }
    int make() const { return 0; }
  };
  //  a grows from 0 to 3 and b grows from 0 to 2; if b grows first, then a must
  //  grow from 2 to 4, even if a had already begun to grow from 0
  for (size_t seed = 0; seed < dsched_num_seeds; ++seed) {
    SCOPED_TRACE(seed);
    dsched sched{dsched::uniform(seed)};
    folly::atomic_grow_array<int, policy_t> array;
    size_t b_size = 0;
    auto a = dsched::thread([&] { array[2]; });
    auto b = dsched::thread([&] {
      array[1];
      b_size = array.as_view().size();
    });
    dsched::join(a);
    dsched::join(b);
    auto const size = array.as_view().size();
    EXPECT_EQ(b_size == 2 ? 4 : size, size);
    EXPECT_TRUE(size == 3 || size == 4);
  }
}

TEST_F(AtomicGrowArrayTest, dsched_size_monotonic_under_racing_growth) {
  constexpr size_t num_reads = 16;
  for (size_t seed = 0; seed < dsched_num_seeds; ++seed) {
    SCOPED_TRACE(seed);
    dsched sched{dsched::uniform(seed)};
    dsched_array array;
    std::vector<size_t> sizes;
    std::vector<std::thread> threads;
    threads.push_back(dsched::thread([&] {
      for (size_t i = 0; i < num_reads; ++i) {
        sizes.push_back(array.size());
      }
    }));
    for (size_t index : {0u, 1u, 3u}) {
      threads.push_back(dsched::thread([&, index] { array[index]; }));
    }
    for (auto& th : threads) {
      dsched::join(th);
    }
    EXPECT_TRUE(std::is_sorted(sizes.begin(), sizes.end()));
  }
}
