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
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <folly/Traits.h>
#include <folly/lang/Align.h>
#include <folly/lang/Exception.h>
#include <folly/lang/SafeAssert.h>
#include <folly/memory/MemoryResource.h>
#include <folly/memory/SanitizeAddress.h>

// On MSVC an incorrect <version> header gets picked up
#if !defined(_MSC_VER) && __has_include(<version>)
#include <version>
#endif

// libstdc++ string layouts. The COW ABI stores length in the heap rep.
#if defined(_GLIBCXX_STRING)
#if _GLIBCXX_USE_CXX11_ABI
#define FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT 1
#else
#define FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_COW_STRING_LAYOUT 1
#endif
#endif

// The modern libc++ short/long string representation on the known ABIs.
#if defined(_LIBCPP_VERSION) && _LIBCPP_VERSION >= 170000 && \
    defined(_LIBCPP_ABI_VERSION) &&                          \
    (_LIBCPP_ABI_VERSION == 1 || _LIBCPP_ABI_VERSION == 2)
#define FOLLY_DETAIL_UNINIT_USE_LIBCXX_STRING_LAYOUT 1
#endif

// Microsoft STL from VS 2019 16.6 onward, on native container layouts.
#if defined(_MSVC_STL_VERSION) && _MSVC_STL_VERSION >= 142 && \
    _MSVC_STL_UPDATE >= 202002L && !defined(_M_ARM64EC) &&    \
    !defined(_M_HYBRID) && !defined(_M_CEE) &&                \
    (defined(_M_IX86) || defined(_M_X64) || defined(_M_ARM64))
#define FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT 1
#endif

namespace {
// This struct is different in every translation unit.  We use template
// instantiations to define inline freestanding methods.  Since the
// methods are inline it is fine to define them in multiple translation
// units, but the instantiation itself would be an ODR violation if it is
// present in the program more than once.  By tagging the instantiations
// with this struct, we avoid ODR problems for the instantiation while
// allowing the resulting methods to be inline-able.  If you think that
// seems hacky keep reading...
struct FollyMemoryDetailTranslationUnitTag {};
} // namespace
namespace folly {
namespace detail {
// The allocators whose strings FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT
// declares, so that only those strings are detected.
template <typename T, typename Alloc>
inline constexpr bool is_string_resize_without_init_allocator_v =
    std::is_same_v<Alloc, std::allocator<T>>
#if FOLLY_HAS_MEMORY_RESOURCE
    || std::is_same_v<Alloc, std::pmr::polymorphic_allocator<T>>
#endif
    ;

template <typename T, typename Alloc>
void unsafeStringSetLargerSize(
    std::basic_string<T, std::char_traits<T>, Alloc>& s, std::size_t n);
#if defined(_GLIBCXX_VECTOR) || \
    defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT) || defined(_LIBCPP_VECTOR)
template <typename T, typename Alloc>
void unsafeVectorSetLargerSize(std::vector<T, Alloc>& v, std::size_t n);
#else
template <typename T>
void unsafeVectorSetLargerSize(std::vector<T>& v, std::size_t n);
#endif
} // namespace detail

/*
 * This file provides helper functions resizeWithoutInitialization()
 * that can resize containers without constructing or initializing new
 * elements.  Support is provided for std::basic_string, std::pmr::basic_string,
 * std::vector, and any container that exposes resize_without_initialization().
 *
 * IMPORTANT: These functions can be unsafe if used improperly.  If you
 * don't write to an element with index >= oldSize and < newSize, reading
 * the element can expose arbitrary memory contents to the world, including
 * the contents of old strings.  If you're lucky you'll get a segfault,
 * because the kernel is only required to fault in new pages on write
 * access.  MSAN should be able to catch problems in the common case that
 * the string or vector wasn't previously shrunk.
 *
 * Pay extra attention to your failure paths.  For example, if you try
 * to read directly into a caller-provided string, make sure to clear
 * the string when you get an I/O error.
 *
 * You should only use this if you have profiling data from production
 * that shows that this is not a premature optimization.  This code is
 * designed for retroactively optimizing code where touching every element
 * twice (or touching never-used elements once) shows up in profiling,
 * and where restructuring the code to use fixed-length arrays or IOBuf-s
 * would be difficult.
 *
 * NOTE: Just because .resize() shows up in your profile (probably
 * via one of the intrinsic memset implementations) doesn't mean that
 * these functions will make your program faster.  A lot of the cost
 * of memset comes from cache misses, so avoiding the memset can mean
 * that the cache miss cost just gets pushed to the following code.
 * resizeWithoutInitialization can be a win when the contents are bigger
 * than a cache level, because the second access isn't free in that case.
 * It can be a win when the memory is already cached, so touching it
 * doesn't help later code.  It can also be a win if the final length
 * of the string or vector isn't actually known, so the suffix will be
 * chopped off with a second call to .resize().
 */

namespace detail {

/**
 * Like calling s.resize(n), but when growing the string does not
 * initialize new elements.  It is undefined behavior to read from
 * any element added to the string by this method unless it has been
 * written to by an operation that follows this call.
 *
 * No declaration is needed on supported libc++, libstdc++, and Microsoft STL
 * layouts.
 * On libstdc++ and Microsoft STL configurations without a layout backend, use
 * FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(T) for std::basic_string<T>;
 * char and wchar_t are provided by default.
 *
 * IMPORTANT: Read the warning at the top of this header file.
 */

#if defined(FOLLY_DETAIL_UNINIT_USE_LIBCXX_STRING_LAYOUT)

inline constexpr bool uninit_libcxx_string_is_alternate_layout =
#if defined(_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT)
    true;
#else
    false;
#endif

template <typename String>
struct uninit_libcxx_string_layout {
  using value_type = typename String::value_type;
  using pointer = typename String::pointer;
  using size_type = typename String::size_type;

