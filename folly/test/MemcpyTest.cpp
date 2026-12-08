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

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include <folly/FollyMemcpy.h>
#include <folly/Portability.h>
#include <folly/ScopeGuard.h>
#include <folly/detail/TrapOnAvx512.h>
#include <folly/portability/GTest.h>
#include <folly/portability/SysTypes.h>
#include <folly/system/arch/x86.h>

#if defined(__x86_64__) && defined(__linux__)
// Defined by memcpy.S when it is built with AVX2; MemcpyParams below mirrors
// its layout. __folly_memcpy_zmm is missing when AVX-512 is disabled.
extern "C" {
[[gnu::weak]] extern unsigned long long __folly_memcpy_params[10];
[[gnu::weak]] void __folly_memcpy_zmm();
}
#endif

namespace {

constexpr size_t kSize = 4096 * 4;
constexpr size_t kBufSize = 4096 * 50;
std::array<char, kBufSize> src;
std::array<char, kBufSize> dst;

char expected_src(size_t offset) {
  return static_cast<char>(offset % 128);
}

char expected_dst(size_t offset) {
  // Don't use any common characters with src.
  return static_cast<char>((offset % 128) + 128);
}

void init(size_t size) {
  for (size_t i = 0; i < size; ++i) {
    src[i] = expected_src(i);
    dst[i] = expected_dst(i);
  }
}

// Compares __folly_memcpy(buf + to, buf + from, len) with memmove.
void checkMove(
    std::vector<char>& buf,
    std::vector<char>& expected,
    ssize_t from,
    ssize_t to,
    size_t len) {
  for (size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<char>(i % 251);
  }
  expected = buf;
  std::memmove(expected.data() + to, expected.data() + from, len);
  // Call __folly_memcpy directly so that asan doesn't complain about the
  // overlapping memcpy.
  folly::__folly_memcpy(buf.data() + to, buf.data() + from, len);
  ASSERT_EQ(buf, expected)
      << "__folly_memcpy(buf + " << to << ", buf + " << from << ", " << len
      << ")";
}
} // namespace

TEST(follyMemcpy, zeroLen)
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("nonnull-attribute") {
  // If length is 0, we shouldn't touch any memory.  So this should
  // not crash.
  char* srcNull = nullptr;
  char* dstNull = nullptr;
  folly::__folly_memcpy(dstNull, srcNull, 0);
}

// Test copy `len' bytes and verify that exactly `len' bytes are copied.
void testLen(size_t len, size_t dst_offset = 0, size_t src_offset = 0) {
  if (len + std::max(dst_offset, src_offset) + 1 > kBufSize) {
    return;
  }
  init(len + std::max(dst_offset, src_offset) + 1);
  void* ret = folly::__folly_memcpy(
      dst.data() + dst_offset, src.data() + src_offset, len);
  ASSERT_EQ(ret, dst.data() + dst_offset);
  for (size_t i = 0; i < len; ++i) {
    ASSERT_EQ(src[i + src_offset], expected_src(i + src_offset))
        << "__folly_memcpy(dst+" << dst_offset << ", src+" << src_offset << ", "
        << len << "), i = " << i;
    ASSERT_EQ(src[i + src_offset], dst[i + dst_offset])
        << "__folly_memcpy(dst+" << dst_offset << ", src+" << src_offset << ", "
        << len << "), i = " << i;
  }
  if (len + dst_offset < kBufSize) {
    ASSERT_EQ(dst[len + dst_offset], expected_dst(len + dst_offset))
        << "__folly_memcpy(dst+" << dst_offset << ", src+" << src_offset << ", "
        << len << "), overwrote";
  }
  if (src_offset > 0) {
    ASSERT_EQ(src[src_offset - 1], expected_src(src_offset - 1));
  }
  if (dst_offset > 0) {
    ASSERT_EQ(dst[dst_offset - 1], expected_dst(dst_offset - 1));
  }
}

