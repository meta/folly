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
#include <cstdint>
#include <stdexcept>

#include <folly/lang/Exception.h>

namespace folly {

enum class ordering : std::int8_t { lt = -1, eq = 0, gt = 1 };

template <typename T>
constexpr ordering to_ordering(T c) {
  return ordering(int(c < T(0)) * -1 + int(c > T(0)));
}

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

namespace detail {

template <typename I1, typename I2, typename C = std::compare_three_way>
constexpr auto lexicographical_compare_three_way(
    I1 first1, I1 last1, I2 first2, I2 last2, C cmp = {})
    -> decltype(cmp(*first1, *first2)) {
  using result_type = decltype(cmp(*first1, *first2));
  for (; first1 != last1 && first2 != last2; ++first1, ++first2) {
    const auto result = cmp(*first1, *first2);
    if (result != 0) {
      return result;
    }
  }
  if (first1 != last1) {
    return result_type::greater;
  }
  if (first2 != last2) {
    return result_type::less;
  }
  return result_type::equivalent;
}

// Maps a three-way comparison result to bool for the predicate selected by
// the (o, ne) pair. Accepts folly::ordering and the standard ordering types.
// Note the standard branch spells each predicate directly (is_lteq rather
// than !is_gt): negation would wrongly succeed on partial_ordering::unordered.
template <ordering o, bool ne, typename R>
constexpr bool cmp_to_bool(R r) {
  if constexpr (std::same_as<std::remove_cvref_t<R>, ordering>) {
    return ne ^ (r == o);
  } else if constexpr (o == ordering::eq) {
    return ne ? std::is_neq(r) : std::is_eq(r);
  } else if constexpr (o == ordering::lt) {
    return ne ? std::is_gteq(r) : std::is_lt(r);
  } else {
    return ne ? std::is_lteq(r) : std::is_gt(r);
  }
}

template <typename C, ordering o, bool ne>
struct cmp_pred : private C {
  using C::C;

  template <typename A, typename B>
  constexpr bool operator()(A&& a, B&& b) const {
    return cmp_to_bool<o, ne>(
        C::operator()(static_cast<A&&>(a), static_cast<B&&>(b)));
  }
};

} // namespace detail

template <typename C>
struct compare_equal_to : detail::cmp_pred<C, ordering::eq, 0> {
  using detail::cmp_pred<C, ordering::eq, 0>::cmp_pred;
};

template <typename C>
struct compare_not_equal_to : detail::cmp_pred<C, ordering::eq, 1> {
  using detail::cmp_pred<C, ordering::eq, 1>::cmp_pred;
};

template <typename C>
struct compare_less : detail::cmp_pred<C, ordering::lt, 0> {
  using detail::cmp_pred<C, ordering::lt, 0>::cmp_pred;
};

template <typename C>
struct compare_less_equal : detail::cmp_pred<C, ordering::gt, 1> {
  using detail::cmp_pred<C, ordering::gt, 1>::cmp_pred;
};

template <typename C>
struct compare_greater : detail::cmp_pred<C, ordering::gt, 0> {
  using detail::cmp_pred<C, ordering::gt, 0>::cmp_pred;
};

template <typename C>
struct compare_greater_equal : detail::cmp_pred<C, ordering::lt, 1> {
  using detail::cmp_pred<C, ordering::lt, 1>::cmp_pred;
};

} // namespace folly
