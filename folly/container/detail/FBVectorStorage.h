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
#include <cstddef>
#include <cstdlib>

#include <folly/Portability.h>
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
      return capacity * 2;
    }
    return (capacity * 3 + 1) / 2;
  }

  FOLLY_ALWAYS_INLINE std::size_t allocation_size(
      std::size_t bytes) const noexcept {
    return folly::goodMallocSize(bytes);
  }

  FOLLY_ALWAYS_INLINE std::size_t good_capacity(
      std::size_t count) const noexcept {
    return allocation_size(bytes_for(count)) / element_size;
  }

  FOLLY_ALWAYS_INLINE std::size_t bytes_for(std::size_t count) const noexcept {
    return count * element_size;
  }

  FOLLY_ALWAYS_INLINE void* allocate(std::size_t count) const {
    return folly::checkedMalloc(bytes_for(count));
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
