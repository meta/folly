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

#include <folly/Portability.h>

#if FOLLY_X64 && FOLLY_SSE_PREREQ(4, 2)
#include <immintrin.h>
#endif

#include <stdint.h>

#include <cstddef>
#include <initializer_list>
#include <type_traits>

namespace folly {
namespace detail {

/**
 * Compute a CRC-32C checksum of a buffer using a hardware-accelerated
 * implementation.
 *
 * @note This function is exposed to support special cases where the
 *       calling code is absolutely certain it ought to invoke a hardware-
 *       accelerated CRC-32C implementation - unit tests, for example.  For
 *       all other scenarios, please call crc32c() and let it pick an
 *       implementation based on the capabilities of the underlying CPU.
 */
uint32_t crc32c_hw(
    const uint8_t* data, size_t nbytes, uint32_t startingChecksum = ~0U);

/**
 * Check whether a SSE4.2 hardware-accelerated CRC-32C implementation is
 * supported on the current CPU.
 */
bool crc32c_hw_supported_sse42();

/**
 * Check whether a hardware-accelerated CRC-32C implementation is
 * supported on the current CPU.
 */
bool crc32c_hw_supported();

/**
 * Check whether an AVX512VL hardware-accelerated CRC-32C implementation is
 * supported on the current CPU.
 */
bool crc32c_hw_supported_avx512();

/**
 * Check whether a NEON hardware-accelerated CRC-32C implementation is
 * supported on the current CPU.
 */
bool crc32c_hw_supported_neon();

/**
 * Check whether a NEON+EOR3+SHA3 hardware-accelerated CRC-32C implementation
 * is supported on the current CPU.
 */
bool crc32c_hw_supported_neon_eor3_sha3();

/**
 * Compute a CRC-32C checksum of a buffer using a portable,
 * software-only implementation.
 *
 * @note This function is exposed to support special cases where the
 *       calling code is absolutely certain it wants to use the software
 *       implementation instead of the hardware-accelerated code - unit
 *       tests, for example.  For all other scenarios, please call crc32c()
 *       and let it pick an implementation based on the capabilities of
 *       the underlying CPU.
 */
uint32_t crc32c_sw(
    const uint8_t* data, size_t nbytes, uint32_t startingChecksum = ~0U);

/**
 * Compute a CRC-32 checksum of a buffer using a hardware-accelerated
 * implementation.
 *
 * @note This function is exposed to support special cases where the
 *       calling code is absolutely certain it ought to invoke a hardware-
 *       accelerated CRC-32 implementation - unit tests, for example.  For
 *       all other scenarios, please call crc32() and let it pick an
 *       implementation based on the capabilities of the underlying CPU.
 */
uint32_t crc32_hw(
    const uint8_t* data, size_t nbytes, uint32_t startingChecksum = ~0U);

enum class CrcCpuProfile {
  kGeneric,
  kSapphireRapids,
  kBergamo,
  kTurin,
  kCooperLake,
  kMilan,
};

inline constexpr CrcCpuProfile kCrcCpuProfiles[] = {
    CrcCpuProfile::kGeneric,
    CrcCpuProfile::kSapphireRapids,
    CrcCpuProfile::kBergamo,
    CrcCpuProfile::kTurin,
    CrcCpuProfile::kCooperLake,
    CrcCpuProfile::kMilan,
};

constexpr CrcCpuProfile crc_cpu_profile_for(
    bool vendorIntel, bool vendorAmd, uint32_t signature) {
  const uint32_t baseFamily = (signature >> 8) & 15;
  const uint32_t family =
      baseFamily == 15 ? baseFamily + ((signature >> 20) & 255) : baseFamily;
  const uint32_t model = ((signature >> 4) & 15) |
      ((baseFamily == 6 || baseFamily == 15) ? ((signature >> 12) & 240) : 0);
  const uint32_t stepping = signature & 15;
  if (vendorIntel && family == 6 && model == 143) {
    return CrcCpuProfile::kSapphireRapids;
  }
  // Skylake-SP and Cascade Lake share this model with lower steppings. Only
  // Cooper Lake was measured.
  if (vendorIntel && family == 6 && model == 85 && stepping >= 10) {
    return CrcCpuProfile::kCooperLake;
  }
  if (vendorAmd && family == 25 && model == 160) {
    return CrcCpuProfile::kBergamo;
  }
  if (vendorAmd && family == 25 && model == 1) {
    return CrcCpuProfile::kMilan;
  }
  if (vendorAmd && family == 26 && model == 17) {
    return CrcCpuProfile::kTurin;
  }
  return CrcCpuProfile::kGeneric;
}

/** CPU-family policy, cached independently of kernel eligibility. */
CrcCpuProfile crc_cpu_profile();

/**
 * Fixed size bands per CPU. Each CPU has one table per polynomial, and every
 * table covers every size: the first band starts at 0 and each band runs up to
 * the next band's start. A band lists its kernels in order of preference, and
 * a call takes the first one this process can run.
 *
 * Unlisted rungs are value 0, which is Crc32cKernel::kHw (crc32c_hw, or
 * crc32c_sw without SSE 4.2) or Crc32Fold::kScalar. Both selectors always
 * resolve, so every size has a kernel on every CPU.
 *
 * Kept free of any CPU query so every table can be tested on any host: every
 * kernel returns the same checksum, so comparing output says nothing about
 * which one ran.
 */
inline constexpr size_t kCrcBandRungs = 5;
inline constexpr size_t kCrcMaxBands = 8;

template <typename Kernel>
struct CrcBand {
  size_t minBytes;
  Kernel ladder[kCrcBandRungs];
};

template <typename Kernel>
struct CrcBandTable {
  const CrcBand<Kernel>* bands;
  size_t count;
};

enum class Crc32cKernel : uint8_t {
  kHw = 0, // crc32c_hw, or crc32c_sw without SSE 4.2. Must stay 0.
  kGeneratedSse,
  kGeneratedAvx512,
  kWide256Avx2,
  kWide256Avx512,
  kWide512,
};

enum class Crc32Fold : uint8_t {
  kScalar = 0, // crc32_hw_aligned. Must stay 0.
  kVpclmul256,
  kVpclmul512,
};

/** Which CRC-32C kernels this process can run; each answer includes BOLT. */
struct Crc32cKernelUsable {
  bool generatedSse = false;
  bool generatedAvx512 = false;
  bool wide256Avx2 = false;
  bool wide256Avx512 = false;
  bool wide512 = false;