TEST(follyMemcpy, small) {
  for (size_t len = 1; len < 8; ++len) {
    testLen(len);
  }
}

TEST(follyMemcpy, offset) {
  for (size_t dst_offset = 0; dst_offset < 32; dst_offset += 7) {
    for (size_t src_offset = 0; src_offset < 32; src_offset += 7) {
      for (size_t len = 8; len < 1000; len += 7) {
        testLen(len, dst_offset, src_offset);
      }
    }
  }
}

TEST(follyMemcpy, offsetHuge) {
  size_t kHuge = 49 * 4096;
  testLen(kHuge, 0, 0);
  testLen(kHuge, 16, 16);
  testLen(kHuge, 32, 32);
  testLen(kHuge, 7, 31);
  testLen(kHuge, 31, 2);
  testLen(kHuge, 0, 31);
  testLen(kHuge, 7, 0);
}

TEST(follyMemcpy, dstJustAheadOfSrcWithinPage) {
  // Pick dst offsets so that dst - src modulo 4096 takes each value near zero,
  // on both sides of the range where rep movsb is avoided.
  const auto base = reinterpret_cast<uintptr_t>(dst.data()) -
      reinterpret_cast<uintptr_t>(src.data());
  for (size_t rel : {0, 1, 2, 16, 31, 32, 33, 64, 4095}) {
    const size_t dst_offset = (rel - base) % 4096;
    for (size_t len : {1024, 1500, 4096, 4096 * 5 + 17}) {
      testLen(len, dst_offset, 0);
      testLen(len, dst_offset + 64, 64);
    }
  }
}

// Copies at and around the lengths where __folly_memcpy switches from its
// vector loop to rep movsb (1 KiB by default and on Intel, 2 KiB on AMD and
// Zen 5, 16 KiB on Zen 4), with misaligned and overlapping buffers.
TEST(follyMemcpy, aroundRepMovsbThreshold) {
  const size_t lens[] = {
      1023,
      1024,
      1025,
      1500,
      2047,
      2048,
      2049,
      4096,
      8192,
      16383,
      16384,
      16385};
  for (size_t len : lens) {
    for (size_t dst_offset = 0; dst_offset < 64; dst_offset += 9) {
      for (size_t src_offset = 0; src_offset < 64; src_offset += 13) {
        testLen(len, dst_offset, src_offset);
      }
    }
  }

  constexpr ssize_t kFrom = 16384 + 128;
  std::vector<char> buf(3 * kFrom);
  std::vector<char> expected(buf.size());
  for (size_t len : lens) {
    const ssize_t n = static_cast<ssize_t>(len);
    const ssize_t distances[] = {1, 31, 32, 33, 127, 128, 1000, n - 1, n};
    for (ssize_t distance : distances) {
      for (ssize_t sign : {-1, 1}) {
        checkMove(buf, expected, kFrom, kFrom + sign * distance, len);
        if (HasFatalFailure()) {
          return;
        }
      }
    }
  }
}