  // On the alternate layout, a 16-byte-aligned fancy pointer with a 32-bit
  // size_type can leave trailing padding after the long flag. The short
  // representation then looks for the flag in a different byte.
  static_assert(
      std::is_pointer_v<pointer>, "libc++ string needs a raw pointer");

  // A 16-bit size_type can cause the same mismatch: with an 8-byte pointer,
  // the alternate long flag is in byte 11 but the short flag is in byte 15.
  static_assert(
      std::numeric_limits<size_type>::digits >= 32,
      "libc++ string needs a size_type with at least 32 bits");

  // The long capacity and long flag together occupy one size_type. Model their
  // storage, not their encoding: the backend never reads or writes them.
  struct default_long_layout {
    size_type capacity;
    size_type size;
    pointer data;
  };

  struct alternate_long_layout {
    pointer data;
    size_type size;
    size_type capacity;
  };

  struct default_short_size {
    unsigned char is_long : 1;
    unsigned char size : 7;
  };

  struct alternate_short_size {
    unsigned char size : 7;
    unsigned char is_long : 1;
  };

  using long_layout = std::conditional_t<
      uninit_libcxx_string_is_alternate_layout,
      alternate_long_layout,
      default_long_layout>;
  using short_size = std::conditional_t<
      uninit_libcxx_string_is_alternate_layout,
      alternate_short_size,
      default_short_size>;

  static constexpr std::size_t long_size_offset =
      uninit_libcxx_string_is_alternate_layout
      ? folly::align_ceil(sizeof(pointer), alignof(size_type))
      : sizeof(size_type);
  static constexpr std::size_t short_data_offset =
      uninit_libcxx_string_is_alternate_layout ? 0 : sizeof(value_type);
  static constexpr std::size_t computed_short_count =
      (sizeof(long_layout) - 1) / sizeof(value_type);
  static constexpr std::size_t short_count =
      computed_short_count > 2 ? computed_short_count : 2;
  static constexpr std::size_t short_storage_size =
      (short_count + 1) * sizeof(value_type);
  static constexpr std::size_t short_size_offset =
      uninit_libcxx_string_is_alternate_layout ? short_storage_size - 1 : 0;
  // The short view also supplies the long/short discriminator. Both views
  // must use the same byte.
  static constexpr bool shares_mode_bit =
      !uninit_libcxx_string_is_alternate_layout ||
      long_size_offset + 2 * sizeof(size_type) == short_size_offset + 1;
  static constexpr bool compatible = shares_mode_bit && short_count <= 128 &&
      sizeof(short_size) == 1 && sizeof(long_layout) <= sizeof(String) &&
      alignof(long_layout) <= alignof(String) &&
      short_storage_size <= sizeof(String);
};

inline constexpr bool uninit_libcxx_string_asan_enabled =
#if !FOLLY_HAS_FEATURE(address_sanitizer) || \
    !defined(_LIBCPP_INSTRUMENTED_WITH_ASAN) || _LIBCPP_VERSION < 180000
    false;
#elif defined(_LIBCPP_ENABLE_ASAN_CONTAINER_CHECKS_FOR_STRING)
    _LIBCPP_ENABLE_ASAN_CONTAINER_CHECKS_FOR_STRING;
#elif _LIBCPP_VERSION >= 200000
    _LIBCPP_INSTRUMENTED_WITH_ASAN;
#elif defined(_LIBCPP_HAS_NO_ASAN)
    false;
#else
    // Older libc++ headers define the instrumentation flag without a value.
    true;
#endif

inline constexpr bool uninit_libcxx_string_asan_annotates_short =
#if defined(_LIBCPP_ENABLE_ASAN_CONTAINER_CHECKS_FOR_STRING)
    false;
#elif defined(_LIBCPP_SHORT_STRING_ANNOTATIONS_ALLOWED)
    _LIBCPP_SHORT_STRING_ANNOTATIONS_ALLOWED;
#elif defined(__APPLE__)
    false;
#else
    true;
#endif

template <typename Alloc, typename Char>
void uninit_libcxx_annotate_string_growth(
    Char* data,
    std::size_t capacity,
    std::size_t old_size,
    std::size_t new_size,
    bool is_short) noexcept {
  if constexpr (uninit_libcxx_string_asan_enabled) {
    constexpr bool annotate_allocator =
#if _LIBCPP_VERSION < 190000
        std::is_same_v<Alloc, std::allocator<Char>>;
#elif defined(_LIBCPP_HAS_ASAN_CONTAINER_ANNOTATIONS_FOR_ALL_ALLOCATORS)
        std::__asan_annotate_container_with_allocator<Alloc>::value;
#else
        false;
#endif
    if (annotate_allocator &&
        (!is_short || uninit_libcxx_string_asan_annotates_short)) {
      folly::sanitizer_annotate_contiguous_container(
          data, data + capacity + 1, data + old_size + 1, data + new_size + 1);
    }
  }
}

// Let reserve() round the allocation after selecting an amortized target.
template <typename String>
auto uninit_libcxx_string_growth_capacity(
    const String& s,
    typename String::size_type capacity,
    typename String::size_type required) -> typename String::size_type {
  using Size = typename String::size_type;
  const auto max_size = s.max_size();
  if (required > max_size) {
    folly::throw_exception<std::length_error>(
        "basic_string resize exceeds max_size");
  }

  const auto doubled =
      capacity > max_size / 2 ? max_size : static_cast<Size>(2 * capacity);
  return required > doubled ? required : doubled;
}

template <typename Char, typename Traits, typename Alloc>
  requires(
      std::is_trivially_destructible_v<Char> &&
      uninit_libcxx_string_layout<
          std::basic_string<Char, Traits, Alloc>>::compatible)
inline void resizeWithoutInitializationImpl(
    std::basic_string<Char, Traits, Alloc>& s, std::size_t n) {
  using String = std::basic_string<Char, Traits, Alloc>;
  using Size = typename String::size_type;
  using Layout = uninit_libcxx_string_layout<String>;
  using ShortSize = typename Layout::short_size;
  if constexpr (
      std::numeric_limits<Size>::digits <
      std::numeric_limits<std::size_t>::digits) {
    if (n > (std::numeric_limits<Size>::max)()) {
      folly::throw_exception<std::length_error>(
          "basic_string resize size exceeds size_type");
    }
  }
  const auto new_size = static_cast<Size>(n);
  const auto old_size = s.size();
  if (new_size <= old_size) {
    s.resize(new_size);
    return;
  }
  if (const auto capacity = s.capacity(); new_size > capacity) {
    s.reserve(uninit_libcxx_string_growth_capacity(s, capacity, new_size));
  }

  auto bytes = std::as_writable_bytes(std::span(std::addressof(s), 1));
  auto* data = s.data();
  const bool is_short = reinterpret_cast<std::byte*>(data) ==
      bytes.data() + Layout::short_data_offset;
  uninit_libcxx_annotate_string_growth<Alloc>(
      data, s.capacity(), old_size, new_size, is_short);
  if (is_short) {
    ShortSize tag{};
    tag.size = static_cast<unsigned char>(new_size);
    std::memcpy(bytes.data() + Layout::short_size_offset, &tag, sizeof(tag));
  } else {
    std::memcpy(
        bytes.data() + Layout::long_size_offset, &new_size, sizeof(new_size));
  }
  Traits::assign(data[new_size], Char{});
}

#elif defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT) || \
    defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_COW_STRING_LAYOUT)

