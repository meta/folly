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

#include <folly/container/FBVectorErased.h>

#include <cstring>
#include <limits>
#include <stdexcept>

#include <folly/ScopeGuard.h>
#include <folly/lang/CheckedMath.h>
#include <folly/lang/Exception.h>

namespace folly {
namespace {

void* offset(void* data, std::size_t bytes) noexcept {
  return data ? static_cast<char*>(data) + bytes : nullptr;
}
const void* offset(const void* data, std::size_t bytes) noexcept {
  return data ? static_cast<const char*>(data) + bytes : nullptr;
}

std::size_t byte_distance(const void* first, const void* last) noexcept {
  return first == last
      ? 0
      : static_cast<std::size_t>(
            static_cast<const char*>(last) - static_cast<const char*>(first));
}

} // namespace

fbvector_erased_ops::state fbvector_erased_ops::read_(
    const void* vector) const noexcept {
  state value;
  access_(const_cast<void*>(vector), &value, action::Read);
  return value;
}

void fbvector_erased_ops::write_(void* vector, state value) const noexcept {
  access_(vector, &value, action::Write);
}

void fbvector_erased_ops::construct_(void* vector) const noexcept {
  access_(vector, nullptr, action::Construct);
}

void fbvector_erased_ops::end_lifetime_(void* vector) const noexcept {
  access_(vector, nullptr, action::Destroy);
}

void* fbvector_erased_ops::allocate_(std::size_t capacity) const {
  if (!storage_policy().is_over_aligned()) {
    return storage_policy().allocate(capacity);
  }
  // std::allocator<T>, as fbvector<T> uses for these elements
  detail::fbvector_erased_buffer buffer{nullptr, capacity};
  access_(nullptr, &buffer, action::AllocateStorage);
  return buffer.data;
}

void fbvector_erased_ops::deallocate_(
    void* data, std::size_t capacity) const noexcept {
  if (!storage_policy().is_over_aligned()) {
    storage_policy().deallocate(data, capacity);
  } else if (data) {
    detail::fbvector_erased_buffer buffer{data, capacity};
    access_(nullptr, &buffer, action::DeallocateStorage);
  }
}

void fbvector_erased_ops::deallocate_(state value) const noexcept {
  deallocate_(
      value.data, byte_distance(value.data, value.end_cap) / element_size());
}

void fbvector_erased_ops::construct(void* vector) const noexcept {
  construct_(vector);
}

bool fbvector_erased_ops::bytewise(action ctor) const noexcept {
  if (ctor == action::CopyConstructElement) {
    return trivially_copy_constructible_;
  }
  if (ctor == action::MoveConstructElement) {
    return trivially_move_constructible_;
  }
  return false;
}

void fbvector_erased_ops::construct_element(
    void* dest, const void* source, action ctor) const {
  // as fbvector, which constructs a single element with placement new
  if (!class_placement_new_ && bytewise(ctor)) {
    std::memcpy(dest, source, element_size());
  } else {
    access_(dest, const_cast<void*>(source), ctor);
  }
}

void fbvector_erased_ops::destruct_range(
    void* first, void* last) const noexcept {
  if (!trivially_destructible_) {
    for (; first != last; first = offset(first, element_size())) {
      access_(first, nullptr, action::DestroyElement);
    }
  }
}

void fbvector_erased_ops::destroy(void* vector) const noexcept {
  const auto old = read_(vector);
  destruct_range(old.data, old.end_sz);
  deallocate_(old);
  end_lifetime_(vector);
}

std::size_t fbvector_erased_ops::size(const void* vector) const noexcept {
  const auto value = read_(vector);
  return byte_distance(value.data, value.end_sz) / element_size();
}
std::size_t fbvector_erased_ops::capacity(const void* vector) const noexcept {
  const auto value = read_(vector);
  return byte_distance(value.data, value.end_cap) / element_size();
}
void* fbvector_erased_ops::data(void* vector) const noexcept {
  return read_(vector).data;
}
const void* fbvector_erased_ops::data(const void* vector) const noexcept {
  return read_(vector).data;
}

void fbvector_erased_ops::clear(void* vector) const noexcept {
  auto old = read_(vector);
  destruct_range(old.data, old.end_sz);
  old.end_sz = old.data;
  write_(vector, old);
}

void fbvector_erased_ops::construct_range(
    void* dest, const void* source, std::size_t bytes, action ctor) const {
  if (bytes == 0) {
    return;
  }
  if (!source && zero_initializable_) {
    std::memset(dest, 0, bytes);
    return;
  }
  auto* current = dest;
  const auto* const last = offset(dest, bytes);
  auto rollback = makeGuard([&] {
    if (source) {
      destruct_range(dest, current);
    } else if (!trivially_destructible_) {
      // in reverse, as fbvector's default construction does
      while (current != dest) {
        current = static_cast<char*>(current) - element_size();
        access_(current, nullptr, action::DestroyElement);
      }
    }
  });
  for (; current != last; current = offset(current, element_size())) {
    if (source) {
      access_(current, const_cast<void*>(source), ctor);
      source = offset(source, element_size());
    } else {
      access_(current, nullptr, action::DefaultConstructElement);
    }
  }
  rollback.dismiss();
}

void fbvector_erased_ops::copy_range(
    void* dest, const void* source, std::size_t bytes) const {
  if (trivially_copyable_) {
    if (bytes != 0) {
      std::memcpy(dest, source, bytes);
    }
    return;
  }
  construct_range(dest, source, bytes, action::CopyConstructElement);
}

void fbvector_erased_ops::assign_range(
    void* dest, const void* source, std::size_t bytes) const {
  if (trivially_copy_assignable_) {
    if (bytes != 0) {
      std::memcpy(dest, source, bytes);
    }
    return;
  }
  const auto* const last = offset(dest, bytes);
  while (dest != last) {
    access_(dest, const_cast<void*>(source), action::CopyAssignElement);
    dest = offset(dest, element_size());
    source = offset(source, element_size());
  }
}

void fbvector_erased_ops::relocate(void* dest, state source) const {
  const auto bytes = byte_distance(source.data, source.end_sz);
  if (bytes == 0) {
    return;
  }
  // as fbvector: by move, a trivially copyable element bytewise
  if (trivially_relocatable_ || (relocate_by_move_ && trivially_copyable_)) {
    std::memcpy(dest, source.data, bytes);
  } else {
    construct_range(
        dest,
        source.data,
        bytes,
        relocate_by_move_
            ? action::MoveConstructElement
            : action::RelocateCopyElement);
  }
}

fbvector_erased_ops::state fbvector_erased_ops::reallocate(
    state old, std::size_t capacity) const {
  const auto bytes = byte_distance(old.data, old.end_sz);
  auto* const buffer = allocate_(capacity);
  auto rollback = makeGuard([&] { deallocate_(buffer, capacity); });
  relocate(buffer, old);
  rollback.dismiss();
  if (!trivially_relocatable_) {
    destruct_range(old.data, old.end_sz);
  }
  deallocate_(old);
  return {
      buffer,
      offset(buffer, bytes),
      offset(buffer, capacity * element_size()),
  };
}

fbvector_erased_ops::state fbvector_erased_ops::reserve_state(
    state old, std::size_t requested) const {
  const auto capacity_bytes = byte_distance(old.data, old.end_cap);
  const auto capacity = storage_policy().good_capacity(requested);
  const auto bytes =
      storage_policy().allocation_size(storage_policy().bytes_for(requested));
  if (old.data && usingJEMalloc() && !storage_policy().is_over_aligned() &&
      capacity_bytes >= jemallocMinInPlaceExpandable) {
    if (storage_policy().resize_in_place(old.data, bytes, 0) == bytes) {
      old.end_cap = offset(old.data, bytes - bytes % element_size());
      return old;
    }
  }
  return reallocate(old, capacity);
}

bool fbvector_erased_ops::reserve(void* vector, std::size_t requested) const {
  if (!can_reserve()) {
    return false;
  }
  const auto old = read_(vector);
  if (requested <= byte_distance(old.data, old.end_cap) / element_size()) {
    return true;
  }
  // as fbvector, whose max_size is the most elements whose bytes fit a size_t
  if (requested > std::numeric_limits<std::size_t>::max() / element_size()) {
    throw_exception<std::length_error>("reserve: beyond max-size");
  }
  write_(vector, reserve_state(old, requested));
  return true;
}

bool fbvector_erased_ops::resize(void* vector, std::size_t requested) const {
  if (!can_resize()) {
    return false;
  }
  auto old = read_(vector);
  const auto size_bytes = byte_distance(old.data, old.end_sz);
  if (requested <= size_bytes / element_size()) {
    auto* const next_end = offset(old.data, requested * element_size());
    destruct_range(next_end, old.end_sz);
    old.end_sz = next_end;
    write_(vector, old);
    return true;
  }
  const auto capacity = byte_distance(old.data, old.end_cap) / element_size();
  // as fbvector, which checks the end of the elements it constructs
  std::size_t requested_bytes = 0;
  if (!checked_mul(&requested_bytes, requested, element_size())) {
    throw_exception<std::length_error>("FBVector exceeded max size.");
  }
  if (requested > capacity) {
    old = reserve_state(old, requested);
    write_(vector, old);
  }
  construct_range(
      old.end_sz,
      nullptr,
      requested_bytes - size_bytes,
      action::DefaultConstructElement);
  old.end_sz = offset(old.data, requested_bytes);
  write_(vector, old);
  return true;
}

bool fbvector_erased_ops::shrink_to_fit(void* vector) const noexcept {
  if (!can_shrink_to_fit()) {
    return false;
  }
  auto old = read_(vector);
  if (old.data == old.end_sz) {
    deallocate_(old);
    write_(vector, {});
    return true;
  }
  const auto bytes =
      storage_policy().allocation_size(byte_distance(old.data, old.end_sz));
  const auto capacity = bytes / element_size();
  const auto capacity_bytes = capacity * element_size();
  if (capacity_bytes >= byte_distance(old.data, old.end_cap)) {
    return true;
  }
  if (usingJEMalloc() && !storage_policy().is_over_aligned() &&
      bytes >= jemallocMinInPlaceExpandable &&
      storage_policy().resize_in_place(old.data, bytes, 0) == bytes) {
    old.end_cap = offset(old.data, capacity_bytes);
    write_(vector, old);
    return true;
  }
  catch_exception([&] { write_(vector, reallocate(old, capacity)); }, [] {});
  return true;
}

fbvector_erased_ops::state fbvector_erased_ops::copy_storage(
    state source) const {
  const auto bytes = byte_distance(source.data, source.end_sz);
  if (bytes == 0) {
    return {};
  }
  const auto capacity = storage_policy().good_capacity(bytes / element_size());
  auto* const buffer = allocate_(capacity);
  auto rollback = makeGuard([&] { deallocate_(buffer, capacity); });
  copy_range(buffer, source.data, bytes);
  rollback.dismiss();
  return {
      buffer,
      offset(buffer, bytes),
      offset(buffer, capacity * element_size()),
  };
}

bool fbvector_erased_ops::copy_construct(void* dest, const void* source) const {
  if (!can_copy_construct()) {
    return false;
  }
  const auto next = copy_storage(read_(source));
  construct_(dest);
  write_(dest, next);
  return true;
}

void fbvector_erased_ops::move_construct(
    void* dest, void* source) const noexcept {
  const auto old = read_(source);
  construct_(dest);
  write_(dest, old);
  write_(source, {});
}

bool fbvector_erased_ops::assign_copy(void* dest, const void* source) const {
  if (!can_assign_copy()) {
    return false;
  }
  if (dest == source) {
    return true;
  }
  const auto src = read_(source);
  auto old = read_(dest);
  const auto bytes = byte_distance(src.data, src.end_sz);
  const auto size_bytes = byte_distance(old.data, old.end_sz);
  if (bytes > byte_distance(old.data, old.end_cap)) {
    destruct_range(old.data, old.end_sz);
    deallocate_(old);
    write_(dest, {});
    const auto capacity =
        storage_policy().good_capacity(bytes / element_size());
    auto* const buffer = allocate_(capacity);
    auto* const end_cap = offset(buffer, capacity * element_size());
    write_(dest, {buffer, buffer, end_cap});
    copy_range(buffer, src.data, bytes);
    write_(dest, {buffer, offset(buffer, bytes), end_cap});
    return true;
  }
  if (bytes <= size_bytes) {
    assign_range(old.data, src.data, bytes);
    auto* const next_end = offset(old.data, bytes);
    destruct_range(next_end, old.end_sz);
    old.end_sz = next_end;
  } else {
    assign_range(old.data, src.data, size_bytes);
    copy_range(old.end_sz, offset(src.data, size_bytes), bytes - size_bytes);
    old.end_sz = offset(old.data, bytes);
  }
  write_(dest, old);
  return true;
}

void fbvector_erased_ops::assign_move(void* dest, void* source) const noexcept {
  if (dest == source) {
    return;
  }
  const auto old = read_(dest);
  write_(dest, read_(source));
  write_(source, old);
}

bool fbvector_erased_ops::append(
    void* vector, const void* element, action ctor) const {
  auto old = read_(vector);
  if (old.end_sz != old.end_cap) {
    construct_element(old.end_sz, element, ctor);
    old.end_sz = offset(old.end_sz, element_size());
    write_(vector, old);
    return true;
  }
  const auto size_bytes = byte_distance(old.data, old.end_sz);
  const auto size = size_bytes / element_size();
  const auto capacity_bytes = byte_distance(old.data, old.end_cap);
  const auto requested =
      storage_policy().push_back_capacity(capacity_bytes / element_size());
  const auto capacity = storage_policy().good_capacity(requested);
  if (old.data && usingJEMalloc() && !storage_policy().is_over_aligned() &&
      capacity_bytes >= jemallocMinInPlaceExpandable) {
    const auto lower =
        storage_policy().allocation_size(storage_policy().bytes_for(size + 1));
    const auto upper =
        storage_policy().allocation_size(storage_policy().bytes_for(requested));
    const auto actual =
        storage_policy().resize_in_place(old.data, lower, upper - lower);
    if (actual >= lower) {
      old.end_cap = offset(old.data, actual - actual % element_size());
      write_(vector, old);
      return append(vector, element, ctor);
    }
  }
  auto* const buffer = allocate_(capacity);
  auto rollback_buffer = makeGuard([&] { deallocate_(buffer, capacity); });
  auto* const tail = offset(buffer, size_bytes);
  construct_element(tail, element, ctor);
  auto rollback_tail = makeGuard([&] {
    destruct_range(tail, offset(tail, element_size()));
  });
  relocate(buffer, old);
  rollback_tail.dismiss();
  if (!trivially_relocatable_) {
    destruct_range(old.data, old.end_sz);
  }
  deallocate_(old);
  write_(
      vector,
      {
          buffer,
          offset(tail, element_size()),
          offset(buffer, capacity * element_size()),
      });
  rollback_buffer.dismiss();
  return true;
}

bool fbvector_erased_ops::append_copy(void* vector, const void* element) const {
  return can_append_copy() &&
      append(vector, element, action::CopyConstructElement);
}

bool fbvector_erased_ops::append_move(void* vector, void* element) const {
  return can_append_move() &&
      append(vector, element, action::MoveConstructElement);
}

} // namespace folly
