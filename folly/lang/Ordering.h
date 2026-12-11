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

#include <compare>
#include <concepts>

namespace folly {

template <typename T>
concept comparison_category = std::same_as<T, std::strong_ordering> ||
    std::same_as<T, std::weak_ordering> ||
    std::same_as<T, std::partial_ordering>;

template <comparison_category Category, std::signed_integral T>
constexpr Category to_ordering(T c) {
  // clang-format off
  return
      c < 0 ? Category::less :
      0 < c ? Category::greater :
      Category::equivalent;
  // clang-format on
}

template <typename C>
struct compare_equal_to : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_eq(C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

template <typename C>
struct compare_not_equal_to : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_neq(C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

template <typename C>
struct compare_less : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_lt(C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

template <typename C>
struct compare_less_equal : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_lteq(
        C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

template <typename C>
struct compare_greater : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_gt(C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

template <typename C>
struct compare_greater_equal : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return std::is_gteq(
        C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

} // namespace folly
