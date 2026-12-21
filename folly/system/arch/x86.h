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

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

#include <folly/Portability.h>

#if FOLLY_X86 || FOLLY_X64
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace folly {

/// x86_cpuid
///
/// Wrapper around x86 instruction cpuid.
/// * Some platforms have intrinsics but not all do.
/// * The instruction is tricky to handle in some cases.
///
/// The instruction takes its arguments in eax, ecx and produces its results in
/// eax, ebx, ecx, edx. So it is rather straightforward to wrap. But, a wrinkle:
/// x86 PIC code uses ebx as the PIC register, so it must be preserved around
/// the cpuid instruction.
///
/// This function might be used in __ifunc__ code, which runs concurrently with
/// relocations. So using symbols with potentially external linkage, such as
/// calling functions that might be relocated, is forbidden. Address this by
/// by marking as [[always_inline]].
///
/// multi-thread-safe
/// async-signal-safe
/// reentrancy-safe
/// ifunc-safe
FOLLY_ALWAYS_INLINE void x86_cpuid(
    unsigned int info[4],
    [[maybe_unused]] unsigned int leaf,
    [[maybe_unused]] unsigned int tag = 0) {
#if FOLLY_X86 || FOLLY_X64
#if defined(_MSC_VER)
  __cpuidex(reinterpret_cast<int*>(info), leaf, tag); // no inline asm
#else
  asm volatile(
#if defined(__pic__) && defined(__i386__)
      // ebx is PIC register - must preserve ebx around cpuid
      R"(
        mov %%ebx, %[tmp]
        cpuid
        xchg %%ebx, %[tmp]
      )"
#else
      // ebx is not special
      R"(
        cpuid
      )"
#endif
      : // outputs
      "=a"(info[0]),
#if defined(__pic__) && defined(__i386__)
      [tmp] "=&r"(info[1]), // ebx out was xchg'd to tmp; early clobber
#else
      "=b"(info[1]), // ebx out is in ebx
#endif
      "=c"(info[2]),
      "=d"(info[3])
      : // inputs
      "a"(leaf),
      "c"(tag)
      : // clobbers
  );
#endif
#else
  info[0] = info[1] = info[2] = info[3] = 0;
#endif
}

FOLLY_ALWAYS_INLINE unsigned int x86_cpuid_max( //
    unsigned int leaf,
    unsigned int* sig) {
  unsigned int info[4];
  x86_cpuid(info, leaf);
  if (sig) {
    *sig = info[1]; // ebx
  }
  return info[0]; // eax
}

enum class x86_cpuid_vendor { unknown, intel, amd };

union x86_cpuid_vendor_name {
  char const str[13];
  unsigned int words[3];
};
inline constexpr x86_cpuid_vendor_name x86_cpuid_vendor_names[3] = {
    {},
    {"GenuineIntel"},
    {"AuthenticAMD"},
};

FOLLY_ALWAYS_INLINE x86_cpuid_vendor x86_cpuid_get_vendor() {
  if constexpr (kIsArchX86 || kIsArchAmd64) {
    unsigned int info[4];
    x86_cpuid(info, 0);
    constexpr auto num_names =
        sizeof(x86_cpuid_vendor_names) / sizeof(x86_cpuid_vendor_name);
    for (unsigned int i = 1; i < num_names; ++i) {
      auto& name = x86_cpuid_vendor_names[i].words;
      if (info[1] == name[0] && info[2] == name[2] && info[3] == name[1]) {
        return static_cast<x86_cpuid_vendor>(i);
      }
    }
  }
  return x86_cpuid_vendor::unknown;
}

