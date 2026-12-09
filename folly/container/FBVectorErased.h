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

#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <folly/ConstexprMath.h>
#include <folly/Portability.h>
#include <folly/Traits.h>
#include <folly/container/FBVector.h>
#include <folly/container/detail/FBVectorStorage.h>

namespace folly {

class fbvector_erased_ops;

namespace detail {

struct fbvector_erased_state {
  void* data = nullptr;
  void* end_sz = nullptr;
  void* end_cap = nullptr;
};

struct fbvector_erased_buffer {
  void* data = nullptr;
  std::size_t capacity = 0;
};

template <typename T>
inline constexpr bool fbvector_erased_trivial_copy_v =
    std::is_trivially_copyable_v<T> &&
    std::is_trivially_constructible_v<T, const T&>;

template <typename T>
inline constexpr bool fbvector_erased_trivial_move_v =
    std::is_trivially_copyable_v<T> &&
    std::is_trivially_constructible_v<T, T&&>;

template <typename T>
inline constexpr bool fbvector_erased_trivial_copy_assign_v =
    std::is_trivially_copyable_v<T> && std::is_trivially_copy_assignable_v<T>;

// whether fbvector's construction of an element, `new (p) T(args...)` with `p`
// a named, non-const `T*`, is valid
template <typename T, typename... Args>
inline constexpr bool fbvector_erased_placement_constructible_v =
    requires(T* p, Args&&... args) { new (p) T(std::forward<Args>(args)...); };

// whether that construction calls a placement operator new of T's, with or
// without an alignment argument, which a bytewise copy skips
template <typename T>
inline constexpr bool fbvector_erased_class_placement_new_v = requires(T* p) {
  T::operator new(sizeof(T), p);
} || requires(T* p) {
  T::operator new(sizeof(T), std::align_val_t(alignof(T)), p);
};

// fbvector relocates an element that is not trivially relocatable by move when
// the move cannot throw or the element cannot be copied, and otherwise by copy
// from the non-const element.
template <typename T>
inline constexpr bool fbvector_erased_relocate_by_move_v =
    std::is_nothrow_move_constructible_v<T> || !std::is_copy_constructible_v<T>;

// whether fbvector can relocate its elements: bytewise when trivially
// relocatable or when moved and trivially copyable, and otherwise by
// constructing each element
template <typename T>
inline constexpr bool fbvector_erased_relocatable_v =
    folly::IsRelocatable<T>::value ||
    (fbvector_erased_relocate_by_move_v<T>
         ? std::is_move_constructible_v<T> &&
             (std::is_trivially_copyable_v<T> ||
              fbvector_erased_placement_constructible_v<T, T&&>)
         : fbvector_erased_placement_constructible_v<T, T&>);

// whether fbvector can copy-construct a range of elements, as its copy
// constructor and assign do: bytewise when trivially copyable, and otherwise
// by constructing each element
template <typename T>
inline constexpr bool fbvector_erased_range_copy_constructible_v =
    (std::is_trivially_copyable_v<T> && std::is_copy_constructible_v<T>) ||
    fbvector_erased_placement_constructible_v<T, const T&>;

enum class fbvector_erased_action {
  Read,
  Write,
  Construct,
  Destroy,
  DefaultConstructElement,
  CopyConstructElement,
  MoveConstructElement,
  RelocateCopyElement,
  CopyAssignElement,
  DestroyElement,
  AllocateStorage,
  DeallocateStorage,
};

struct fbvector_erased_access {
 private:
  friend class folly::fbvector_erased_ops;