#if defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT)
template <typename String>
struct uninit_libstdcxx_string_layout {
  using Char = typename String::value_type;
  using Alloc = typename String::allocator_type;
  using Pointer = typename String::pointer;
  using Size = typename String::size_type;

  // libstdc++ bits/basic_string.h: _M_dataplus, _M_string_length, storage.
  struct AllocHider : Alloc {
    AllocHider(Pointer, const Alloc&);
    AllocHider(Pointer, Alloc&&);
    Pointer data;
  };

  AllocHider data_plus;
  Size length;
  union {
    Char local[15 / sizeof(Char) + 1];
    Size allocated_capacity;
  };
};

// The allocator base can make the model non-standard-layout, so offsetof
// would warn (and fail under -Werror) for stateful allocators. Derive the
// length offset from sizeof instead: length directly follows data_plus.
template <typename String>
inline constexpr std::size_t uninit_libstdcxx_string_length_offset =
    (sizeof(typename uninit_libstdcxx_string_layout<String>::AllocHider) +
     alignof(typename String::size_type) - 1) /
    alignof(typename String::size_type) * alignof(typename String::size_type);
#else
template <typename String>
struct uninit_libstdcxx_cow_string_rep {
  typename String::size_type length;
  typename String::size_type capacity;
  _Atomic_word refcount;
};
#endif

template <typename Char, typename Traits, typename Alloc>
  requires std::is_trivially_destructible_v<Char>
inline void resizeWithoutInitializationImpl(
    std::basic_string<Char, Traits, Alloc>& s, std::size_t n) {
  using String = std::basic_string<Char, Traits, Alloc>;
  using Size = typename String::size_type;
#if defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT)
  using Layout = uninit_libstdcxx_string_layout<String>;
  static_assert(sizeof(Layout) == sizeof(String));
  static_assert(alignof(Layout) == alignof(String));
#endif
  if constexpr (
      std::numeric_limits<Size>::digits <
      std::numeric_limits<std::size_t>::digits) {
    if (n > (std::numeric_limits<Size>::max)()) {
      folly::throw_exception<std::length_error>(
          "basic_string resize size exceeds size_type");
    }
  }
  const auto new_size = static_cast<Size>(n);
  if (new_size <= s.size()) {
    s.resize(new_size);
    return;
  }
#if defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT)
  if (new_size > s.capacity()) {
    s.reserve(new_size);
  }
  // Write just the real length field; the container is never accessed as
  // Layout.
  auto bytes = std::as_writable_bytes(std::span(std::addressof(s), 1));
  auto* length = bytes.data() + uninit_libstdcxx_string_length_offset<String>;
#else
  // This COW backend supports only libstdc++ 11.1 and later.
  // Since P0966R1, reserve(size_type) does not shrink capacity. It still
  // detaches a shared buffer when the request fits.
  // https://gcc.gnu.org/onlinedocs/gcc-14.2.0/libstdc++/manual/manual/status.html
  // data() preserves the vendor's non-shareable state for mutable access.
  s.reserve(new_size);
  auto* data = s.data();
  auto* length = reinterpret_cast<std::byte*>(data) -
      sizeof(uninit_libstdcxx_cow_string_rep<String>);
#endif
  std::memcpy(length, std::addressof(new_size), sizeof(new_size));
  FOLLY_SAFE_CHECK(
      s.size() == new_size, "libstdc++ string length offset mismatch");
#if defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT)
  auto data = s.begin().base();
#endif
  Traits::assign(data[new_size], Char{});
}

#elif defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT)

template <typename Iterator>
struct uninit_ms_stl_iterator_value;

