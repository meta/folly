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

#include <folly/CPortability.h>
#include <folly/CppAttributes.h>
#include <folly/synchronization/RelaxedAtomic.h>

#if defined(__linux__) && defined(__GLIBC__) &&      \
    (defined(__x86_64__) || defined(__aarch64__)) && \
    FOLLY_HAS_BUILTIN(__builtin_thread_pointer)
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ 1
#else
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ 0
#endif

#if defined(__linux__) && defined(__GLIBC__) && __has_include(<sys/rseq.h>)
#include <sys/rseq.h>
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_HAS_HEADER 1
#else
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_HAS_HEADER 0
#endif

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ && FOLLY_DETAIL_LINUX_GLIBC_RSEQ_HAS_HEADER
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT 1
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_QUERY_ATTR FOLLY_ATTR_GNU_CONST
#else
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT 0
#define FOLLY_DETAIL_LINUX_GLIBC_RSEQ_QUERY_ATTR
#endif

namespace folly {

/// linux_glibc_rseq_maybe_available
///
/// False if this build cannot use glibc rseq. If true, check
/// linux_glibc_rseq_available() at runtime.
inline constexpr bool linux_glibc_rseq_maybe_available =
    FOLLY_DETAIL_LINUX_GLIBC_RSEQ != 0;

namespace detail {

// The ABI area is aligned; odd offsets are reserved for cache state.
inline constexpr std::ptrdiff_t linux_glibc_rseq_unprobed = 1;
inline constexpr std::ptrdiff_t linux_glibc_rseq_unavailable = -1;
extern relaxed_atomic<std::ptrdiff_t> linux_glibc_rseq_abi_offset;

FOLLY_NOINLINE std::ptrdiff_t linux_glibc_rseq_find_abi_offset_slow() noexcept;

} // namespace detail

/// linux_glibc_rseq_offset
///
/// The signed byte offset of glibc's rseq ABI area from the thread pointer.
/// Returns -1 if unavailable. A valid offset can be negative.
///
/// If <sys/rseq.h> is present at build time, the runtime glibc must export the
/// rseq ABI declared by that header, including any backports.
[[FOLLY_DETAIL_LINUX_GLIBC_RSEQ_QUERY_ATTR]] FOLLY_ALWAYS_INLINE std::ptrdiff_t
linux_glibc_rseq_offset() noexcept {
#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT
  return __rseq_size != 0
      ? __rseq_offset
      : detail::linux_glibc_rseq_unavailable;
#else
  if constexpr (linux_glibc_rseq_maybe_available) {
    const auto offset = detail::linux_glibc_rseq_abi_offset.load();
    if (offset == detail::linux_glibc_rseq_unprobed) [[unlikely]] {
      return detail::linux_glibc_rseq_find_abi_offset_slow();
    }
    return offset;
  } else {
    return detail::linux_glibc_rseq_unavailable;
  }
#endif
}

/// linux_glibc_rseq_available
///
/// Whether this process exposes a usable glibc rseq area. Does not check the
/// calling thread's registration.
[[FOLLY_DETAIL_LINUX_GLIBC_RSEQ_QUERY_ATTR]] FOLLY_ALWAYS_INLINE bool
linux_glibc_rseq_available() noexcept {
#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT
  return __rseq_size != 0;
#else
  return linux_glibc_rseq_offset() != detail::linux_glibc_rseq_unavailable;
#endif
}

#undef FOLLY_DETAIL_LINUX_GLIBC_RSEQ_QUERY_ATTR

/// linux_glibc_rseq
///
/// The system rseq type when available, otherwise the original kernel ABI
/// prefix. Fields beyond the prefix require runtime support.
#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ_HAS_HEADER
using linux_glibc_rseq = ::rseq;
#else
struct [[FOLLY_ATTR_GNU_MAY_ALIAS]] linux_glibc_rseq {
  std::uint32_t cpu_id_start;
  std::uint32_t cpu_id;
  std::uint64_t rseq_cs;
  std::uint32_t flags;
};
#endif

static_assert(offsetof(linux_glibc_rseq, cpu_id) == 4);
static_assert(offsetof(linux_glibc_rseq, flags) == 16);

namespace detail {

FOLLY_NOINLINE int linux_glibc_rseq_getcpu_slow() noexcept;

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ
FOLLY_ALWAYS_INLINE std::uintptr_t linux_glibc_rseq_thread_pointer() noexcept {
  return reinterpret_cast<std::uintptr_t>(__builtin_thread_pointer());
}

FOLLY_ALWAYS_INLINE std::uint32_t linux_glibc_rseq_load_relaxed(
    const std::uint32_t* word) noexcept {
  return __atomic_load_n(word, __ATOMIC_RELAXED);
}
#else
std::uintptr_t linux_glibc_rseq_thread_pointer() noexcept;
std::uint32_t linux_glibc_rseq_load_relaxed(const std::uint32_t*) noexcept;
#endif

FOLLY_ALWAYS_INLINE int linux_glibc_rseq_read_cpu_id(
    std::ptrdiff_t abi_offset) noexcept {
  if constexpr (linux_glibc_rseq_maybe_available) {
    const auto address = linux_glibc_rseq_thread_pointer() +
        static_cast<std::uintptr_t>(abi_offset);
    // glibc gives a byte offset from the thread pointer, not an offset
    // within a C++ object.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const auto* const abi = reinterpret_cast<const linux_glibc_rseq*>(address);
    return static_cast<std::int32_t>(
        linux_glibc_rseq_load_relaxed(&abi->cpu_id));
  } else {
    return -1;
  }
}

} // namespace detail

/// linux_glibc_rseq_getcpu
///
/// Returns -1 if linux_glibc_rseq_available() is false. Otherwise returns a
/// nonnegative snapshot of the calling thread's CPU. In that case, behavior is
/// undefined if the calling thread lacks a valid glibc rseq registration or
/// its cpu_id is negative.
///
/// Does not fall back to sched_getcpu or pin the thread to the returned CPU.
FOLLY_ALWAYS_INLINE int linux_glibc_rseq_getcpu() noexcept {
#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT
  return linux_glibc_rseq_available()
      ? detail::linux_glibc_rseq_read_cpu_id(__rseq_offset)
      : -1;
#else
  if constexpr (linux_glibc_rseq_maybe_available) {
    const auto offset = detail::linux_glibc_rseq_abi_offset.load();
    if ((offset & 1) != 0) [[unlikely]] {
      return detail::linux_glibc_rseq_getcpu_slow();
    }
    return detail::linux_glibc_rseq_read_cpu_id(offset);
  } else {
    return -1;
  }
#endif
}

} // namespace folly