  template <typename T>
  static void access(void* object, void* other, fbvector_erased_action action) {
    using act = fbvector_erased_action;
    constexpr bool nontrivial_default =
        fbvector_erased_placement_constructible_v<T> &&
        !folly::IsZeroInitializable<T>::value;
    constexpr bool nontrivial_copy =
        fbvector_erased_placement_constructible_v<T, const T&> &&
        (!fbvector_erased_trivial_copy_v<T> ||
         fbvector_erased_class_placement_new_v<T>);
    constexpr bool nontrivial_move =
        fbvector_erased_placement_constructible_v<T, T&&> &&
        (!fbvector_erased_trivial_move_v<T> ||
         fbvector_erased_class_placement_new_v<T>);
    constexpr bool relocate_copy = !folly::IsRelocatable<T>::value &&
        !fbvector_erased_relocate_by_move_v<T> &&
        fbvector_erased_placement_constructible_v<T, T&>;
    constexpr bool nontrivial_copy_assign = std::is_copy_assignable_v<T> &&
        !fbvector_erased_trivial_copy_assign_v<T>;
    constexpr bool over_aligned =
        fbvector_storage_policy{sizeof(T), alignof(T)}.is_over_aligned();
    auto* v = static_cast<fbvector<T>*>(object);
    switch (action) {
      case act::Read:
        *static_cast<fbvector_erased_state*>(other) = {
            v->impl_.b_, v->impl_.e_, v->impl_.z_};
        return;
      case act::Write: {
        const auto next = *static_cast<const fbvector_erased_state*>(other);
        v->impl_.b_ = static_cast<T*>(next.data);
        v->impl_.e_ = static_cast<T*>(next.end_sz);
        v->impl_.z_ = static_cast<T*>(next.end_cap);
        return;
      }
      case act::Construct:
        ::new (object) fbvector<T>();
        return;
      case act::Destroy:
        // the elements and storage are already released, so reusing the
        // vector's storage ends its lifetime without running its destructor
        ::new (object) unsigned char[sizeof(fbvector<T>)];
        return;
      // elements are constructed through a named, non-const T*, as fbvector
      // constructs them
      case act::DefaultConstructElement:
        if constexpr (nontrivial_default) {
          T* element = static_cast<T*>(object);
          new (element) T();
        }
        return;
      case act::CopyConstructElement:
        if constexpr (nontrivial_copy) {
          T* element = static_cast<T*>(object);
          new (element) T(*static_cast<const T*>(other));
        }
        return;
      case act::MoveConstructElement:
        if constexpr (nontrivial_move) {
          T* element = static_cast<T*>(object);
          new (element) T(std::move(*static_cast<T*>(other)));
        }
        return;
      case act::RelocateCopyElement:
        if constexpr (relocate_copy) {
          T* element = static_cast<T*>(object);
          new (element) T(*static_cast<T*>(other));
        }
        return;
      case act::CopyAssignElement:
        if constexpr (nontrivial_copy_assign) {
          *static_cast<T*>(object) = *static_cast<const T*>(other);
        }
        return;
      case act::DestroyElement:
        if constexpr (!std::is_trivially_destructible_v<T>) {
          static_cast<T*>(object)->~T();
        }
        return;
      case act::AllocateStorage:
        if constexpr (over_aligned) {
          auto& buffer = *static_cast<fbvector_erased_buffer*>(other);
          buffer.data = std::allocator<T>().allocate(buffer.capacity);
        }
        return;
      case act::DeallocateStorage:
        if constexpr (over_aligned) {
          const auto buffer =
              *static_cast<const fbvector_erased_buffer*>(other);
          std::allocator<T>().deallocate(
              static_cast<T*>(buffer.data), buffer.capacity);
        }
        return;
    }
  }
};

} // namespace detail

/// fbvector_erased_ops
///
/// Operations on fbvector<T, std::allocator<T>> with T erased, each behaving as
/// the corresponding fbvector<T> operation. Every object and element argument
/// must have the descriptor's exact type. Construction
/// takes suitably aligned raw object storage; destruction ends its lifetime.
/// For moves, destination storage must be outside the source's element storage.
/// An operation returns false, leaving its arguments unchanged, exactly when
/// the corresponding fbvector<T> operation would not compile, whatever the
/// state of its arguments; its can_ query reports that in advance.
/// Allocation and element-construction failures propagate exceptions.
class fbvector_erased_ops {
 public:
  template <typename T>
  constexpr explicit fbvector_erased_ops(tag_t<T>) noexcept
      : zero_initializable_(folly::IsZeroInitializable<T>::value),
        copy_assignable_(std::is_copy_assignable_v<T>),
        default_constructible_(
            detail::fbvector_erased_placement_constructible_v<T>),
        copy_constructible_(
            detail::fbvector_erased_placement_constructible_v<T, const T&>),
        move_constructible_(
            detail::fbvector_erased_placement_constructible_v<T, T&&>),
        range_copy_constructible_(
            detail::fbvector_erased_range_copy_constructible_v<T>),
        trivially_copyable_(std::is_trivially_copyable_v<T>),
        trivially_copy_constructible_(
            detail::fbvector_erased_trivial_copy_v<T>),
        trivially_move_constructible_(
            detail::fbvector_erased_trivial_move_v<T>),
        trivially_copy_assignable_(
            detail::fbvector_erased_trivial_copy_assign_v<T>),
        trivially_destructible_(std::is_trivially_destructible_v<T>),
        trivially_relocatable_(folly::IsRelocatable<T>::value),
        relocate_by_move_(detail::fbvector_erased_relocate_by_move_v<T>),
        relocatable_(detail::fbvector_erased_relocatable_v<T>),
        class_placement_new_(detail::fbvector_erased_class_placement_new_v<T>),
        element_alignment_log2_(folly::constexpr_log2(alignof(T))),
        element_size_(sizeof(T)),
        access_(&detail::fbvector_erased_access::access<T>) {
    static_assert(
        std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>);
    static_assert(sizeof(T) <= kMaxElementSize);
  }