/// x86_cpuid_hypervisor_vendor
///
/// Hypervisor vendor id from cpuid leaf 0x40000000 (e.g. "KVMKVMKVM",
/// "Microsoft Hv", "VMwareVMware", "XenVMMXenVMM"). 16 bytes, 8-byte
/// aligned, trivially copyable, never allocates: the 12-byte vendor
/// string plus presence (cpuid leaf 1, ECX bit 31). Converts implicitly
/// to std::string_view; c_str() exposes the id as a NUL-terminated C
/// string. Every byte is
/// normalized (zero-filled past the id), so two ids compare by exact
/// bytes with no libc calls; see x86_hypervisor_tsc_aux_trusted.
struct alignas(8) x86_cpuid_hypervisor_vendor {
  constexpr char const* data() const { return data_; }
  constexpr size_t size() const { return size_; }
  constexpr char const* c_str() const { return data_; }
  constexpr bool present() const { return present_; }
  constexpr operator std::string_view() const { return {data_, size_}; }

  /// Builds a present id from a NUL-terminated string, normalizing bytes
  /// exactly as x86_cpuid_get_hypervisor_vendor does for live cpuid
  /// output, for golden whitelist entries.
  constexpr x86_cpuid_hypervisor_vendor() = default;
  constexpr explicit x86_cpuid_hypervisor_vendor(char const* id) {
    size_t len = 0;
    while (len < 12 && id[len] != '\0') {
      data_[len] = id[len];
      ++len;
    }
    data_[len] = '\0';
    size_ = static_cast<uint8_t>(len);
    present_ = true;
  }

  // Member-wise exact compare: every byte is normalized (zero-filled past
  // the id), so this compares all 16 bytes with no libc calls.
  friend bool operator==(
      x86_cpuid_hypervisor_vendor const&,
      x86_cpuid_hypervisor_vendor const&) = default;

 private:
  friend x86_cpuid_hypervisor_vendor x86_cpuid_get_hypervisor_vendor();
  char data_[14]{}; // 12-byte vendor id + NUL + spare
  uint8_t size_ = 0;
  bool present_ = false;
};
static_assert(
    sizeof(x86_cpuid_hypervisor_vendor) == 16, "vendor id must stay tiny");
static_assert(
    std::has_unique_object_representations_v<x86_cpuid_hypervisor_vendor>,
    "vendor id must have no padding, so defaulted == compares all bytes");

/// x86_cpuid_get_hypervisor_vendor
///
/// Reads the hypervisor vendor id. Absent (present() == false) when running
/// on bare metal. A present but empty id means a hypervisor was detected
/// but its vendor string was unreadable: either leaf 0x40000000 is
/// unsupported or its first byte is NUL.
FOLLY_ALWAYS_INLINE x86_cpuid_hypervisor_vendor
x86_cpuid_get_hypervisor_vendor() {
#if FOLLY_X86 || FOLLY_X64
  x86_cpuid_hypervisor_vendor out;
  unsigned reg[4];
  x86_cpuid(reg, /* leaf = */ 1);
  if (!(reg[2] & (1u << 31))) {
    return out; // bare metal
  }
  x86_cpuid(reg, /* leaf = */ 0x40000000);
  // The hypervisor bit without the vendor leaf leaves stale basic-leaf
  // data in EBX..EDX: report present but empty rather than garbage.
  out.present_ = true;
  if (reg[0] < 0x40000000) {
    return out;
  }
  // Byte copies, no libc calls: like x86_cpuid, this must stay
  // ifunc-safe for use in load-time probes. reg[1..3] (EBX, ECX, EDX)
  // are contiguous, and char pointers may alias anything.
  auto const* src = reinterpret_cast<char const*>(&reg[1]);
  auto* dst = out.data_;
  for (size_t i = 0; i < 12; ++i) {
    dst[i] = src[i];
  }
  size_t len = 0;
  while (len < 12 && dst[len] != '\0') {
    ++len;
  }
  // Zero past the id so live ids normalize exactly like golden literals:
  // defaulted == compares every byte, and a NUL followed by nonzero
  // bytes must not survive.
  for (size_t i = len; i < sizeof(out.data_); ++i) {
    dst[i] = '\0';
  }
  out.size_ = static_cast<uint8_t>(len);
  return out;
#else
  // No cpuid here; reports absent.
  return x86_cpuid_hypervisor_vendor{};
#endif
}

