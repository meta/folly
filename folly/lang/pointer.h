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

#include <functional>
#include <span>

namespace folly {

/// pointer_in_range_fn, pointer_in_range
///
/// Returns true if ptr designates an element of [first, last).
/// Empty ranges contain nothing, and the one-past-the-end pointer
/// is not an element.
///
/// Always defined behavior, even though comparison operations on
/// pointers from distinct allocations may be undefined behavior.
///
/// mimic: std::pointer_in_range, p3234r1
struct pointer_in_range_fn {
  template <typename T>
  constexpr bool operator()(
      T const* first, T const* last, void const* ptr) const noexcept {
    auto const less = std::less<void const*>{};
    return !less(ptr, first) && less(ptr, last);
  }

  template <typename T>
  constexpr bool operator()(
      std::span<T> range, void const* ptr) const noexcept {
    return (*this)(range.data(), range.data() + range.size(), ptr);
  }
};
inline constexpr pointer_in_range_fn pointer_in_range{};

/// overlapping_range_fn, overlapping_range
///
/// Returns true if [first1, last1) and [first2, last2) share at
/// least one element. For clarity:
/// * Empty ranges never overlap any ranges.
/// * Adjacent ranges do not overlap each other.
struct overlapping_range_fn {
  template <typename T, typename U>
  constexpr bool operator()(
      T const* first1, T const* last1, U const* first2, U const* last2)
      const noexcept {
    auto const less = std::less<void const*>{};
    return less(first1, last1) && less(first2, last2) && less(first1, last2) &&
        less(first2, last1);
  }

  template <typename T, typename U>
  constexpr bool operator()(std::span<T> a, std::span<U> b) const noexcept {
    return (*this)(
        a.data(), a.data() + a.size(), b.data(), b.data() + b.size());
  }
};
inline constexpr overlapping_range_fn overlapping_range{};

} // namespace folly