  constexpr std::size_t element_size() const noexcept { return element_size_; }
  constexpr std::size_t element_alignment() const noexcept {
    return std::size_t{1} << element_alignment_log2_;
  }
  constexpr bool can_copy_construct() const noexcept {
    return range_copy_constructible_;
  }
  constexpr bool can_assign_copy() const noexcept {
    return range_copy_constructible_ && copy_assignable_;
  }
  constexpr bool can_append_copy() const noexcept {
    return copy_constructible_ && relocatable_;
  }
  constexpr bool can_append_move() const noexcept {
    return move_constructible_ && relocatable_;
  }
  constexpr bool can_resize() const noexcept {
    return (default_constructible_ || zero_initializable_) && relocatable_;
  }
  constexpr bool can_reserve() const noexcept { return relocatable_; }
  constexpr bool can_shrink_to_fit() const noexcept { return relocatable_; }

  void construct(void* vector) const noexcept;
  void destroy(void* vector) const noexcept;
  std::size_t size(const void* vector) const noexcept;
  std::size_t capacity(const void* vector) const noexcept;
  void* data(void* vector) const noexcept;
  const void* data(const void* vector) const noexcept;
  void clear(void* vector) const noexcept;
  bool reserve(void* vector, std::size_t capacity) const;
  bool resize(void* vector, std::size_t size) const;
  bool shrink_to_fit(void* vector) const noexcept;
  bool copy_construct(void* dest, const void* source) const;
  void move_construct(void* dest, void* source) const noexcept;
  bool assign_copy(void* dest, const void* source) const;
  void assign_move(void* dest, void* source) const noexcept;
  bool append_copy(void* vector, const void* element) const;
  bool append_move(void* vector, void* element) const;

 private:
  using state = detail::fbvector_erased_state;
  using action = detail::fbvector_erased_action;
  using access = void(void*, void*, action);

  static constexpr int kSizeTBits = std::numeric_limits<std::size_t>::digits;
  static constexpr int kElementSizeBits = kSizeTBits < 64 ? kSizeTBits : 43;
  static constexpr std::size_t kMaxElementSize =
      std::numeric_limits<std::size_t>::max() >>
      (kSizeTBits - kElementSizeBits);

  // one word on 64-bit platforms, with the size in the high bits
  std::size_t zero_initializable_ : 1;
  std::size_t copy_assignable_ : 1;
  // one element, by placement new
  std::size_t default_constructible_ : 1;
  std::size_t copy_constructible_ : 1;
  std::size_t move_constructible_ : 1;
  // a range, as fbvector's copy constructor does
  std::size_t range_copy_constructible_ : 1;
  // how fbvector copies, moves, destroys and relocates elements
  std::size_t trivially_copyable_ : 1;
  std::size_t trivially_copy_constructible_ : 1;
  std::size_t trivially_move_constructible_ : 1;
  std::size_t trivially_copy_assignable_ : 1;
  std::size_t trivially_destructible_ : 1;
  std::size_t trivially_relocatable_ : 1;
  std::size_t relocate_by_move_ : 1;
  std::size_t relocatable_ : 1;
  std::size_t class_placement_new_ : 1;
  std::size_t element_alignment_log2_ : 6;
  std::size_t element_size_ : kElementSizeBits;
  access* access_;

  constexpr detail::fbvector_storage_policy storage_policy() const noexcept {
    return {element_size(), element_alignment()};
  }
  state read_(const void* vector) const noexcept;
  void write_(void* vector, state value) const noexcept;
  void construct_(void* vector) const noexcept;
  void end_lifetime_(void* vector) const noexcept;
  void* allocate_(std::size_t capacity) const;
  void deallocate_(void* data, std::size_t capacity) const noexcept;
  void deallocate_(state value) const noexcept;
  bool bytewise(action ctor) const noexcept;
  void construct_element(void* dest, const void* source, action ctor) const;
  void destruct_range(void* first, void* last) const noexcept;
  void construct_range(
      void* dest, const void* source, std::size_t bytes, action ctor) const;
  void copy_range(void* dest, const void* source, std::size_t bytes) const;
  void assign_range(void* dest, const void* source, std::size_t bytes) const;
  void relocate(void* dest, state source) const;
  state reallocate(state old, std::size_t capacity) const;
  state reserve_state(state old, std::size_t requested) const;
  bool append(void* vector, const void* element, action ctor) const;
  state copy_storage(state source) const;
};

/// fbvector_erased_ops_for
///
/// Constant descriptor for fbvector<T, std::allocator<T>>; T must be complete.
template <typename T>
inline constexpr fbvector_erased_ops fbvector_erased_ops_for{tag<T>};

} // namespace folly
