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

#include <cstdint>
#include <cstring>

#include <folly/Portability.h>
#include <folly/system/arch/x86.h>

namespace folly {

/**
 * Identification of an x86 CPU (Intel and AMD): CPUID feature flags (leaf 1,
 * leaf 7 subleaf 0), the processor signature (leaf 1 EAX), per-level data
 * cache sizes (leaf 4 on Intel, 0x8000001D on AMD) and whether the OS enables
 * the AVX-512 state (XCR0).
 * Values from
 * http://www.intel.com/content/www/us/en/processors/processor-identification-cpuid-instruction-note.html
 */
class CpuId {
 public:
  // Display family, model and stepping from CPUID leaf 1 EAX, as the Intel SDM
  // (CPUID, "Processor Version Information") and the AMD APM (CPUID
  // Fn0000_0001_EAX) define them. The extended family counts only when the
  // base family is 0xF. The extended model counts when the base family is 6
  // or 0xF; AMD defines it only for base family 0xF and reports 0 below.
  static constexpr uint32_t decode_family(uint32_t eax) noexcept {
    const uint32_t baseFamily = (eax >> 8) & 0xf;
    return baseFamily == 0xf ? baseFamily + ((eax >> 20) & 0xff) : baseFamily;
  }
  static constexpr uint32_t decode_model(uint32_t eax) noexcept {
    const uint32_t baseFamily = (eax >> 8) & 0xf;
    const uint32_t extendedModel =
        (baseFamily == 6 || baseFamily == 0xf) ? (eax >> 12) & 0xf0 : 0;
    return ((eax >> 4) & 0xf) | extendedModel;
  }
  static constexpr uint32_t decode_stepping(uint32_t eax) noexcept {
    return eax & 0xf;
  }

  // Always inline in order for this to be usable from a __ifunc__.
  // In shared library mode, a __ifunc__ runs at relocation time, while the
  // PLT hasn't been fully populated yet; thus, ifuncs cannot use symbols
  // with potentially external linkage. (This issue is less likely in opt
  // mode since inlining happens more likely, and it doesn't happen for
  // statically linked binaries which don't depend on the PLT)
  FOLLY_ALWAYS_INLINE CpuId() {
    unsigned int reg[4];
    x86_cpuid(reg, 0);
    vendor_[0] = reg[1];
    vendor_[1] = reg[3];
    vendor_[2] = reg[2];
    const int n = reg[0];
    if (n >= 1) {
      x86_cpuid(reg, 1);
      f1a_ = reg[0];
      f1c_ = reg[2];
      f1d_ = reg[3];
    }
    if (n >= 7) {
      x86_cpuid(reg, 7);
      f7b_ = reg[1];
      f7c_ = reg[2];
      f7d_ = reg[3];
    }
  }

#define FOLLY_DETAIL_CPUID_X(name, r, bit) \
  FOLLY_ALWAYS_INLINE bool name() const { return ((r) & (1U << bit)) != 0; }

// cpuid(1): Processor Info and Feature Bits.
#define FOLLY_DETAIL_CPUID_C(name, bit) FOLLY_DETAIL_CPUID_X(name, f1c_, bit)
  FOLLY_DETAIL_CPUID_C(sse3, 0)
  FOLLY_DETAIL_CPUID_C(pclmuldq, 1)
  FOLLY_DETAIL_CPUID_C(dtes64, 2)
  FOLLY_DETAIL_CPUID_C(monitor, 3)
  FOLLY_DETAIL_CPUID_C(dscpl, 4)
  FOLLY_DETAIL_CPUID_C(vmx, 5)
  FOLLY_DETAIL_CPUID_C(smx, 6)
  FOLLY_DETAIL_CPUID_C(eist, 7)
  FOLLY_DETAIL_CPUID_C(tm2, 8)
  FOLLY_DETAIL_CPUID_C(ssse3, 9)
  FOLLY_DETAIL_CPUID_C(cnxtid, 10)
  FOLLY_DETAIL_CPUID_C(fma, 12)
  FOLLY_DETAIL_CPUID_C(cx16, 13)
  FOLLY_DETAIL_CPUID_C(xtpr, 14)
  FOLLY_DETAIL_CPUID_C(pdcm, 15)
  FOLLY_DETAIL_CPUID_C(pcid, 17)
  FOLLY_DETAIL_CPUID_C(dca, 18)
  FOLLY_DETAIL_CPUID_C(sse41, 19)
  FOLLY_DETAIL_CPUID_C(sse42, 20)
  FOLLY_DETAIL_CPUID_C(x2apic, 21)
  FOLLY_DETAIL_CPUID_C(movbe, 22)
  FOLLY_DETAIL_CPUID_C(popcnt, 23)
  FOLLY_DETAIL_CPUID_C(tscdeadline, 24)
  FOLLY_DETAIL_CPUID_C(aes, 25)
  FOLLY_DETAIL_CPUID_C(xsave, 26)
  FOLLY_DETAIL_CPUID_C(osxsave, 27)
  FOLLY_DETAIL_CPUID_C(avx, 28)
  FOLLY_DETAIL_CPUID_C(f16c, 29)
  FOLLY_DETAIL_CPUID_C(rdrand, 30)
#undef FOLLY_DETAIL_CPUID_C
#define FOLLY_DETAIL_CPUID_D(name, bit) FOLLY_DETAIL_CPUID_X(name, f1d_, bit)
  FOLLY_DETAIL_CPUID_D(fpu, 0)
  FOLLY_DETAIL_CPUID_D(vme, 1)
  FOLLY_DETAIL_CPUID_D(de, 2)
  FOLLY_DETAIL_CPUID_D(pse, 3)
  FOLLY_DETAIL_CPUID_D(tsc, 4)
  FOLLY_DETAIL_CPUID_D(msr, 5)
  FOLLY_DETAIL_CPUID_D(pae, 6)
  FOLLY_DETAIL_CPUID_D(mce, 7)
  FOLLY_DETAIL_CPUID_D(cx8, 8)
  FOLLY_DETAIL_CPUID_D(apic, 9)
  FOLLY_DETAIL_CPUID_D(sep, 11)
  FOLLY_DETAIL_CPUID_D(mtrr, 12)
  FOLLY_DETAIL_CPUID_D(pge, 13)
  FOLLY_DETAIL_CPUID_D(mca, 14)
  FOLLY_DETAIL_CPUID_D(cmov, 15)
  FOLLY_DETAIL_CPUID_D(pat, 16)
  FOLLY_DETAIL_CPUID_D(pse36, 17)
  FOLLY_DETAIL_CPUID_D(psn, 18)
  FOLLY_DETAIL_CPUID_D(clfsh, 19)
  FOLLY_DETAIL_CPUID_D(ds, 21)
  FOLLY_DETAIL_CPUID_D(acpi, 22)
  FOLLY_DETAIL_CPUID_D(mmx, 23)
  FOLLY_DETAIL_CPUID_D(fxsr, 24)
  FOLLY_DETAIL_CPUID_D(sse, 25)
  FOLLY_DETAIL_CPUID_D(sse2, 26)
  FOLLY_DETAIL_CPUID_D(ss, 27)
  FOLLY_DETAIL_CPUID_D(htt, 28)
  FOLLY_DETAIL_CPUID_D(tm, 29)
  FOLLY_DETAIL_CPUID_D(pbe, 31)
#undef FOLLY_DETAIL_CPUID_D