template <typename Value>
struct uninit_ms_stl_iterator_value<std::_String_iterator<Value>> {
  using type = Value;
};

template <typename Value>
struct uninit_ms_stl_iterator_value<std::_Vector_iterator<Value>> {
  using type = Value;
};

template <typename Container>
using uninit_ms_stl_container_storage = std::_Compressed_pair<
    std::_Rebind_alloc_t<
        typename Container::allocator_type,
        typename Container::value_type>,
    typename uninit_ms_stl_iterator_value<typename Container::iterator>::type>;

template <typename Container>
auto& uninit_ms_stl_container_value(Container& container) noexcept {
  using storage_type = uninit_ms_stl_container_storage<Container>;
  static_assert(sizeof(storage_type) == sizeof(Container));
  static_assert(alignof(storage_type) == alignof(Container));
  // _Mypair is the sole member; the iterator names its actual value type.
  return std::launder(
             reinterpret_cast<storage_type*>(std::addressof(container)))
      ->_Myval2;
}

// VS 2022 added vector annotations in 17.2. The old string headers leave
// _INSERT_STRING_ANNOTATION set when active; 17.4 and 17.5 disabled them.
// Starting in 17.9, an explicit _ANNOTATE_* overrides _DISABLE_*.
#if (                                                            \
    _MSVC_STL_UPDATE >= 202205L && _MSVC_STL_UPDATE < 202302L && \
    defined(_INSERT_STRING_ANNOTATION)) ||                       \
    (_MSVC_STL_UPDATE >= 202302L &&                              \
     ((!defined(_DISABLE_STRING_ANNOTATION) &&                   \
       (defined(__SANITIZE_ADDRESS__) ||                         \
        FOLLY_HAS_FEATURE(address_sanitizer))) ||                \
      (defined(_ANNOTATE_STRING) &&                              \
       (_MSVC_STL_UPDATE >= 202310L ||                           \
        (!defined(__clang__) && !defined(_DISABLE_STRING_ANNOTATION))))))
#define FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_STRING 1
#endif

#if _MSVC_STL_UPDATE >= 202203L &&               \
    ((!defined(_DISABLE_VECTOR_ANNOTATION) &&    \
      (defined(__SANITIZE_ADDRESS__) ||          \
       FOLLY_HAS_FEATURE(address_sanitizer))) || \
     (defined(_ANNOTATE_VECTOR) &&               \
      (_MSVC_STL_UPDATE >= 202310L ||            \
       (!defined(__clang__) && !defined(_DISABLE_VECTOR_ANNOTATION)))))
#define FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_VECTOR 1
#endif

#if defined(FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_STRING) || \
    defined(FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_VECTOR)
#if _MSVC_STL_UPDATE < 202302L
// Before VS 2022 17.6, the STL kept the original end and aligned only
// the beginning. The string implementation measures the alignment search
// range in characters, whereas the vector implementation uses bytes.
template <bool Aligned, typename T>
void uninit_ms_stl_annotate_growth(
    const T* first,
    const T* end,
    const T* old_last,
    const T* new_last,
    std::size_t alignment_extent) noexcept {
  if constexpr (Aligned) {
    folly::sanitizer_annotate_contiguous_container(
        first, end, old_last, new_last);
  } else {
    const auto address = reinterpret_cast<std::uintptr_t>(first);
    const auto aligned = folly::align_ceil(address, std::_Asan_granularity);
    if (aligned - address < alignment_extent) {
      const auto* aligned_first = reinterpret_cast<const char*>(aligned);
      const auto* old_byte = reinterpret_cast<const char*>(old_last);
      const auto* new_byte = reinterpret_cast<const char*>(new_last);
      folly::sanitizer_annotate_contiguous_container(
          aligned_first,
          end,
          old_byte < aligned_first ? aligned_first : old_byte,
          new_byte < aligned_first ? aligned_first : new_byte);
    }
  }
}
#else
template <typename Container>
void uninit_ms_stl_annotate_growth(
    const void* first,
    const void* end,
    const void* old_last,
    const void* new_last) noexcept {
  // VS 2022 17.14 added an allocator-wide opt-out.
#if _MSVC_STL_UPDATE >= 202503L
  if constexpr (!std::_Disable_ASan_container_annotations_for_allocator<
                    typename Container::allocator_type>)
#endif
  {
    if constexpr (
        std::_Container_allocation_minimum_asan_alignment<Container> >=
        std::_Asan_granularity) {
      folly::sanitizer_annotate_contiguous_container(
          first, std::_Get_asan_aligned_after(end), old_last, new_last);
    } else {
      const auto aligned = std::_Get_asan_aligned_first_end(first, end);
      if (aligned._First != aligned._End) {
        folly::sanitizer_annotate_contiguous_container(
            aligned._First,
            aligned._End,
            aligned._Clamp_to_end(old_last),
            aligned._Clamp_to_end(new_last));
      }
    }
  }
}
#endif
#endif

template <typename Char, typename Traits, typename Alloc>
  requires std::is_trivially_destructible_v<Char>
