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

#include <atomic>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

#include <folly/Portability.h>
#include <folly/lang/Builtin.h>

namespace folly {

/// bisect_policy
///
/// Request a branch or conditional selection for each probe decision. Both
/// policies use the same probe sequence; the compiler determines the emitted
/// instructions. Measure with the caller's data and target before opting in.
enum class bisect_policy { BranchFull, BranchFree };

namespace detail {

template <bisect_policy Policy, typename Diff>
constexpr Diff bisect_probe_advance(Diff step, bool take) {
  using lim = std::numeric_limits<Diff>;
  constexpr bool use_shift = folly::kIsArchAArch64 && //
      lim::is_integer && //
      lim::is_signed && //
      lim::digits <= 63;
  if (std::is_constant_evaluated()) {
    return take ? step : Diff{0};
  }
  if constexpr (Policy == bisect_policy::BranchFull) {
    if (take) {
      // HACK: inhibit if-conversion without emitting a CPU fence
      std::atomic_signal_fence(std::memory_order_acquire);
      return step;
    }
    return Diff{0};
  } else if constexpr (use_shift) {
    // avoid select-to-branch conversion; step has a clear top bit
    return static_cast<Diff>(
        static_cast<uint64_t>(step) >> (static_cast<unsigned>(!take) * 63));
  } else {
    return FOLLY_BUILTIN_UNPREDICTABLE(take) ? step : Diff{0};
  }
}

// one loop for either a single partition or both bounds
// https://mhdm.dev/posts/sb_lower_bound/
template <bisect_policy Policy, typename Iter, typename Pred, typename Other>
constexpr std::pair<Iter, Iter> bisect_partition_points(
    Iter first, Iter last, Pred& pred, Other& other) {
  auto lower = first;
  auto upper = first;
  auto len = last - first;
  while (len > 0) {
    auto const half = len / 2;
    auto const step = len - half;
    lower += bisect_probe_advance<Policy>(
        step, static_cast<bool>(std::invoke(pred, lower[half])));
    if constexpr (!std::is_same_v<Other, decltype(nullptr)>) {
      upper += bisect_probe_advance<Policy>(
          step, static_cast<bool>(std::invoke(other, upper[half])));
    }
    len = half;
  }
  return {lower, upper};
}

} // namespace detail

/// bisect_partition_point
///
/// Return the first position in [first, last) for which pred is false, or
/// last if none. The range must be partitioned with true elements first.
template <bisect_policy Policy, std::random_access_iterator Iter, typename Pred>
constexpr Iter bisect_partition_point(Iter first, Iter last, Pred pred) {
  auto no_other = nullptr;
  return detail::bisect_partition_points<Policy>(first, last, pred, no_other)
      .first;
}

/// bisect_lower_bound
///
/// Like std::lower_bound, comparing projected elements against key.
/// Use std::ref to pass a comparator or projection by reference.
template <
    bisect_policy Policy,
    std::random_access_iterator Iter,
    typename Key,
    typename Compare = std::less<>,
    typename Proj = std::identity>
constexpr Iter bisect_lower_bound(
    Iter first, Iter last, const Key& key, Compare comp = {}, Proj proj = {}) {
  return bisect_partition_point<Policy>(first, last, [&](auto&& element) {
    return std::invoke(
        comp, std::invoke(proj, static_cast<decltype(element)>(element)), key);
  });
}

/// bisect_upper_bound
///
/// Like std::upper_bound, comparing key against projected elements.
template <
    bisect_policy Policy,
    std::random_access_iterator Iter,
    typename Key,
    typename Compare = std::less<>,
    typename Proj = std::identity>
constexpr Iter bisect_upper_bound(
    Iter first, Iter last, const Key& key, Compare comp = {}, Proj proj = {}) {
  return bisect_partition_point<Policy>(first, last, [&](auto&& element) {
    return !std::invoke(
        comp, key, std::invoke(proj, static_cast<decltype(element)>(element)));
  });
}

/// bisect_equal_range
///
/// Like std::equal_range, comparing projected elements and key. The lower
/// and upper searches have independent probe chains within one loop.
template <
    bisect_policy Policy,
    std::random_access_iterator Iter,
    typename Key,
    typename Compare = std::less<>,
    typename Proj = std::identity>
constexpr std::pair<Iter, Iter> bisect_equal_range(
    Iter first, Iter last, const Key& key, Compare comp = {}, Proj proj = {}) {
  auto lower = [&](auto&& element) {
    return std::invoke(
        comp, std::invoke(proj, static_cast<decltype(element)>(element)), key);
  };
  auto upper = [&](auto&& element) {
    return !std::invoke(
        comp, key, std::invoke(proj, static_cast<decltype(element)>(element)));
  };
  return detail::bisect_partition_points<Policy>(first, last, lower, upper);
}

} // namespace folly