struct x86_cpuid_cache_info {
  static inline constexpr unsigned int id_count_max = 32;

  unsigned int eax = 0;
  unsigned int ebx = 0;
  unsigned int ecx = 0;

  size_t cache_type() const noexcept { return eax & 0x1F; }
  bool cache_type_data() const noexcept { return cache_type() & 1; }
  bool cache_type_inst() const noexcept { return cache_type() & 2; }
  bool cache_type_null() const noexcept { return !cache_type(); }

  size_t level() const noexcept { return (eax >> 5) & 0x7; }
  size_t line_size() const noexcept { return (ebx & 0xFFF) + 1; }
  size_t partitions() const noexcept { return ((ebx >> 12) & 0x3FF) + 1; }
  size_t ways() const noexcept { return ((ebx >> 22) & 0x3FF) + 1; }
  size_t sets() const noexcept { return ecx + 1; }
  size_t cache_size() const noexcept {
    return !cache_type_null() * ways() * partitions() * line_size() * sets();
  }
};

FOLLY_ALWAYS_INLINE x86_cpuid_cache_info
x86_cpuid_get_cache_info(x86_cpuid_vendor vend, unsigned int id) {
  unsigned int info[4];
  switch (vend) {
    case x86_cpuid_vendor::unknown:
      return x86_cpuid_cache_info{};
    case x86_cpuid_vendor::intel:
      x86_cpuid(info, /* leaf = */ 4, /* tag = */ id + 1);
      return x86_cpuid_cache_info{info[0], info[1], info[2]};
    case x86_cpuid_vendor::amd:
      x86_cpuid(info, /* leaf = */ 0x8000001D, /* tag = */ id + 1);
      return x86_cpuid_cache_info{info[0], info[1], info[2]};
    default:
      assert(0 && "unsupported x86 vendor");
      return x86_cpuid_cache_info{};
  }
}

FOLLY_ALWAYS_INLINE x86_cpuid_cache_info
x86_cpuid_get_llc_cache_info(x86_cpuid_vendor vend) {
  x86_cpuid_cache_info cache_info{};
  for (unsigned int i = 0; i < x86_cpuid_cache_info::id_count_max; ++i) {
    auto const info = x86_cpuid_get_cache_info(vend, i);
    if (info.cache_type_null()) {
      break;
    }
    if (info.cache_type_data()) {
      cache_info = info;
    }
  }
  return cache_info;
}

FOLLY_ALWAYS_INLINE x86_cpuid_cache_info x86_cpuid_get_llc_cache_info() {
  auto const vend = x86_cpuid_get_vendor();
  return x86_cpuid_get_llc_cache_info(vend);
}

/// x86_cpuid_get_have_rdpid
///
/// Queries cpuid to determine whether the rdpid instruction is available.
///
/// Caution: If the rdpid instruction is not available, then calling
/// x86_rdpid_volatile will terminate the process with SIGILL.
FOLLY_ALWAYS_INLINE bool x86_cpuid_get_have_rdpid() {
  if (x86_cpuid_max(0, nullptr) < 7) {
    return false;
  }
  unsigned reg[4];
  x86_cpuid(reg, /* leaf = */ 7);
  return reg[2] & (1u << 22);
}

namespace detail {
/// x86_rdpid_compiler_available
///
/// Arch/compiler part of rdpid support, without any OS component. Needed for
/// static_asserts on code paths which must compile on every kernel.
inline constexpr bool x86_rdpid_compiler_available =
    (kIsArchX86 || kIsArchAmd64) && !(kMscVer && !kIsClang);
} // namespace detail

/// x86_rdpid_maybe_available
///
/// False if this build cannot use the rdpid instruction: Linux is the only
/// kernel which maintains IA32_TSC_AUX, so all other kernels are known
/// statically not to support it; rdpid is only available on x86 and x86-64,
/// and must be invoked via inline assembly which is unavailable on msvc
/// without clang. If true, check x86_rdpid_available() at runtime.
inline constexpr bool x86_rdpid_maybe_available =
    kIsLinux && detail::x86_rdpid_compiler_available;