#if defined(__x86_64__) && defined(__linux__)
namespace {

constexpr unsigned long long kNever = ~0ULL;
constexpr unsigned long long kPrefetch = 8;

// The layout of __folly_memcpy_params; see the comment at the top of
// memcpy.S.
struct MemcpyParams {
  unsigned long long repMin;
  unsigned long long loopMax;
  unsigned long long unused;
  unsigned long long ntMin;
  unsigned long long zmmLo;
  unsigned long long zmmLen;
  unsigned long long alignMin;
  unsigned long long avoidWin;
  unsigned long long aliasWin;
  unsigned long long flags;
};
static_assert(sizeof(MemcpyParams) == sizeof(__folly_memcpy_params));

struct NamedParams {
  const char* name;
  MemcpyParams params;
};

bool hasMemcpyParams() {
  return &__folly_memcpy_params[0] != nullptr;
}

// False when the build disables AVX-512 or BOLT trapped the ZMM loop.
bool hasZmmLoop() {
  const auto fn = reinterpret_cast<const void*>(&__folly_memcpy_zmm);
  return fn != nullptr && !folly::detail::hasTrapOnEntry(fn);
}

MemcpyParams currentParams() {
  MemcpyParams params;
  std::memcpy(&params, __folly_memcpy_params, sizeof(params));
  return params;
}

void setParams(const MemcpyParams& params) {
  std::memcpy(__folly_memcpy_params, &params, sizeof(params));
}

struct CpuInfo {
  bool amd = false;
  bool intel = false;
  bool avx512 = false; // AVX-512F and VL, with the OS saving the ZMM state
  bool erms = false;
};

CpuInfo cpuInfo() {
  CpuInfo info;
  const folly::x86_cpuid_vendor vendor = folly::x86_cpuid_get_vendor();
  info.amd = vendor == folly::x86_cpuid_vendor::amd;
  info.intel = vendor == folly::x86_cpuid_vendor::intel;
  if (folly::x86_cpuid_max(0, nullptr) < 7) {
    return info;
  }
  unsigned int reg[4];
  folly::x86_cpuid(reg, 1);
  const bool osxsave = (reg[2] >> 27) & 1;
  folly::x86_cpuid(reg, 7, 0);
  const unsigned ebx = reg[1];
  info.erms = (ebx >> 9) & 1;
  const bool avx512fvl = ((ebx >> 16) & 1) && ((ebx >> 31) & 1);
  if (osxsave && avx512fvl) {
    unsigned xcr0 = 0;
    unsigned xcr0High = 0;
    asm("xgetbv" : "=a"(xcr0), "=d"(xcr0High) : "c"(0));
    info.avx512 = (xcr0 & 0xe6) == 0xe6;
  }
  return info;
}

// Every parameter set the constructor can pick, plus sets that move each
// threshold to where its path starts (257 bytes for rep_min, 1 KiB for the
// loop choices, 64 KiB + 1 for loop_max and nt_min, which are only checked
// above 64 KiB), so that every path runs on every CPU. Sets with 64-byte
// vectors are skipped without AVX-512.
std::vector<NamedParams> paramSets() {
  // rep_min, loop_max, unused, nt_min, zmm_lo, zmm_len, align_min, avoid_win,
  // alias_win, flags
  std::vector<NamedParams> sets = {
      {"before_init", {1024, 0, 0, kNever, 0, 0, kNever, 0, 0, 0}},
      {"amd_default", {2048, 0, 0, kNever, 0, 0, kNever, 32, 0, 0}},
      {"intel_skx", {1024, 0, 0, 16 << 20, 0, 0, kNever, 0, 0, kPrefetch}},
      {"zen4", {16384, 0, 0, 8 << 20, 0, 0, kNever, 32, 0, kPrefetch}},
      {"loop_only", {kNever, kNever, 0, kNever, 0, 0, kNever, 0, 0, 0}},
      {"rep_from_257", {257, 0, 0, kNever, 0, 0, kNever, 32, 0, 0}},
      {"all_windows", {257, 65538, 0, 70000, 0, 0, 1024, 32, 256, 0}},
      {"aligned_only", {kNever, kNever, 0, kNever, 0, 0, 1024, 0, 2048, 0}},
      {"nt_above_64k", {257, 0, 0, 65537, 0, 0, kNever, 32, 0, 0}},
      {"nt_prefetch_above_64k",
       {257, 0, 0, 65537, 0, 0, 1024, 0, 2048, kPrefetch}},
  };
  if (cpuInfo().avx512 && hasZmmLoop()) {
    sets.insert(
        sets.end(),
        {
            {"zen5", {2048, 0, 0, 16 << 20, 1024, 31744, kNever, 32, 0, 0}},
            {"zmm_loop_only",
             {kNever, kNever, 0, kNever, 1024, kNever, kNever, 0, 0, 0}},
            {"zmm_window", {257, 0, 0, kNever, 1024, 1024, 2048, 32, 256, 0}},
            {"zmm_nt_above_64k",
             {257, 0, 0, 65537, 1024, kNever, kNever, 32, 0, kPrefetch}},
        });
  }
  return sets;
}

std::vector<size_t> lengthsAround(const MemcpyParams& params) {
  std::vector<size_t> lens = {
      256, 257, 320, 511, 512, 513, 600, 1023, 1024, 2047, 2048, 2049};
  for (unsigned long long threshold :
       {params.repMin,
        params.loopMax,
        params.ntMin,
        params.zmmLo,
        params.zmmLo + params.zmmLen,
        params.alignMin}) {
    if (threshold == kNever || threshold > kBufSize / 2 || threshold < 2) {
      continue;
    }
    lens.push_back(threshold - 1);
    lens.push_back(threshold);
    lens.push_back(threshold + 1);
  }
  return lens;
}

void checkParamSet(const NamedParams& named) {
  SCOPED_TRACE(named.name);
  const MemcpyParams& params = named.params;
  auto restore = folly::makeGuard([saved = currentParams()] {
    setParams(saved);
  });
  setParams(params);
  for (size_t len = 0; len <= 1100; ++len) {
    testLen(len, len % 61, len % 37);
  }
  const auto base = reinterpret_cast<uintptr_t>(dst.data()) -
      reinterpret_cast<uintptr_t>(src.data());
  for (size_t len : lengthsAround(params)) {
    for (size_t dst_offset = 0; dst_offset < 64; dst_offset += 9) {
      for (size_t src_offset = 0; src_offset < 64; src_offset += 13) {
        testLen(len, dst_offset, src_offset);
      }
    }
    for (size_t rel : {1, 16, 32, 33, 4095}) {
      testLen(len, (rel - base) % 4096, 0);
    }
  }
  for (size_t len : {4096 * 5 + 17, 4096 * 40 + 3}) {
    testLen(len, 0, 0);
    testLen(len, 33, 1);
    testLen(len, (16 - base) % 4096, 0);
  }

  constexpr ssize_t kMaxMoveLen = 16384;
  constexpr ssize_t kFrom = kMaxMoveLen + 128;
  std::vector<char> buf(3 * kMaxMoveLen + 256);
  std::vector<char> expected(buf.size());
  for (size_t len : lengthsAround(params)) {
    const ssize_t n = static_cast<ssize_t>(len);
    if (n > kMaxMoveLen) {
      continue;
    }
    for (ssize_t distance :
         {ssize_t(1), ssize_t(32), ssize_t(64), n / 2, n - 1, n, n + 1}) {
      for (ssize_t sign : {-1, 1}) {
        checkMove(buf, expected, kFrom, kFrom + sign * distance, len);
      }
    }
  }

  // Overlapping moves above 64 KiB, where nt_min and loop_max apply, with dst
  // 1..32 bytes past src modulo 4096 (src = dst + 4080 and others) and
  // outside that window.
  constexpr ssize_t kLargeLen = 65537 + 4096;
  constexpr ssize_t kLargeFrom = 8192;
  std::vector<char> large(kLargeFrom + kLargeLen + 8192);
  std::vector<char> largeExpected(large.size());
  for (ssize_t len : {ssize_t(65537), kLargeLen}) {
    for (ssize_t distance :
         {ssize_t(1),
          ssize_t(16),
          ssize_t(4064),
          ssize_t(4080),
          ssize_t(4095),
          ssize_t(4096),
          ssize_t(4100)}) {
      checkMove(large, largeExpected, kLargeFrom, kLargeFrom - distance, len);
      checkMove(large, largeExpected, kLargeFrom, kLargeFrom + distance, len);
    }
  }
}

} // namespace

