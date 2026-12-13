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

#include <memory>
#include <type_traits>
#include <utility>

#include <folly/Traits.h>

namespace folly::detail {

template <typename T>
concept reclamation_nothrow_destructible = requires {
  sizeof(T);
} && std::is_nothrow_destructible_v<T>;

template <typename D>
inline constexpr bool is_nothrow_default_delete_v = false;

template <typename T>
inline constexpr bool is_nothrow_default_delete_v<std::default_delete<T>> =
    reclamation_nothrow_destructible<std::remove_extent_t<T>>;

/// nothrow_reclamation_deleter
///
/// Check the deleted type for std::default_delete: its call operator may or
/// may not be declared noexcept, depending on the standard library.
template <typename D, typename Pointer>
concept nothrow_reclamation_deleter =
    (uncvref_instantiated_from<D, std::default_delete> &&
     is_nothrow_default_delete_v<std::remove_cvref_t<D>> &&
     std::is_invocable_v<D, Pointer>) ||
    (!uncvref_instantiated_from<D, std::default_delete> && requires(D d) {
      { d(std::declval<Pointer>()) } noexcept;
    });

} // namespace folly::detail