inline void resizeWithoutInitializationImpl(
    std::basic_string<Char, Traits, Alloc>& s, std::size_t n) {
  using string_type = std::basic_string<Char, Traits, Alloc>;
  using size_type = typename string_type::size_type;
  if constexpr (
      std::numeric_limits<size_type>::digits <
      std::numeric_limits<std::size_t>::digits) {
    if (n > (std::numeric_limits<size_type>::max)()) {
      folly::throw_exception<std::length_error>(
          "basic_string resize size exceeds size_type");
    }
  }
  const auto size = static_cast<size_type>(n);
  const auto old_size = s.size();
  if (size <= old_size) {
    s.resize(size);
    return;
  }
  if (size > s.capacity()) {
    s.reserve(size);
  }
  auto& value = uninit_ms_stl_container_value(s);
  auto* data = s.data();
#if defined(FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_STRING)
  using value_type = std::remove_reference_t<decltype(value)>;
  const auto capacity = s.capacity();
#if _MSVC_STL_UPDATE < 202302L
  const bool misaligned_small =
      std::_Size_after_ebco_v<std::_Container_base> % std::_Asan_granularity !=
          0 &&
      value._Myres == value_type::_BUF_SIZE - 1 &&
      reinterpret_cast<std::uintptr_t>(data) % std::_Asan_granularity != 0;
  if (std::_Asan_string_should_annotate && !misaligned_small) {
    uninit_ms_stl_annotate_growth<
        std::_Has_minimum_allocation_alignment_string<string_type>>(
        data,
        data + capacity + 1,
        data + old_size + 1,
        data + size + 1,
        capacity + 1);
  }
#else
  if (_Asan_string_should_annotate && capacity >= value_type::_BUF_SIZE) {
    uninit_ms_stl_annotate_growth<string_type>(
        data, data + capacity + 1, data + old_size + 1, data + size + 1);
  }
#endif
#endif
  value._Mysize = size;
  Traits::assign(data[size], Char{});
}

#elif !defined(_LIBCPP_VERSION)

template <typename T, typename Alloc>
  requires(
      std::is_trivially_destructible_v<T> &&
      is_string_resize_without_init_allocator_v<T, Alloc>)
inline void resizeWithoutInitializationImpl(
    std::basic_string<T, std::char_traits<T>, Alloc>& s, std::size_t n) {
  if (n <= s.size()) {
    s.resize(n);
  } else {
    // careful not to call reserve unless necessary, as it causes
    // shrink_to_fit on many platforms
    if (n > s.capacity()) {
      s.reserve(n);
    }
    unsafeStringSetLargerSize(s, n);
  }
}

#endif

/**
 * Shrinks a vector normally, without requiring default insertion. When growing,
 * exposes storage for the new tail without starting element lifetimes or
 * invoking allocator construction hooks.
 * The caller must construct every new element, using
 * allocator_traits::construct with an allocator that honors the vector's
 * construction contract if the allocator customizes construction. A copy from
 * get_allocator() suffices only if the hook can use it interchangeably. All new
 * elements must be live before any operation, including unwinding, can access
 * or destroy the tail. Do not read values until initialized, including in an
 * allocator destroy hook. Shrinking cannot roll back an unconstructed tail;
 * it runs normal destruction.
 *
 * The audited backends support custom allocators without a declaration.
 * The Microsoft STL legacy backend requires
 * FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(T) in each translation unit for
 * types other than char and unsigned char. std::vector<bool> is not supported.
 *
 * IMPORTANT: Read the warning at the top of this header file.
 */
template <typename T, typename Alloc>
  requires(
      !std::is_same_v<T, bool> &&
      requires(std::vector<T, Alloc>& v, std::size_t n) {
        ::folly::detail::unsafeVectorSetLargerSize(v, n);
      })
void resizeWithoutInitializationImpl(std::vector<T, Alloc>& v, std::size_t n) {
  using Vector = std::vector<T, Alloc>;
  const auto oldSize = v.size();
  if (n <= oldSize) {
    if (n == oldSize) {
      return;
    }
    if constexpr (std::is_move_assignable_v<T>) {
      v.erase(
          v.cbegin() + static_cast<typename Vector::difference_type>(n),
          v.cend());
    } else {
      // Even erasing a suffix requires MoveAssignable.
      for (auto i = oldSize; i > n; --i) {
        v.pop_back();
      }
    }
    return;
  }
  if (n > v.capacity()) {
    using Size = typename Vector::size_type;
    if constexpr (
        std::numeric_limits<Size>::digits <
        std::numeric_limits<std::size_t>::digits) {
      if (n > (std::numeric_limits<Size>::max)()) {
        folly::throw_exception<std::length_error>(
            "vector resize size exceeds size_type");
      }
    }
    v.reserve(static_cast<Size>(n));
  }
  ::folly::detail::unsafeVectorSetLargerSize(v, n);
}

template <typename C, typename... A>
using detect_resize_without_initialization_member =
    decltype(std::declval<C&>().resize_without_initialization(
        std::declval<A>()...));

template <typename C>
using resize_without_initialization_value_type =
    typename std::remove_cvref_t<C>::value_type;

template <typename C>
inline constexpr bool has_resize_without_initialization_member_v =
    is_detected_v<
        detect_resize_without_initialization_member,
        C,
        std::size_t> &&
    std::is_trivially_destructible_v<
        detected_t<resize_without_initialization_value_type, C>>;

struct resize_without_initialization_fn {
  template <typename C>
    requires has_resize_without_initialization_member_v<C>
  void operator()(C& c, std::size_t n) const {
    c.resize_without_initialization(n);
  }

  template <typename C>
  auto operator()(C& c, std::size_t n) const
      -> decltype(resizeWithoutInitializationImpl(c, n)) {
    resizeWithoutInitializationImpl(c, n);
  }
};

} // namespace detail

/// resizeWithoutInitialization
///
/// On successful std::vector growth, this updates the size without starting
/// any new element lifetimes. The caller must construct every new element
/// before any operation can access or destroy the tail, including during
/// unwinding. Use a nonthrowing construction path, including any allocator
/// construct hook, unless the caller can catch a failure and complete
/// construction before the vector can access or destroy an unconstructed slot.
/// Shrinking or clearing runs normal destruction and is not a rollback.
inline constexpr detail::resize_without_initialization_fn
    resizeWithoutInitialization{};