  constexpr bool operator()(Crc32cKernel kernel) const {
    switch (kernel) {
      case Crc32cKernel::kHw:
        return true;
      case Crc32cKernel::kGeneratedSse:
        return generatedSse;
      case Crc32cKernel::kGeneratedAvx512:
        return generatedAvx512;
      case Crc32cKernel::kWide256Avx2:
        return wide256Avx2;
      case Crc32cKernel::kWide256Avx512:
        return wide256Avx512;
      case Crc32cKernel::kWide512:
        return wide512;
    }
    return false;
  }
};

/** Which CRC-32 folds this process can run; each answer includes BOLT. */
struct Crc32FoldUsable {
  bool vpclmul256 = false;
  bool vpclmul512 = false;

  constexpr bool operator()(Crc32Fold fold) const {
    switch (fold) {
      case Crc32Fold::kScalar:
        return true;
      case Crc32Fold::kVpclmul256:
        return vpclmul256;
      case Crc32Fold::kVpclmul512:
        return vpclmul512;
    }
    return false;
  }
};

/**
 * Fewest 16-byte vectors any table may offer the 512-bit CRC-32 fold. Its loop
 * needs only eight. 64 is the measured floor: below it, the fold does not win
 * on every CPU measured. crc_bands_valid() checks every table against it.
 */
inline constexpr size_t kCrc32Vpclmul512MinVectors = 64;

namespace crc_bands {
using C = Crc32cKernel;
using F = Crc32Fold;

// CRC-32C, by input bytes. An edge is either where a kernel's own code changes
// loops, or the first measured size from which the next kernel takes at least
// 3% fewer cycles on cold input at every larger measured size on that CPU. An
// edge the generic tables already had stays unless that rule moves it.
// Below 208 bytes sse_crc32c_v8s3x3 runs one 8-byte crc32 chain; from 208
// bytes it starts a three-way loop and loses to crc32c_hw. The generic tables
// keep the choices made before CPU tables existed.
inline constexpr CrcBand<C> kCrc32cGenericIntel[] = {
    {0, {}},
    {4097, {C::kGeneratedAvx512, C::kGeneratedSse}},
    {6144,
     {C::kWide256Avx512,
      C::kWide256Avx2,
      C::kGeneratedAvx512,
      C::kGeneratedSse}},
};
inline constexpr CrcBand<C> kCrc32cGenericOther[] = {
    {0, {}},
    {4096, {C::kWide512, C::kWide256Avx2}},
};
inline constexpr CrcBand<C> kCrc32cCooperLake[] = {
    {0, {}},
    {128, {C::kGeneratedSse}},
    {208, {}},
    {3584, {C::kGeneratedAvx512, C::kGeneratedSse}},
};
inline constexpr CrcBand<C> kCrc32cSapphireRapids[] = {
    {0, {}},
    {128, {C::kGeneratedSse}},
    {208, {}},
    {1536, {C::kGeneratedAvx512, C::kWide256Avx2, C::kGeneratedSse}},
    {6144,
     {C::kWide256Avx512,
      C::kWide256Avx2,
      C::kGeneratedAvx512,
      C::kGeneratedSse}},
};
inline constexpr CrcBand<C> kCrc32cTurin[] = {
    {0, {}},
    {64, {C::kGeneratedSse}},
    {208, {}},
    {1024, {C::kWide512, C::kWide256Avx2}},
};
inline constexpr CrcBand<C> kCrc32cBergamo[] = {
    {0, {}},
    {448, {C::kWide512, C::kWide256Avx2}},
};
inline constexpr CrcBand<C> kCrc32cMilan[] = {
    {0, {}},
    {512, {C::kWide256Avx2}},
};

// CRC-32, by bytes of the 16-byte aligned body. The 256-bit fold handles
// bodies shorter than its loop itself.
inline constexpr CrcBand<F> kCrc32GenericIntel[] = {
    {0, {F::kVpclmul256}},
    {4096, {F::kVpclmul512, F::kVpclmul256}},
};
inline constexpr CrcBand<F> kCrc32GenericOther[] = {
    {0, {F::kVpclmul256}},
    {1024, {F::kVpclmul512, F::kVpclmul256}},
};
// Cooper Lake has no VPCLMULQDQ.
inline constexpr CrcBand<F> kCrc32CooperLake[] = {
    {0, {}},
};
inline constexpr CrcBand<F> kCrc32SapphireRapids[] = {
    {0, {F::kVpclmul256}},
    {1024, {F::kVpclmul512, F::kVpclmul256}},
};
// Milan has no AVX-512.
inline constexpr CrcBand<F> kCrc32Milan[] = {
    {0, {F::kVpclmul256}},
};
} // namespace crc_bands

template <typename Kernel, size_t N>
constexpr CrcBandTable<Kernel> crc_band_table(const CrcBand<Kernel> (&b)[N]) {
  return {b, N};
}

constexpr CrcBandTable<Crc32cKernel> crc32c_bands_for(
    CrcCpuProfile profile, bool vendorIntel) {
  switch (profile) {
    case CrcCpuProfile::kCooperLake:
      return crc_band_table(crc_bands::kCrc32cCooperLake);
    case CrcCpuProfile::kSapphireRapids:
      return crc_band_table(crc_bands::kCrc32cSapphireRapids);
    case CrcCpuProfile::kTurin:
      return crc_band_table(crc_bands::kCrc32cTurin);
    case CrcCpuProfile::kBergamo:
      return crc_band_table(crc_bands::kCrc32cBergamo);
    case CrcCpuProfile::kMilan:
      return crc_band_table(crc_bands::kCrc32cMilan);
    case CrcCpuProfile::kGeneric:
      break;
  }
  return vendorIntel
      ? crc_band_table(crc_bands::kCrc32cGenericIntel)
      : crc_band_table(crc_bands::kCrc32cGenericOther);
}

constexpr CrcBandTable<Crc32Fold> crc32_bands_for(
    CrcCpuProfile profile, bool vendorIntel) {
  switch (profile) {
    case CrcCpuProfile::kCooperLake:
      return crc_band_table(crc_bands::kCrc32CooperLake);
    case CrcCpuProfile::kSapphireRapids:
      return crc_band_table(crc_bands::kCrc32SapphireRapids);
    case CrcCpuProfile::kTurin:
    case CrcCpuProfile::kBergamo:
      return crc_band_table(crc_bands::kCrc32GenericOther);
    case CrcCpuProfile::kMilan:
      return crc_band_table(crc_bands::kCrc32Milan);
    case CrcCpuProfile::kGeneric:
      break;
  }
  return vendorIntel
      ? crc_band_table(crc_bands::kCrc32GenericIntel)
      : crc_band_table(crc_bands::kCrc32GenericOther);
}

/** The band a size falls in. */
template <typename Kernel>
constexpr size_t crc_band_index(CrcBandTable<Kernel> table, size_t nbytes) {
  size_t i = 0;
  while (i + 1 < table.count && table.bands[i + 1].minBytes <= nbytes) {
    ++i;
  }
  return i;
}

/** First kernel of the band's ladder that this process can run. */
template <typename Kernel, typename Usable>
constexpr Kernel crc_ladder_pick(
    const CrcBand<Kernel>& band, const Usable& usable) {
  for (Kernel kernel : band.ladder) {
    if (usable(kernel)) {
      return kernel;
    }
  }
  return Kernel{};
}

/** First kernel of the size's band that this process can run. */
template <typename Kernel, typename Usable>
constexpr Kernel crc_kernel_for(
    CrcBandTable<Kernel> table, size_t nbytes, const Usable& usable) {
  return crc_ladder_pick(table.bands[crc_band_index(table, nbytes)], usable);
}

constexpr Crc32cKernel crc32c_kernel_for(
    CrcCpuProfile profile,
    bool vendorIntel,
    size_t nbytes,
    Crc32cKernelUsable usable) {
  return crc_kernel_for(crc32c_bands_for(profile, vendorIntel), nbytes, usable);
}

constexpr Crc32Fold crc32_fold_for(
    CrcCpuProfile profile,
    bool vendorIntel,
    size_t alignedBytes,
    Crc32FoldUsable usable) {
  return crc_kernel_for(
      crc32_bands_for(profile, vendorIntel), alignedBytes, usable);
}

/**
 * A table covers every size, at most kCrcMaxBands bands, each band ending on
 * the kernel that can always run, and no 512-bit CRC-32 fold below its floor.
 */
template <typename Kernel>
constexpr bool crc_bands_valid(CrcBandTable<Kernel> table) {
  if (table.count == 0 || table.count > kCrcMaxBands ||
      table.bands[0].minBytes != 0) {
    return false;
  }
  for (size_t i = 0; i < table.count; ++i) {
    const auto& band = table.bands[i];
    if (i > 0 && band.minBytes <= table.bands[i - 1].minBytes) {
      return false;
    }
    if (band.ladder[kCrcBandRungs - 1] != Kernel{}) {
      return false;
    }
    if constexpr (std::is_same_v<Kernel, Crc32Fold>) {
      for (Kernel kernel : band.ladder) {
        if (kernel == Crc32Fold::kVpclmul512 &&
            band.minBytes < 16 * kCrc32Vpclmul512MinVectors) {
          return false;
        }
      }
    }
  }
  return true;
}

constexpr bool crc_all_bands_valid() {
  for (auto profile : kCrcCpuProfiles) {
    for (bool intel : {false, true}) {
      if (!crc_bands_valid(crc32c_bands_for(profile, intel)) ||
          !crc_bands_valid(crc32_bands_for(profile, intel))) {
        return false;
      }
    }
  }
  return true;
}
static_assert(
    crc_all_bands_valid(),
    "a CRC band table is invalid (gap, order, fallback or 512-bit floor)");

/** CpuId().vendor_intel(), read once. */
bool vendor_intel();

/**
 * crc32c_kernel_for() and crc32_fold_for() with this process's CPU profile,
 * vendor and kernel eligibility, resolved once per band. crc32c() and
 * crc32_hw() take their answers.
 */
Crc32cKernel crc32c_kernel_cached_for(size_t nbytes);
Crc32Fold crc32_fold_cached_for(size_t alignedBytes);

#if FOLLY_X64 && FOLLY_SSE_PREREQ(4, 2)
uint32_t crc32_hw_aligned(
    uint32_t remainder, const __m128i* p, size_t vec_count);

// MSVC cannot apply a target attribute to a function, so
// FOLLY_TARGET_ATTRIBUTE expands to nothing and the VPCLMULQDQ intrinsics fail
// to compile rather than being gated. Compile the fold out there.
#if defined(_MSC_VER)
#define FOLLY_HAS_CRC32_VPCLMUL 0
#else
#define FOLLY_HAS_CRC32_VPCLMUL 1
#endif

#if FOLLY_HAS_CRC32_VPCLMUL
/**
 * Whether the 256-bit VPCLMULQDQ fold below can be used on this CPU.
 *
 * Deliberately a function rather than a preprocessor test: the kernel carries
 * its own target attribute, so whether it is usable depends on the CPU, never
 * on the ISA flags of whichever translation unit happens to include this.
 */
bool crc32_vpclmul_usable();

/** crc32_hw_aligned, folding 256 bits at a time. Bit-identical output. */
uint32_t crc32_hw_aligned_vpclmul(
    uint32_t remainder, const __m128i* p, size_t vec_count);

/** Whether the 512-bit fold below can be used on this CPU. */
bool crc32_vpclmul512_usable();

/** crc32_hw_aligned, folding 512 bits at a time. Bit-identical output. */
uint32_t crc32_hw_aligned_vpclmul512(
    uint32_t remainder, const __m128i* p, size_t vec_count);

/**
 * Whether the wider CRC-32C folds below can be used on this CPU. The two
 * AVX-512 folds have the same CPU precondition, so one test covers both. The
 * `_avx2` fold is the one a part with VPCLMULQDQ and no AVX-512 can still run.
 */
bool crc32c_wide_avx512_usable();
bool crc32c_wide256_avx2_usable();

/**
 * crc32c_wide_avx512_usable(), and the fold's own entry is not trapped. BOLT
 * can trap one AVX-512 fold and leave the other, so each is checked alone.
 */
bool crc32c_wide512_usable();
bool crc32c_wide256_avx512_usable();

/**
 * avx512_crc32c_v8s3x4, folding 512 or 256 bits at a time. Bit-identical
 * output.
 */
uint32_t crc32c_wide512(const uint8_t* buf, size_t len, uint32_t crc0);
uint32_t crc32c_wide256_avx512(const uint8_t* buf, size_t len, uint32_t crc0);
uint32_t crc32c_wide256_avx2(const uint8_t* buf, size_t len, uint32_t crc0);
#endif
#else
#define FOLLY_HAS_CRC32_VPCLMUL 0
#endif

/**
 * Check whether a hardware-accelerated CRC-32 implementation is
 * supported on the current CPU.
 */
bool crc32_hw_supported();

/**
 * Compute a CRC-32 checksum of a buffer using a portable,
 * software-only implementation.
 *
 * @note This function is exposed to support special cases where the
 *       calling code is absolutely certain it wants to use the software
 *       implementation instead of the hardware-accelerated code - unit
 *       tests, for example.  For all other scenarios, please call crc32()
 *       and let it pick an implementation based on the capabilities of
 *       the underlying CPU.
 */
uint32_t crc32_sw(
    const uint8_t* data, size_t nbytes, uint32_t startingChecksum = ~0U);

/* See Checksum.h for details.
 *
 * crc2len *must* be a power of two >= 4.
 */
uint32_t crc32_combine_sw(uint32_t crc1, uint32_t crc2, size_t crc2len);
uint32_t crc32_combine_hw(uint32_t crc1, uint32_t crc2, size_t crc2len);
uint32_t crc32c_combine_sw(uint32_t crc1, uint32_t crc2, size_t crc2len);
uint32_t crc32c_combine_hw(uint32_t crc1, uint32_t crc2, size_t crc2len);

} // namespace detail
} // namespace folly