  // cpuid(7): Extended Features.
#define FOLLY_DETAIL_CPUID_B(name, bit) FOLLY_DETAIL_CPUID_X(name, f7b_, bit)
  FOLLY_DETAIL_CPUID_B(bmi1, 3)
  FOLLY_DETAIL_CPUID_B(hle, 4)
  FOLLY_DETAIL_CPUID_B(avx2, 5)
  FOLLY_DETAIL_CPUID_B(smep, 7)
  FOLLY_DETAIL_CPUID_B(bmi2, 8)
  FOLLY_DETAIL_CPUID_B(erms, 9)
  FOLLY_DETAIL_CPUID_B(invpcid, 10)
  FOLLY_DETAIL_CPUID_B(rtm, 11)
  FOLLY_DETAIL_CPUID_B(mpx, 14)
  FOLLY_DETAIL_CPUID_B(avx512f, 16)
  FOLLY_DETAIL_CPUID_B(avx512dq, 17)
  FOLLY_DETAIL_CPUID_B(rdseed, 18)
  FOLLY_DETAIL_CPUID_B(adx, 19)
  FOLLY_DETAIL_CPUID_B(smap, 20)
  FOLLY_DETAIL_CPUID_B(avx512ifma, 21)
  FOLLY_DETAIL_CPUID_B(pcommit, 22)
  FOLLY_DETAIL_CPUID_B(clflushopt, 23)
  FOLLY_DETAIL_CPUID_B(clwb, 24)
  FOLLY_DETAIL_CPUID_B(avx512pf, 26)
  FOLLY_DETAIL_CPUID_B(avx512er, 27)
  FOLLY_DETAIL_CPUID_B(avx512cd, 28)
  FOLLY_DETAIL_CPUID_B(sha, 29)
  FOLLY_DETAIL_CPUID_B(avx512bw, 30)
  FOLLY_DETAIL_CPUID_B(avx512vl, 31)
#undef FOLLY_DETAIL_CPUID_B
#define FOLLY_DETAIL_CPUID_C(name, bit) FOLLY_DETAIL_CPUID_X(name, f7c_, bit)
  FOLLY_DETAIL_CPUID_C(prefetchwt1, 0)
  FOLLY_DETAIL_CPUID_C(avx512vbmi, 1)
  FOLLY_DETAIL_CPUID_C(avx512vbmi2, 6)
  FOLLY_DETAIL_CPUID_C(vaes, 9)
  FOLLY_DETAIL_CPUID_C(vpclmulqdq, 10)
  FOLLY_DETAIL_CPUID_C(avx512vnni, 11)
  FOLLY_DETAIL_CPUID_C(avx512bitalg, 12)
  FOLLY_DETAIL_CPUID_C(avx512vpopcntdq, 14)
  FOLLY_DETAIL_CPUID_C(rdpid, 22)
#undef FOLLY_DETAIL_CPUID_C
#define FOLLY_DETAIL_CPUID_D(name, bit) FOLLY_DETAIL_CPUID_X(name, f7d_, bit)
  FOLLY_DETAIL_CPUID_D(avx5124vnniw, 2)
  FOLLY_DETAIL_CPUID_D(avx5124fmaps, 3)
  FOLLY_DETAIL_CPUID_D(avx512vp2intersect, 8)
  FOLLY_DETAIL_CPUID_D(amxbf16, 22)
  FOLLY_DETAIL_CPUID_D(avx512fp16, 23)
  FOLLY_DETAIL_CPUID_D(amxtile, 24)
  FOLLY_DETAIL_CPUID_D(amxint8, 25)
#undef FOLLY_DETAIL_CPUID_D

#undef FOLLY_DETAIL_CPUID_X

#define FOLLY_DETAIL_VENDOR(name, str)                         \
  FOLLY_ALWAYS_INLINE bool vendor_##name() const {             \
    /* Size of str should be 12 + NUL terminator. */           \
    static_assert(sizeof(str) == 13, "Bad CPU Vendor string"); \
    /* Just as with the main CpuId call above, this can also   \
    still be in an __ifunc__, so no function calls :( */       \
    return memcmp(&vendor_[0], &str[0], 12) == 0;              \
  }

