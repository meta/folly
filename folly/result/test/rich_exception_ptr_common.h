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

#include <folly/portability/GTest.h>
#include <folly/result/rich_exception_ptr.h>

// All `rich_exception_ptr.h` tests should use `rich_exception_ptr_packed` and
// `rich_exception_ptr_separate` to ensure that they cover both storage types.
// Although slightly redundant, they should also test `rich_exception_ptr`.

#if FOLLY_HAS_RESULT

namespace folly::test {

// A public base that is neither rich nor `std::exception`
struct RichErrMixin {};

// Minimal rich error for tests, with a mixin base
struct RichErr : rich_error_base, RichErrMixin {
  using folly_get_exception_hint_types = rich_error_hints<RichErr>;
};

// `rich_exception_ptr` but storage guaranteed to be separate
class rich_exception_ptr_separate final
    : public folly::detail::rich_exception_ptr_impl<
          rich_exception_ptr_separate,
          folly::detail::rich_exception_ptr_separate_storage> {
  using folly::detail::rich_exception_ptr_impl<
      rich_exception_ptr_separate,
      folly::detail::rich_exception_ptr_separate_storage>::
      rich_exception_ptr_impl;

 public:
  // Avoids MSVC's extra move, see `rich_exception_ptr(Ex)`
  template <std::derived_from<std::exception> Ex>
  explicit rich_exception_ptr_separate(Ex ex) noexcept
      : rich_exception_ptr_impl{
            folly::detail::owned_exception_ctor_t{}, std::move(ex)} {}
};

// `rich_exception_ptr`, with storage guaranteed to be packed
class rich_exception_ptr_packed final
    : public folly::detail::rich_exception_ptr_impl<
          rich_exception_ptr_packed,
          folly::detail::rich_exception_ptr_packed_storage> {
  using folly::detail::rich_exception_ptr_impl<
      rich_exception_ptr_packed,
      folly::detail::rich_exception_ptr_packed_storage>::
      rich_exception_ptr_impl;

 public:
  // Avoids MSVC's extra move, see `rich_exception_ptr(Ex)`
  template <std::derived_from<std::exception> Ex>
  explicit rich_exception_ptr_packed(Ex ex) noexcept
      : rich_exception_ptr_impl{
            folly::detail::owned_exception_ctor_t{}, std::move(ex)} {}
};

} // namespace folly::test

#endif // FOLLY_HAS_RESULT