namespace detail {

// This machinery bridges template expansion and macro expansion
#define FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT_IMPL(TYPE, ALLOC)             \
  namespace folly {                                                            \
  namespace detail {                                                           \
  void unsafeStringSetLargerSizeImpl(                                          \
      std::basic_string<TYPE, std::char_traits<TYPE>, ALLOC>& s, std::size_t); \
  template <>                                                                  \
  inline void unsafeStringSetLargerSize<TYPE, ALLOC>(                          \
      std::basic_string<TYPE, std::char_traits<TYPE>, ALLOC> & s,              \
      std::size_t n) {                                                         \
    unsafeStringSetLargerSizeImpl(s, n);                                       \
  }                                                                            \
  }                                                                            \
  }

#if defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT) ||     \
    defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_COW_STRING_LAYOUT) || \
    defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT) || defined(_LIBCPP_VERSION)

// Source compatibility only; these libraries need no instantiations.
#define FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(TYPE)

#elif defined(_MSC_VER)

// The condition under which the MSVC STL annotates strings for ASan.
#if defined(_ANNOTATE_STRING) || !defined(_DISABLE_STRING_ANNOTATION)
#ifdef __SANITIZE_ADDRESS__
#define FOLLY_DETAIL_MSVC_ANNOTATE_STRING
#elif defined(__clang__)
#if __has_feature(address_sanitizer)
#define FOLLY_DETAIL_MSVC_ANNOTATE_STRING
#endif
#endif
#endif

template <typename Tag, typename T, typename A, A Ptr_Eos>
struct MakeUnsafeStringSetLargerSize {
  friend void unsafeStringSetLargerSizeImpl(
      std::basic_string<T>& s, std::size_t n) {
#if _MSC_VER >= 1938 && defined(FOLLY_DETAIL_MSVC_ANNOTATE_STRING)
    const std::size_t n0 = s.size();
#endif
    (s.*Ptr_Eos)(n);
#if _MSC_VER >= 1938 && defined(FOLLY_DETAIL_MSVC_ANNOTATE_STRING)
    // The STL annotates only strings that outgrow the small-string buffer.
    if (_Asan_string_should_annotate &&
        s.capacity() > std::basic_string<T>().capacity()) {
      folly::sanitizer_annotate_contiguous_container(
          &s[0], &s[0] + s.capacity() + 1, &s[0] + n0 + 1, &s[0] + n + 1);
    }
#endif
  }
};

#if _MSC_VER < 1939
#define FOLLY_DETAIL_DECLARE_STD_STRING_RESIZE_WITHOUT_INIT(TYPE) \
  template void std::basic_string<TYPE>::_Eos(std::size_t);       \
  template struct folly::detail::MakeUnsafeStringSetLargerSize<   \
      FollyMemoryDetailTranslationUnitTag,                        \
      TYPE,                                                       \
      void (std::basic_string<TYPE>::*)(std::size_t),             \
      &std::basic_string<TYPE>::_Eos>;                            \
  FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT_IMPL(TYPE, std::allocator<TYPE>)
#else
#define FOLLY_DETAIL_DECLARE_STD_STRING_RESIZE_WITHOUT_INIT(TYPE) \
  template struct folly::detail::MakeUnsafeStringSetLargerSize<   \
      FollyMemoryDetailTranslationUnitTag,                        \
      TYPE,                                                       \
      void (std::basic_string<TYPE>::*)(std::size_t),             \
      &std::basic_string<TYPE>::_Eos>;                            \
  FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT_IMPL(TYPE, std::allocator<TYPE>)
#endif // _MSC_VER < 1939
#else
#warning \
    "No implementation for resizeWithoutInitialization of std::basic_string"
#endif

} // namespace detail
} // namespace folly

// std::pmr::basic_string is not an extern template, so unlike
// std::basic_string its setter needs no explicit instantiation. Where folly
// has no access to the setter, the new chars are initialized.
#if !FOLLY_HAS_MEMORY_RESOURCE
#define FOLLY_DETAIL_DECLARE_PMR_STRING_RESIZE_WITHOUT_INIT(TYPE)
#elif defined(FOLLY_DETAIL_DECLARE_STRING_RESIZE_WITHOUT_INIT)
#define FOLLY_DETAIL_DECLARE_PMR_STRING_RESIZE_WITHOUT_INIT(TYPE) \
  FOLLY_DETAIL_DECLARE_STRING_RESIZE_WITHOUT_INIT(                \
      TYPE, std::pmr::polymorphic_allocator<TYPE>)
#else
#define FOLLY_DETAIL_DECLARE_PMR_STRING_RESIZE_WITHOUT_INIT(TYPE)         \
  namespace folly {                                                       \
  namespace detail {                                                      \
  template <>                                                             \
  inline void                                                             \
  unsafeStringSetLargerSize<TYPE, std::pmr::polymorphic_allocator<TYPE>>( \
      std::basic_string<                                                  \
          TYPE,                                                           \
          std::char_traits<TYPE>,                                         \
          std::pmr::polymorphic_allocator<TYPE>> &                        \
          s,                                                              \
      std::size_t n) {                                                    \
    s.resize(n);                                                          \
  }                                                                       \
  }                                                                       \
  }
#endif

#if defined(FOLLY_DETAIL_DECLARE_STD_STRING_RESIZE_WITHOUT_INIT)
#define FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(TYPE)      \
  FOLLY_DETAIL_DECLARE_STD_STRING_RESIZE_WITHOUT_INIT(TYPE) \
  FOLLY_DETAIL_DECLARE_PMR_STRING_RESIZE_WITHOUT_INIT(TYPE)
