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

#include <folly/Portability.h>
#include <folly/lang/CheckedMath.h>
#include <folly/lang/Exception.h>
#include <folly/memory/Malloc.h>

namespace folly::detail {

struct fbvector_storage_policy {
  std::size_t element_size;
  std::size_t element_alignment;

  // allocate(), deallocate() and resize_in_place() require this to be false:
  // malloc does not guarantee extended alignment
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

  FOLLY_ALWAYS_INLINE std::size_t allocation_size(
      std::size_t bytes) const noexcept {
    return folly::goodMallocSize(bytes);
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
    return folly::checkedMalloc(count * element_size);
  }

  FOLLY_ALWAYS_INLINE void deallocate(
      void* data, std::size_t /*capacity*/) const noexcept {
    std::free(data);
  }

  FOLLY_ALWAYS_INLINE std::size_t resize_in_place(
      void* data, std::size_t size, std::size_t extra) const noexcept {
    return xallocx(data, size, extra, 0);
  }
};

} // namespace folly::detail