  FOLLY_DETAIL_VENDOR(intel, "GenuineIntel")
  FOLLY_DETAIL_VENDOR(amd, "AuthenticAMD")

#undef FOLLY_DETAIL_VENDOR

  FOLLY_ALWAYS_INLINE uint32_t family() const { return decode_family(f1a_); }
  FOLLY_ALWAYS_INLINE uint32_t model() const { return decode_model(f1a_); }
  FOLLY_ALWAYS_INLINE uint32_t stepping() const {
    return decode_stepping(f1a_);
  }

  // Whether the OS saves and restores the AVX-512 state: OSXSAVE, and XCR0
  // enables the SSE, AVX, opmask, ZMM_Hi256 and Hi16_ZMM state. avx512f() and
  // the other feature bits report the CPU only; using AVX-512 needs both.
  FOLLY_ALWAYS_INLINE bool avx512_os_enabled() const {
    constexpr uint64_t kAvx512State = 0xe6;
    return osxsave() && (xcr0() & kAvx512State) == kAvx512State;
  }

  // Size in bytes of one data or unified cache at `level` (1 for L1d, 2, 3),
  // from CPUID leaf 4 on Intel and leaf 0x8000001D on AMD; 0 when unknown.
  // On AMD the leaf is defined only with TopologyExtensions (CPUID
  // 0x80000001 ECX bit 22). Runs CPUID on every call.
  FOLLY_ALWAYS_INLINE size_t data_cache_size(unsigned int level) const {
    unsigned int reg[4];
    unsigned int leaf = 0;
    if (vendor_intel()) {
      leaf = 4;
      x86_cpuid(reg, 0);
    } else if (vendor_amd()) {
      x86_cpuid(reg, 0x80000001);
      if (((reg[2] >> 22) & 1) == 0) {
        return 0;
      }
      leaf = 0x8000001d;
      x86_cpuid(reg, 0x80000000);
    }
    if (leaf == 0 || reg[0] < leaf) {
      return 0;
    }
    for (unsigned int i = 0; i < 32; ++i) {
      x86_cpuid(reg, leaf, i);
      const unsigned int type = reg[0] & 0x1f; // 1 data, 2 instruction, 3 both
      if (type == 0) {
        break;
      }
      if (((reg[0] >> 5) & 7) == level && (type & 1) != 0) {
        const size_t ways = (reg[1] >> 22) + 1;
        const size_t partitions = ((reg[1] >> 12) & 0x3ff) + 1;
        const size_t lineSize = (reg[1] & 0xfff) + 1;
        const size_t sets = size_t(reg[2]) + 1;
        return ways * partitions * lineSize * sets;
      }
    }
    return 0;
  }

 private:
  FOLLY_ALWAYS_INLINE uint64_t xcr0() const {
#if FOLLY_X64 || FOLLY_X86
#if defined(_MSC_VER)
    return _xgetbv(0);
#else
    uint32_t eax;
    uint32_t edx;
    asm volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    return (uint64_t(edx) << 32) | eax;
#endif
#else
    return 0;
#endif
  }

  uint32_t vendor_[3] = {0};
  uint32_t f1a_ = 0;
  uint32_t f1c_ = 0;
  uint32_t f1d_ = 0;
  uint32_t f7b_ = 0;
  uint32_t f7c_ = 0;
  uint32_t f7d_ = 0;
};

} // namespace folly
