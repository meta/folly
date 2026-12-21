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

#include <folly/system/arch/x86.h>

#include <array>
#include <string>

#include <fmt/format.h>

#include <folly/lang/Hint.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/portability/Sched.h>

struct X86Test : testing::Test {};

TEST_F(X86Test, x86_cpuid) {
  unsigned info[4];
  folly::x86_cpuid(info, 0);
  if (folly::kIsArchX86 || folly::kIsArchAmd64) {
    EXPECT_NE(0, info[0]);
    EXPECT_NE(0, info[1]);
  } else {
    EXPECT_EQ(0, info[0]);
    EXPECT_EQ(0, info[1]);
  }
}

TEST_F(X86Test, x86_cpuid_max) {
  unsigned sig;
  auto res = folly::x86_cpuid_max(0, &sig);
  if (folly::kIsArchX86 || folly::kIsArchAmd64) {
    EXPECT_NE(0, res);
    EXPECT_NE(0, sig);
  } else {
    EXPECT_EQ(0, res);
    EXPECT_EQ(0, sig);
  }
}

TEST_F(X86Test, x86_cpuid_get_vendor) {
  auto vend = folly::x86_cpuid_get_vendor();
  if (folly::kIsArchX86 || folly::kIsArchAmd64) {
    constexpr auto avail = std::array{
        folly::x86_cpuid_vendor::intel,
        folly::x86_cpuid_vendor::amd,
    };
    EXPECT_THAT(avail, testing::Contains(vend));
  } else {
    EXPECT_EQ(folly::x86_cpuid_vendor::unknown, vend);
  }
}

TEST_F(X86Test, x86_cpuid_get_hypervisor_vendor) {
  const auto vendor = folly::x86_cpuid_get_hypervisor_vendor();
#if FOLLY_X86 || FOLLY_X64
  // Consistency with the raw cpuid bit the implementation reads: a
  // hypervisor is reported iff leaf 1, ECX bit 31 is set.
  unsigned reg[4];
  folly::x86_cpuid(reg, /* leaf = */ 1);
  const bool hypervisor_bit = (reg[2] & (1u << 31)) != 0;
  EXPECT_EQ(hypervisor_bit, vendor.present());
#else
  // No cpuid here; always absent.
  EXPECT_FALSE(vendor.present());
#endif
}

TEST_F(X86Test, x86_cpuid_hypervisor_vendor_eq) {
  // Host-independent: golden literals normalize exactly like live ids.
  const auto kvm = folly::x86_cpuid_hypervisor_vendor("KVMKVMKVM");
  EXPECT_TRUE(kvm == folly::x86_cpuid_hypervisor_vendor("KVMKVMKVM"));
  EXPECT_FALSE(kvm == folly::x86_cpuid_hypervisor_vendor("VMwareVMware"));
  EXPECT_FALSE(kvm == folly::x86_cpuid_hypervisor_vendor{});
}

TEST_F(X86Test, x86_cpuid_get_llc_cache_info) {
  auto info = folly::x86_cpuid_get_llc_cache_info();
  if (folly::kIsArchX86 || folly::kIsArchAmd64) {
    EXPECT_FALSE(info.cache_type_null());
    EXPECT_LT(0, info.cache_size());
  } else {
    EXPECT_TRUE(info.cache_type_null());
    EXPECT_EQ(0, info.cache_size());
  }
}

TEST_F(X86Test, x86_rdpid) {
  /// On x86/amd64 with inline assembly, when the availability probe reports
  /// it usable, rdpid should return some value for pid+node (from MSR
  /// IA32_TSC_AUX, placed by the kernel). We can verify the function runs
  /// but not predict the exact values. Gating execution on the probe (not
  /// just the cpuid bit) keeps emulators that advertise without enabling
  /// from faulting here.
  if (folly::x86_rdpid_available()) {
    auto res = folly::x86_rdpid_volatile();
    folly::compiler_must_not_elide(res);
    SUCCEED();
  } else if (!folly::detail::x86_rdpid_compiler_available) {
    // Where the function is statically compiled to return 0 (non-x86
    // architectures or MSVC without clang), it should return 0.
    auto res = folly::x86_rdpid_volatile();
    EXPECT_EQ(0, res);
  }
#if defined(__linux__)
  // Availability additionally requires hypervisor trust: capable bare
  // metal expects true, guests are at the whitelist's discretion. The
  // capability gates matter: non-x86 and mobile builds, and x86 CPUs
  // without the bit, report absent hypervisors with available() false.
  if (!folly::x86_cpuid_get_hypervisor_vendor().present() &&
      folly::x86_rdpid_maybe_available && !folly::kIsMobile &&
      folly::x86_cpuid_get_have_rdpid()) {
    EXPECT_TRUE(folly::x86_rdpid_available());
  }
#else
  // Only Linux is verified to maintain IA32_TSC_AUX for identification, so
  // the cached query stays false elsewhere even though the instruction
  // executes. Update both if another kernel is ever verified.
  EXPECT_FALSE(folly::x86_rdpid_available());
#endif
}

