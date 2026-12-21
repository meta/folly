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

namespace folly {
namespace detail {

std::atomic<int> x86_rdpid_available_cache{0};

std::atomic<int> x86_rdtscp_available_cache{0};

// Golden trusted ids. KVM maintains the MSR per vCPU on host kernels with
// the 5.13 fix series.
constexpr x86_cpuid_hypervisor_vendor x86_hypervisor_vendor_tsc_aux_ok[] = {
    x86_cpuid_hypervisor_vendor("KVMKVMKVM"),
};

namespace {
// Hypervisors known to maintain IA32_TSC_AUX and to enable the rdpid/rdtscp
// instructions they advertise (on Intel VT-x both share one enable control,
// so a guest that advertises without enabling faults with SIGILL).
// Bare metal needs no entry (absence of a hypervisor is trusted).
// Entries compare by exact bytes with no libc calls, so this stays
// ifunc-safe. Extend with x86_test survey data.
[[maybe_unused]] bool x86_hypervisor_tsc_aux_trusted(
    x86_cpuid_hypervisor_vendor vendor) {
  for (auto const& golden : x86_hypervisor_vendor_tsc_aux_ok) {
    if (vendor == golden) {
      return true;
    }
  }
  return false;
}
} // namespace

FOLLY_NOINLINE bool x86_rdpid_available_slow() noexcept {
  bool available = false;
  // Mobile emulators and phone hypervisors may advertise the feature
  // without enabling it; never trust mobile guests.
  if (!kIsMobile && x86_rdpid_maybe_available && x86_cpuid_get_have_rdpid()) {
    // TSC_AUX maintenance is a kernel/hypervisor behavior, not a CPU
    // feature: trust bare metal and whitelisted hypervisors only, so a
    // stale or constant MSR can never silently collapse spreading.
    // Machine size is the caller's concern: the documented pid mask
    // doubles as the max value, and callers using rdpid for
    // identification must check their bounds against it.
    auto const vendor = x86_cpuid_get_hypervisor_vendor();
    available = !vendor.present() || x86_hypervisor_tsc_aux_trusted(vendor);
  }
  // Optimistic concurrency: concurrent probes compute the same value, so a
  // plain first-writer-wins store is sufficient.
  int const desired = available ? 1 : -1;
  int expected = 0;
  if (x86_rdpid_available_cache.compare_exchange_strong(
          expected, desired, std::memory_order_relaxed)) {
    return available;
  }
  return expected > 0;
}

FOLLY_NOINLINE bool x86_rdtscp_available_slow() noexcept {
  bool available = false;
  // Mobile emulators and phone hypervisors may advertise the feature
  // without enabling it; never trust mobile guests.
  if (!kIsMobile && x86_rdtscp_maybe_available && x86_cpuid_get_have_rdtscp()) {
    // Executing rdtscp is a hypervisor behavior, not a CPU feature: on
    // Intel VT-x it shares its enable control with rdpid, so guests that
    // advertise without enabling fault with SIGILL. Trust bare metal and
    // whitelisted hypervisors only.
    auto const vendor = x86_cpuid_get_hypervisor_vendor();
    available = !vendor.present() || x86_hypervisor_tsc_aux_trusted(vendor);
  }
  // Optimistic concurrency: concurrent probes compute the same value, so a
  // plain first-writer-wins store is sufficient.
  int const desired = available ? 1 : -1;
  int expected = 0;
  if (x86_rdtscp_available_cache.compare_exchange_strong(
          expected, desired, std::memory_order_relaxed)) {
    return available;
  }
  return expected > 0;
}

} // namespace detail

} // namespace folly