TEST(follyMemcpy, everyParameterSet) {
  if (!hasMemcpyParams()) {
    GTEST_SKIP() << "memcpy.S not built with AVX2";
  }
  for (const auto& params : paramSets()) {
    checkParamSet(params);
    if (HasFatalFailure()) {
      return;
    }
  }
}

TEST(follyMemcpy, paramsMatchCpu) {
  if (!hasMemcpyParams()) {
    GTEST_SKIP() << "memcpy.S not built with AVX2";
  }
  const CpuInfo cpu = cpuInfo();
  const MemcpyParams params = currentParams();
  // rep movsb is slow on AMD when dst is 1..32 bytes past src mod 4096.
  EXPECT_EQ(cpu.amd ? 32ULL : 0ULL, params.avoidWin);
  // No CPU uses the aligned-store loop or its 4 KiB alias window.
  EXPECT_EQ(kNever, params.alignMin);
  EXPECT_EQ(0ULL, params.aliasWin);
  if (!cpu.avx512 || !cpu.erms) {
    // Untuned: the defaults, with AMD's later rep movsb.
    EXPECT_EQ(cpu.amd ? 2048ULL : 1024ULL, params.repMin);
    EXPECT_EQ(0ULL, params.loopMax);
    EXPECT_EQ(kNever, params.ntMin);
    EXPECT_EQ(0ULL, params.zmmLen);
  }
  if (cpu.intel || !hasZmmLoop()) {
    // 64-byte vectors can lower the clock of the surrounding code on Intel,
    // so the constructor never enables them there, nor when the loop is
    // missing or trapped.
    EXPECT_EQ(0ULL, params.zmmLen);
  }
  if (params.ntMin != kNever) {
    EXPECT_GE(params.ntMin, 1 << 20);
  }
  // Otherwise the non-temporal path would be unreachable.
  EXPECT_LE(params.repMin, params.ntMin);
}
#endif

