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

#ifndef _MSC_VER
#define _GNU_SOURCE 1 // for RTLD_NOLOAD
#endif

#include <folly/system/arch/x86.h>

#include <folly/Benchmark.h>
#include <folly/lang/Keep.h>
#include <folly/portability/Config.h>
#include <folly/portability/Sched.h>

#ifndef _MSC_VER
#include <dlfcn.h>
#endif

extern "C" FOLLY_KEEP uintptr_t check_folly_x86_rdpid_volatile() {
  return folly::x86_rdpid_volatile();
}

extern "C" FOLLY_KEEP uint64_t check_folly_x86_rdtscp_volatile(uint32_t* ecx) {
  auto out = folly::x86_rdtscp_volatile();
  *ecx = out.cpuid;
  return out.ts;
}

extern "C" FOLLY_KEEP unsigned check_folly_x86_rdpid_linux_read_cpuid() {
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  return folly::to_narrow(folly::x86_rdpid_volatile() & mask);
}

extern "C" FOLLY_KEEP unsigned check_folly_x86_rdtscp_linux_read_cpuid() {
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  return folly::to_narrow(folly::x86_rdtscp_volatile().cpuid & mask);
}

#if defined(__linux__)

BENCHMARK(rdpid, iters) {
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  if (!folly::x86_rdpid_available()) {
    return;
  }
  uintptr_t value = 0;
  while (iters--) {
    auto pid = folly::x86_rdpid_volatile() & mask;
    folly::compiler_must_not_predict(pid);
    value ^= pid;
  }
  folly::compiler_must_not_elide(value);
}

BENCHMARK(rdtscp, iters) {
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  if (!folly::x86_rdtscp_available()) {
    return;
  }
  uintptr_t value = 0;
  while (iters--) {
    auto pid = folly::x86_rdtscp_volatile().cpuid & mask;
    folly::compiler_must_not_predict(pid);
    value ^= pid;
  }
  folly::compiler_must_not_elide(value);
}

BENCHMARK(sched_getcpu, iters) {
  int value = 0;
  while (iters--) {
    auto cpu = sched_getcpu();
    folly::compiler_must_not_predict(cpu);
    value ^= cpu;
  }
  folly::compiler_must_not_elide(value);
}

#if defined(FOLLY_HAVE_LINUX_VDSO)

BENCHMARK(vdso_getcpu, iters) {
  // like in AccessSpreader
  using sig = int(unsigned*, unsigned*, void*);
  void* vdso = dlopen("linux-vdso.so.1", RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
  CHECK(vdso);
  auto vdso_getcpu = reinterpret_cast<sig*>(dlsym(vdso, "__vdso_getcpu"));
  CHECK(vdso_getcpu);

  int value = 0;
  while (iters--) {
    unsigned cpu = 0;
    vdso_getcpu(&cpu, nullptr, nullptr);
    folly::compiler_must_not_predict(cpu);
    value ^= cpu;
  }
  folly::compiler_must_not_elide(value);
}

#endif // defined(FOLLY_HAVE_LINUX_VDSO)

#endif // defined(__linux__)

int main() {
  folly::runBenchmarks();
  return 0;
}
