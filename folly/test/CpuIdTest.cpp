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

#include <folly/CpuId.h>

#include <folly/portability/GTest.h>

using namespace folly;

TEST(CpuId, Simple) {
  CpuId id;
  // All x64 CPUs should support MMX
  EXPECT_EQ(kIsArchAmd64, id.mmx());
}

TEST(CpuId, DecodeSignature) {
  struct Case {
    const char* cpu;
    uint32_t eax;
    uint32_t family;
    uint32_t model;
    uint32_t stepping;
  };
  // CPUID leaf 1 EAX as the named CPUs report it, plus one synthetic value
  // (last) that checks the extended fields are ignored below family 6.
  constexpr Case kCases[] = {
      {"Skylake-SP (Xeon Gold 6138)", 0x00050654, 6, 0x55, 4},
      {"Cooper Lake (Xeon Platinum 8339HC)", 0x0005065b, 6, 0x55, 11},
      {"Zen 3 Milan", 0x00a00f11, 0x19, 0x01, 1},
      {"Zen 4 Genoa", 0x00a10f11, 0x19, 0x11, 1},
      {"Zen 4c Bergamo (EPYC 9D64)", 0x00aa0f02, 0x19, 0xa0, 2},
      {"Zen 5 Turin (EPYC 9D25)", 0x00b10f10, 0x1a, 0x11, 0},
      // Base family 0xF without an extended family: Pentium 4.
      {"Pentium 4", 0x00000f29, 0xf, 2, 9},
      // Synthetic: base family 5 with nonzero extended family and model.
      {"base family 5", 0x0ff10543, 5, 4, 3},
  };
  for (const auto& c : kCases) {
    EXPECT_EQ(c.family, CpuId::decode_family(c.eax)) << c.cpu;
    EXPECT_EQ(c.model, CpuId::decode_model(c.eax)) << c.cpu;
    EXPECT_EQ(c.stepping, CpuId::decode_stepping(c.eax)) << c.cpu;
  }
  static_assert(CpuId::decode_model(0x00aa0f02) == 0xa0);
}

TEST(CpuId, HostSignatureAndCaches) {
  const CpuId id;
  if (!id.vendor_intel() && !id.vendor_amd()) {
    GTEST_SKIP() << "not an Intel or AMD CPU";
  }
  // Every x86-64 CPU is family 6 or later.
  EXPECT_LE(6U, id.family());
  const size_t l1 = id.data_cache_size(1);
  const size_t l2 = id.data_cache_size(2);
  const size_t l3 = id.data_cache_size(3);
  // 0 means unknown (for example an AMD CPU without TopologyExtensions).
  if (l1 != 0) {
    EXPECT_LE(4096U, l1);
  }
  if (l1 != 0 && l2 != 0) {
    EXPECT_LE(l1, l2);
  }
  if (l2 != 0 && l3 != 0) {
    EXPECT_LE(l2, l3);
  }
  EXPECT_EQ(0U, id.data_cache_size(0));
}

TEST(CpuId, Avx512OsEnabled) {
#if (FOLLY_X64 || FOLLY_X86) && !defined(_MSC_VER)
  const CpuId id;
  bool expected = false;
  if (id.osxsave()) {
    uint32_t eax;
    uint32_t edx;
    asm volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    expected = (eax & 0xe6) == 0xe6;
  }
  EXPECT_EQ(expected, id.avx512_os_enabled());
#else
  GTEST_SKIP() << "needs x86 inline assembly";
#endif
}
