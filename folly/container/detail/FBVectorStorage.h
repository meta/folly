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

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>

#include <folly/ConstexprMath.h>
#include <folly/Memory.h>
#include <folly/Portability.h>
#include <folly/lang/CheckedMath.h>
#include <folly/lang/Exception.h>
#include <folly/memory/Malloc.h>

namespace folly::detail {

struct fbvector_storage_policy {
  std::size_t element_size;
  std::size_t element_alignment;

  FOLLY_ALWAYS_INLINE constexpr bool is_over_aligned() const noexcept {
    return element_alignment > alignof(std::max_align_t);
  }

  // capacity after appending to a full vector of `capacity` elements
  FOLLY_ALWAYS_INLINE constexpr std::size_t push_back_capacity(
      std::size_t capacity) const noexcept {
    if (capacity == 0) {
      return std::max(64 / element_size, std::size_t(1));
    }
    if (capacity < folly::jemallocMinInPlaceExpandable / element_size) {
      return capacity * 2;
    }
    if (capacity > 4096 * 32 / element_size) {
      // saturated, so that sizing the allocation reports the overflow
      std::size_t doubled = 0;
      if (!folly::checked_mul(&doubled, capacity, std::size_t{2})) {
        return std::size_t(-1);
      }
      return doubled;
    }
    return (capacity * 3 + 1) / 2;
  }

  FOLLY_ALWAYS_INLINE constexpr int mallocx_flags() const noexcept {
    if (!is_over_aligned()) {
      return 0;
    }
    const auto lg_align = folly::constexpr_log2(element_alignment);
    return static_cast<int>(MALLOCX_LG_ALIGN(lg_align));
  }

  FOLLY_ALWAYS_INLINE std::size_t allocation_size(
      std::size_t bytes) const noexcept {
    // where jemalloc serves malloc, aligned_malloc is its posix_memalign,
    // except on Windows
    if (!is_over_aligned() || folly::kIsWindows || !folly::usingJEMalloc()) {
      return folly::goodMallocSize(bytes);
    }
    if (bytes == 0) {
      return 0;
    }
    // like goodMallocSize, keep the request when nallocx cannot size it
    const auto size = nallocx(bytes, mallocx_flags());
    return size ? size : bytes;
  }

  FOLLY_ALWAYS_INLINE std::size_t good_capacity(std::size_t count) const {
    return allocation_size(bytes_for(count)) / element_size;
  }

  FOLLY_ALWAYS_INLINE std::size_t bytes_for(std::size_t count) const {
    std::size_t bytes = 0;
    if (!folly::checked_mul(&bytes, count, element_size)) {
      folly::throw_exception<std::length_error>("fbvector capacity overflow");
    }
    return bytes;
  }

  // requires count * element_size not to overflow
  FOLLY_ALWAYS_INLINE void* allocate(std::size_t count) const {
    assert(count <= std::size_t(-1) / element_size);
    const auto bytes = count * element_size;
    if (!is_over_aligned()) {
      return folly::checkedMalloc(bytes);
    }
    if (bytes == 0) {
      return nullptr;
    }
    void* const data = folly::aligned_malloc(bytes, element_alignment);
    if (!data) {
      folly::throw_exception<std::bad_alloc>();
    }
    return data;
  }

  FOLLY_ALWAYS_INLINE void deallocate(
      void* data, std::size_t /*capacity*/) const noexcept {
    // unsized: after xallocx, capacity need not determine the allocation size
    if (!is_over_aligned()) {
      std::free(data);
    } else {
      folly::aligned_free(data);
    }
  }

  FOLLY_ALWAYS_INLINE std::size_t resize_in_place(
      void* data, std::size_t size, std::size_t extra) const noexcept {
    if (folly::kIsWindows && is_over_aligned()) {
      return 0;
    }
    return xallocx(data, size, extra, mallocx_flags());
  }
};

} // namespace folly::detail