#endif

#if defined(FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT) &&             \
    !defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_STRING_LAYOUT) &&     \
    !defined(FOLLY_DETAIL_UNINIT_USE_LIBSTDCXX_COW_STRING_LAYOUT) && \
    !defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT) &&               \
    !defined(_LIBCPP_VERSION)
FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(char)
FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(wchar_t)
#endif

namespace folly {
namespace detail {

// This machinery bridges template expansion and macro expansion
#define FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT_IMPL(TYPE)              \
  namespace folly {                                                      \
  namespace detail {                                                     \
  void unsafeVectorSetLargerSizeImpl(std::vector<TYPE>& v, std::size_t); \
  template <>                                                            \
  inline void unsafeVectorSetLargerSize<TYPE>(                           \
      std::vector<TYPE> & v, std::size_t n) {                            \
    unsafeVectorSetLargerSizeImpl(v, n);                                 \
  }                                                                      \
  }                                                                      \
  }

#if defined(_LIBCPP_VECTOR)

inline constexpr bool uninit_libcxx_vector_size_based =
#if defined(_LIBCPP_ABI_VECTOR_LAYOUT_SIZE_BASED)
    true;
#else
    false;
#endif

template <typename Vector>
using uninit_libcxx_vector_bound = std::conditional_t<
    uninit_libcxx_vector_size_based,
    typename Vector::size_type,
    typename Vector::pointer>;

// The bound follows the begin pointer, whether stored directly in vector or
// in its layout member. Round up to the bound's alignment.
template <typename T, typename Alloc = std::allocator<T>>
inline constexpr std::size_t uninit_libcxx_vector_bound_offset =
    folly::align_ceil(
        sizeof(typename std::vector<T, Alloc>::pointer),
        alignof(uninit_libcxx_vector_bound<std::vector<T, Alloc>>));

inline constexpr bool uninit_libcxx_vector_asan_enabled =
#if defined(_LIBCPP_ENABLE_ASAN_CONTAINER_CHECKS)
    _LIBCPP_ENABLE_ASAN_CONTAINER_CHECKS;
#elif defined(_LIBCPP_HAS_ASAN)
    _LIBCPP_HAS_ASAN;
#elif defined(_LIBCPP_HAS_NO_ASAN)
    false;
#else
    FOLLY_HAS_FEATURE(address_sanitizer);
#endif

template <typename T, typename Alloc>
void unsafeVectorSetLargerSize(std::vector<T, Alloc>& v, std::size_t n) {
  using Vector = std::vector<T, Alloc>;
  using Bound = uninit_libcxx_vector_bound<Vector>;
  [[maybe_unused]] const auto old_size = v.size();

  // ASan annotation must follow the library's policy for the actual allocator.
  constexpr bool annotate =
#if defined(_LIBCPP_HAS_ASAN_CONTAINER_ANNOTATIONS_FOR_ALL_ALLOCATORS)
      std::__asan_annotate_container_with_allocator<Alloc>::value;
#else
      std::is_same_v<Alloc, std::allocator<T>>;
#endif
  if constexpr (uninit_libcxx_vector_asan_enabled && annotate) {
    auto* first = v.data();
    folly::sanitizer_annotate_contiguous_container(
        first, first + v.capacity(), first + old_size, first + n);
  }

  auto bytes = std::as_writable_bytes(std::span(std::addressof(v), 1));
  auto* address = bytes.data() + uninit_libcxx_vector_bound_offset<T, Alloc>;
  if constexpr (uninit_libcxx_vector_size_based) {
    const auto size = static_cast<Bound>(n);
    std::memcpy(address, std::addressof(size), sizeof(size));
  } else {
    auto& end = *std::launder(reinterpret_cast<Bound*>(address));
    end += static_cast<typename Vector::difference_type>(n - old_size);
  }
  FOLLY_SAFE_CHECK(v.size() == n, "libc++ vector bound mismatch");
}

#define FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(TYPE)

#elif defined(_GLIBCXX_VECTOR)
// libstdc++

// Apply the protected member pointer to the real vector, including with fancy
// allocator pointers. No derived object or mirrored vector layout is needed.
template <typename Vector>
struct uninit_libstdcxx_vector_access : Vector {
  static void grow(Vector& v, std::size_t n) {
    auto& impl = v.*&uninit_libstdcxx_vector_access::_M_impl;
    const auto delta = n - v.size();
#if defined(_GLIBCXX_SANITIZE_STD_ALLOCATOR) &&                             \
    defined(_GLIBCXX_SANITIZE_VECTOR) && _GLIBCXX_SANITIZE_STD_ALLOCATOR && \
    _GLIBCXX_SANITIZE_VECTOR
    using Impl = std::remove_reference_t<decltype(impl)>;
    typename Impl::template _Asan<>::_Grow growth(impl, delta);
#endif
    impl._M_finish += static_cast<typename Vector::difference_type>(delta);
#if defined(_GLIBCXX_SANITIZE_STD_ALLOCATOR) &&                             \
    defined(_GLIBCXX_SANITIZE_VECTOR) && _GLIBCXX_SANITIZE_STD_ALLOCATOR && \
    _GLIBCXX_SANITIZE_VECTOR
    growth._M_grew(delta);
#endif
  }
};

#if defined(_GLIBCXX_DEBUG)
template <typename Vector>
struct uninit_libstdcxx_debug_vector_access : Vector {
  static void update_guaranteed_capacity(Vector& v) {
    (v.*&uninit_libstdcxx_debug_vector_access::_M_update_guaranteed_capacity)();
  }
};
#endif

template <typename T, typename Alloc>
void unsafeVectorSetLargerSize(std::vector<T, Alloc>& v, std::size_t n) {
#if defined(_GLIBCXX_DEBUG)
  using Base = std::remove_reference_t<decltype(v._M_base())>;
  uninit_libstdcxx_vector_access<Base>::grow(v._M_base(), n);
  uninit_libstdcxx_debug_vector_access<
      std::vector<T, Alloc>>::update_guaranteed_capacity(v);
#else
  uninit_libstdcxx_vector_access<std::vector<T, Alloc>>::grow(v, n);
#endif
}

#define FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(TYPE)

#elif defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT)

template <typename T, typename Alloc>
void unsafeVectorSetLargerSize(std::vector<T, Alloc>& v, std::size_t n) {
  using vector_type = std::vector<T, Alloc>;
  auto& data = uninit_ms_stl_container_value(v);
  [[maybe_unused]] const auto old_last = data._Mylast;
  const auto new_last =
      data._Myfirst + static_cast<typename vector_type::difference_type>(n);
#if defined(FOLLY_DETAIL_UNINIT_MS_STL_ANNOTATE_VECTOR)
#if _MSVC_STL_UPDATE < 202302L
  if (std::_Asan_vector_should_annotate) {
    uninit_ms_stl_annotate_growth<
        std::_Has_minimum_allocation_alignment<vector_type>>(
        std::_Unfancy(data._Myfirst),
        std::_Unfancy(data._Myend),
        std::_Unfancy(old_last),
        std::_Unfancy(new_last),
        static_cast<std::size_t>(data._Myend - data._Myfirst) * sizeof(T));
  }
#else
  if (_Asan_vector_should_annotate) {
    uninit_ms_stl_annotate_growth<vector_type>(
        std::_Unfancy(data._Myfirst),
        std::_Unfancy(data._Myend),
        std::_Unfancy(old_last),
        std::_Unfancy(new_last));
  }
#endif
#endif
  data._Mylast = new_last;
#if _ITERATOR_DEBUG_LEVEL == 2
  // As in vector::_Resize, only iterators to the old end are orphaned when
  // storage is retained. reserve() already orphans all on reallocation.
  std::_Lockit lock(_LOCK_DEBUG);
  auto** next = &data._Myproxy->_Myfirstiter;
  while (auto* current = *next) {
    if (static_cast<typename vector_type::const_iterator&>(*current)._Ptr ==
        old_last) {
      current->_Myproxy = nullptr;
      *next = current->_Mynextiter;
    } else {
      next = &current->_Mynextiter;
    }
  }
#endif
}

#define FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(TYPE)

#elif defined(_MSC_VER)

// The condition under which the MSVC STL annotates vectors for ASan.
#if defined(_ANNOTATE_VECTOR) || !defined(_DISABLE_VECTOR_ANNOTATION)
#ifdef __SANITIZE_ADDRESS__
#define FOLLY_DETAIL_MSVC_ANNOTATE_VECTOR
#elif defined(__clang__)
#if __has_feature(address_sanitizer)
#define FOLLY_DETAIL_MSVC_ANNOTATE_VECTOR
#endif
#endif
#endif

template <
    typename Tag,
    typename T,
    typename A,
    A Ptr_Mypair,
    typename B,
    B Ptr_Myval2,
    typename C,
    C Ptr_Mylast>
struct MakeUnsafeVectorSetLargerSize : std::vector<T> {
  friend void unsafeVectorSetLargerSizeImpl(std::vector<T>& v, std::size_t n) {
    // v._Mypair._Myval2._Mylast += (n - v.size());
    const std::size_t n0 = v.size();
    ((v.*Ptr_Mypair).*Ptr_Myval2).*Ptr_Mylast += (n - n0);
#if _MSC_VER >= 1932 && defined(FOLLY_DETAIL_MSVC_ANNOTATE_VECTOR)
    // Visual Studio 2022 17.2 to 17.5 declare this flag in std.
    using namespace std;
    if (_Asan_vector_should_annotate) {
      folly::sanitizer_annotate_contiguous_container(
          &v[0], &v[0] + v.capacity(), &v[0] + n0, &v[0] + n);
    }
#endif
  }
};

#define FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(TYPE)                         \
  template struct folly::detail::MakeUnsafeVectorSetLargerSize<                \
      FollyMemoryDetailTranslationUnitTag,                                     \
      TYPE,                                                                    \
      decltype(&std::vector<TYPE>::_Mypair),                                   \
      &std::vector<TYPE>::_Mypair,                                             \
      decltype(&decltype(std::declval<std::vector<TYPE>>()._Mypair)::_Myval2), \
      &decltype(std::declval<std::vector<TYPE>>()._Mypair)::_Myval2,           \
      decltype(&decltype(std::declval<std::vector<TYPE>>()                     \
                             ._Mypair._Myval2)::_Mylast),                      \
      &decltype(std::declval<std::vector<TYPE>>()._Mypair._Myval2)::_Mylast>;  \
  FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT_IMPL(TYPE)

#else
#warning "No implementation for resizeWithoutInitialization of std::vector"
#endif

} // namespace detail
} // namespace folly

#undef FOLLY_DETAIL_MSVC_ANNOTATE_STRING
#undef FOLLY_DETAIL_MSVC_ANNOTATE_VECTOR

#if defined(FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT) &&     \
    !defined(_GLIBCXX_VECTOR) && !defined(_LIBCPP_VECTOR) && \
    !defined(FOLLY_DETAIL_UNINIT_USE_MS_STL_LAYOUT)
FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(char)
FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(unsigned char)
#endif
