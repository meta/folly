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

} // namespace detail

} // namespace folly