TEST(follyMemcpy, overlap) {
  static constexpr ssize_t kStartIndex = 1000;

  std::array<char, 2000> copy_buf;
  std::array<char, 2000> check_buf;

  for (ssize_t copy_size = 0; copy_size < 300; copy_size++) {
    for (ssize_t overlap_offset = -copy_size - 1;
         overlap_offset <= copy_size + 1;
         overlap_offset++) {
      for (size_t i = 0; i < check_buf.size(); i++) {
        copy_buf[i] = static_cast<char>(i % 128);
      }
      memset(check_buf.data(), static_cast<char>(-1), check_buf.size());

      memmove(check_buf.data(), copy_buf.data() + kStartIndex, copy_size);
      // Call __folly_memcpy directly so that asan doesn't complain about the
      // overlapping memcpy.
      folly::__folly_memcpy(
          copy_buf.data() + kStartIndex + overlap_offset,
          copy_buf.data() + kStartIndex,
          copy_size);

      for (ssize_t i = 1000 + overlap_offset - 1;
           i < 100 + overlap_offset + copy_size + 1;
           i++) {
        printf(
            "i: %zd, val: %c\n",
            i,
            *(copy_buf.data() + kStartIndex + overlap_offset + i));
      }

      for (ssize_t i = 0; i < copy_size; i++) {
        ASSERT_EQ(
            *(copy_buf.data() + kStartIndex + overlap_offset + i),
            *(check_buf.data() + i))
            << "Error after __folly_memcpy(src + " << kStartIndex << " + "
            << overlap_offset << ", src + " << kStartIndex << ", " << copy_size
            << ") at index i = " << i;
      }
    }
  }
}

TEST(follyMemcpy, main) {
  for (size_t len = 8; len <= 128; ++len) {
    testLen(len);
  }

  for (size_t len = 128; len <= kSize; len += 128) {
    testLen(len);
  }

  for (size_t len = 128; len <= kSize; len += 73) {
    testLen(len);
  }
}