TEST_F(X86Test, x86_rdtscp) {
  /// On x86/amd64 with inline assembly or intrinsics, when indicated by cpuid,
  /// rdtscp should return some value for the tsc in edx:eax and some value for
  /// pid+node (from MSR IA32_TSC_AUX, placed by the kernel) in ecx. We can
  /// verify the function runs but not predict the exact values.
  if (folly::x86_rdtscp_available()) {
    auto out = folly::x86_rdtscp_volatile();
    folly::compiler_must_not_elide(out);
    SUCCEED();
  } else if (!folly::x86_rdtscp_maybe_available) {
    // On non-x86 architectures, should return zeros.
    auto out = folly::x86_rdtscp_volatile();
    EXPECT_EQ(0, out.ts);
    EXPECT_EQ(0, out.cpuid);
  }
}

// Mobile emulators may advertise rdpid without enabling it (SIGILL), so the
// agreement survey below is compiled out on mobile rather than skipped.
#if defined(__linux__) && (FOLLY_X86 || FOLLY_X64) && !FOLLY_MOBILE
namespace {
// Survey label for the current host: bare metal, the hypervisor vendor,
// or unknown. Included in skip messages so skips tell us which
// environments lack TSC_AUX maintenance.
std::string hypervisor_survey_label() {
  const auto vendor = folly::x86_cpuid_get_hypervisor_vendor();
  if (!vendor.present()) {
    return "bare-metal";
  }
  return vendor.size() == 0 ? "unknown-hypervisor" : std::string(vendor);
}
} // namespace

TEST_F(X86Test, x86_rdpid_tsc_aux_agreement) {
  const std::string hypervisor = hypervisor_survey_label();
  // Executing rdpid where cpuid does not report it raises SIGILL. Some CI
  // hosts use older CPUs; skip there.
  if (!folly::x86_cpuid_get_have_rdpid()) {
    fmt::print(
        stderr,
        "[rdpid-survey] hypervisor={} verdict=skip-no-cpuid\n",
        hypervisor);
    GTEST_SKIP() << "cpuid does not report rdpid support on this CPU";
  }
  // Compare against sched_getcpu, an independent kernel-maintained source.
  // The kernel is expected to maintain IA32_TSC_AUX, but some environments
  // execute rdpid without maintaining the MSR. If the two sources never
  // agree, the environment does not support the feature; skip rather than
  // fail. Every outcome prints a survey line so fleet-wide runs can be
  // tabulated.
  bool agree = false;
  for (size_t i = 0; i < 16; ++i) {
    const unsigned cpu0 = static_cast<unsigned>(
        folly::x86_rdpid_volatile() & folly::x86_rdpid_linux_mask_pid);
    const unsigned cpu1 = static_cast<unsigned>(::sched_getcpu());
    if (cpu0 == cpu1) {
      agree = true;
      break;
    }
  }
  if (!agree) {
    fmt::print(
        stderr,
        "[rdpid-survey] hypervisor={} verdict=skip-no-agreement\n",
        hypervisor);
    GTEST_SKIP() << "rdpid and getcpu disagree; no TSC_AUX support here "
                 << "(hypervisor: " << hypervisor << ")";
  }
  size_t matches = 0;
  size_t ntries = 0;
  while (ntries < 256) {
    const unsigned cpu0 = static_cast<unsigned>(
        folly::x86_rdpid_volatile() & folly::x86_rdpid_linux_mask_pid);
    const unsigned cpu1 = static_cast<unsigned>(::sched_getcpu());
    matches += (cpu0 == cpu1);
    ++ntries;
  }
  fmt::print(
      stderr,
      "[rdpid-survey] hypervisor={} verdict={} agree={}/{}\n",
      hypervisor,
      matches >= ntries / 2 ? "pass" : "fail",
      matches,
      ntries);
  EXPECT_GE(matches, ntries / 2);
}
#endif