/// x86_rdpid_linux_mask_pid
///
/// Linux packs both processor-id and node-id into the MSR. Reading just the
/// processor-id element can be done with this mask. The mask doubles as
/// the max value: callers using rdpid for identification must check that
/// their machine fits it (every cpu id <= the mask) rather than relying
/// on x86_rdpid_available, which does not check machine size.
///
/// https://github.com/torvalds/linux/blob/v6.18/arch/x86/include/asm/segment.h#L263
inline constexpr auto x86_rdpid_linux_mask_pid = uintptr_t(0xfff);

namespace detail {
// Cache for x86_rdpid_available(): 0 = unprobed, -1 = unavailable,
// +1 = available. Updated only by x86_rdpid_available_slow().
extern std::atomic<int> x86_rdpid_available_cache;

/// x86_rdpid_available_slow
///
/// Out-of-line probe behind x86_rdpid_available(). Runs the probe and stores
/// the result with optimistic concurrency (first writer wins).
FOLLY_NOINLINE bool x86_rdpid_available_slow() noexcept;
} // namespace detail

/// x86_rdpid_available
///
/// Whether the rdpid instruction can be used here: it executes, and the
/// MSR is maintained by a trusted kernel/hypervisor. Only Linux is
/// currently verified to maintain IA32_TSC_AUX for identification, so
/// this is false on all other kernels, and hypervisor guests are trusted
/// only when whitelisted (currently bare metal and KVM); see
/// x86_cpuid_get_hypervisor_vendor. Mobile builds always report false:
/// phone emulators and hypervisors may advertise without enabling.
/// Machine size is not checked: callers
/// using rdpid for identification must check their bounds against
/// x86_rdpid_linux_mask_pid. Concurrent
/// first calls may each run the probe, of which the first published result
/// wins; later calls are a single relaxed load.
inline bool x86_rdpid_available() noexcept {
  auto& cache = detail::x86_rdpid_available_cache;
  int const cached = cache.load(std::memory_order_relaxed);
  if (cached != 0) [[likely]] {
    return cached > 0;
  }
  return detail::x86_rdpid_available_slow();
}

/// x86_rdpid_volatile
///
/// Reads x86 MSR IA32_TSC_AUX using instruction rdpid.
///
/// The result is whatever the kernel previously deposited into the MSR. It may
/// or may not have meaning, and that would vary by kernel.
///
/// The Linux kernel deposits an encoding of logical processor id and numa-node
/// id into the MSR. This function can retrieve it.
///
/// Returns uintptr_t since the instruction requires a natively-sized register.
/// The caller is expected to cast as desired.
///
/// Caution: If the rdpid instruction is not available, then calling
/// x86_rdpid_volatile will terminate the process with SIGILL. Use
/// x86_rdpid_available() to determine whether the rdpid instruction is
/// available here.
FOLLY_ALWAYS_INLINE uintptr_t x86_rdpid_volatile() {
#if FOLLY_X86 || FOLLY_X64
#if defined(_MSC_VER) && !defined(__clang__)
  static_assert(!detail::x86_rdpid_compiler_available);
  return 0;
#else
  static_assert(detail::x86_rdpid_compiler_available);
  uintptr_t reg;
  asm volatile("rdpid %[reg]" : [reg] "=r"(reg));
  return reg;
#endif
#else
  static_assert(!detail::x86_rdpid_compiler_available);
  return 0;
#endif
}

/// x86_cpuid_get_have_rdtscp
///
/// Queries cpuid to determine whether the rdtscp instruction is available.
///
/// Caution: If the rdtscp instruction is not available, then calling
/// x86_rdtscp_volatile will terminate the process with SIGILL.
///
/// Note that while rdtscp may be assumed present on all x86 hardware, it may
/// not be supported by all hypervisors or in all VMs, which can hide the
/// cpuid bit or leave the instruction disabled.
FOLLY_ALWAYS_INLINE bool x86_cpuid_get_have_rdtscp() {
  if (x86_cpuid_max(0x80000000, nullptr) < 0x80000001) {
    return false;
  }
  unsigned reg[4];
  x86_cpuid(reg, /* leaf = */ 0x80000001);
  return reg[3] & (1u << 27);
}

/// x86_rdtscp_maybe_available
///
/// False if this build cannot use the rdtscp instruction: rdtscp is only
/// available on x86 and x86-64, via inline assembly or compiler intrinsics.
/// If true, check x86_rdtscp_available() at runtime, since hypervisors
/// and VMs may hide it even where the hardware has it.
inline constexpr bool x86_rdtscp_maybe_available = (kIsArchX86 || kIsArchAmd64);

namespace detail {
// Cache for x86_rdtscp_available(): 0 = unprobed, -1 = unavailable,
// +1 = available. Updated only by x86_rdtscp_available_slow().
extern std::atomic<int> x86_rdtscp_available_cache;

/// x86_rdtscp_available_slow
///
/// Out-of-line probe behind x86_rdtscp_available(). Runs the probe and stores
/// the result with optimistic concurrency (first writer wins).
FOLLY_NOINLINE bool x86_rdtscp_available_slow() noexcept;
} // namespace detail

/// x86_rdtscp_available
///
/// Whether the rdtscp instruction executes here. Hypervisor guests
/// are trusted only when whitelisted (currently bare metal and KVM); see
/// x86_cpuid_get_hypervisor_vendor. Mobile builds always report false:
/// phone emulators and hypervisors may advertise without enabling.
/// This promises safe execution only: unlike x86_rdpid_available, it does
/// not promise a maintained TSC_AUX, so identification callers must not
/// trust the cpuid field without the Linux plus whitelist trust that
/// x86_rdpid_available requires. Concurrent first calls
/// may each run the probe, of which the first published result wins; later
/// calls are a single relaxed load.
inline bool x86_rdtscp_available() noexcept {
  auto& cache = detail::x86_rdtscp_available_cache;
  int const cached = cache.load(std::memory_order_relaxed);
  if (cached != 0) [[likely]] {
    return cached > 0;
  }
  return detail::x86_rdtscp_available_slow();
}

/// x86_rdtscp_result
///
/// Execution of instruction rdtscp places the value of the tsc in edx:eax
/// and reads x86 MSR IA32_TSC_AUX into ecx. The cpuid member holds the raw
/// register contents, including any node bits Linux packs above the
/// processor id: mask it with x86_rdpid_linux_mask_pid for identification.
struct x86_rdtscp_result {
  uint64_t ts = 0;
  uint32_t cpuid = 0;
};

/// x86_rdtscp_volatile
///
/// Returns the tsc (timestamp counter) combined into a single u64, and
/// x86 MSR IA32_TSC_AUX as the cpuid value.
///
/// Caution: If the rdtscp instruction is not available, then calling
/// x86_rdtscp_volatile will terminate the process with SIGILL. Use
/// x86_rdtscp_available() to determine whether the rdtscp instruction is
/// available here.
FOLLY_ALWAYS_INLINE x86_rdtscp_result x86_rdtscp_volatile() {
#if FOLLY_X86 || FOLLY_X64
#if defined(_MSC_VER) && !defined(__clang__)
  uint32_t ecx;
  auto const res = __rdtscp(&ecx);
  return {res, ecx};
#else
  uint32_t eax;
  uint32_t edx;
  uint32_t ecx;
  asm volatile("rdtscp" : "=a"(eax), "=d"(edx), "=c"(ecx));
  return {(static_cast<uint64_t>(edx) << 32) | eax, ecx};
#endif
#else
  return {};
#endif
}

} // namespace folly
