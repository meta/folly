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

#include <folly/system/os/linux/glibc/rseq.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#if defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#endif

#include <folly/Benchmark.h>
#include <folly/CPortability.h>
#include <folly/Utility.h>
#include <folly/init/Init.h>
#include <folly/lang/Assume.h>
#include <folly/lang/Keep.h>
#include <folly/portability/Sched.h>
#include <folly/portability/SysSyscall.h>
#include <folly/system/arch/x86.h>

extern "C" FOLLY_KEEP int probe_folly_linux_glibc_rseq_getcpu() noexcept {
  return folly::linux_glibc_rseq_getcpu();
}

namespace {

// Batch calls so the measured time exceeds the benchmark runner's baseline.
FOLLY_NOINLINE void run_getcpu(unsigned iters, auto getcpu) {
  constexpr unsigned calls_per_iteration = 16;
  while (iters-- != 0) {
    for (unsigned call = 0; call < calls_per_iteration; ++call) {
      folly::doNotOptimizeAway(getcpu());
    }
  }
}

#if defined(__linux__) && defined(__x86_64__)
using vdso_getcpu_fn = int(unsigned*, unsigned*, void*);

vdso_getcpu_fn* get_vdso_getcpu() {
  constexpr int flags = RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD;
  auto* vdso = dlopen("linux-vdso.so.1", flags);
  auto* fptr = vdso == nullptr ? nullptr : dlsym(vdso, "__vdso_getcpu");
  if (fptr == nullptr) {
    std::fputs("could not resolve __vdso_getcpu\n", stderr);
    std::exit(EXIT_FAILURE);
  }
  return reinterpret_cast<vdso_getcpu_fn*>(fptr);
}

BENCHMARK(vdso_getcpu_16x, iters) {
  folly::BenchmarkSuspender suspender;
  static auto* const vdso_getcpu = get_vdso_getcpu();
  suspender.dismissing([&] {
    run_getcpu(iters, [getcpu = vdso_getcpu] {
      unsigned cpu = 0;
      getcpu(&cpu, nullptr, nullptr);
      return cpu;
    });
  });
}

BENCHMARK(rdpid_16x, iters) {
  if (!folly::x86_rdpid_available()) {
    return;
  }
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  run_getcpu(iters, [] {
    return folly::to_narrow(folly::x86_rdpid_volatile() & mask);
  });
}

BENCHMARK(rdtscp_16x, iters) {
  if (!folly::x86_rdtscp_available()) {
    return;
  }
  constexpr auto mask = folly::x86_rdpid_linux_mask_pid;
  run_getcpu(iters, [] {
    return folly::to_narrow(folly::x86_rdtscp_volatile().cpuid & mask);
  });
}
#endif

#if defined(__linux__) || defined(__FreeBSD__)
BENCHMARK(sched_getcpu_16x, iters) {
  run_getcpu(iters, [] { return sched_getcpu(); });
}
#endif

#if defined(__linux__) && defined(SYS_rseq) && \
    (defined(__x86_64__) || defined(__aarch64__))
class rseq_registration {
 public:
  rseq_registration() noexcept { update(0, "rseq registration"); }
  ~rseq_registration() { update(rseq_flag_unregister, "rseq unregister"); }

  rseq_registration(const rseq_registration&) = delete;
  rseq_registration(rseq_registration&&) = delete;
  rseq_registration& operator=(const rseq_registration&) = delete;
  rseq_registration& operator=(rseq_registration&&) = delete;

  const std::uint32_t* cpu_id() const noexcept { return &abi_.cpu_id; }

 private:
  static void update(int flags, const char* error) noexcept {
    const auto result = folly::detail::linux_syscall(
        SYS_rseq,
        &abi_,
        sizeof(abi_),
        flags,
        folly::linux_glibc_rseq_signature);
    if (result != 0) {
      std::perror(error);
      std::exit(EXIT_FAILURE);
    }
  }

  static constexpr int rseq_flag_unregister = 1;
  static inline constinit thread_local folly::linux_glibc_rseq abi_{};
};

const std::uint32_t* find_glibc_rseq_cpu_id() {
  if constexpr (folly::linux_glibc_rseq_maybe_available) {
    const auto offset = folly::linux_glibc_rseq_offset();
    if (offset != folly::detail::linux_glibc_rseq_unavailable) {
      const auto address = folly::detail::linux_glibc_rseq_thread_pointer() +
          static_cast<std::uintptr_t>(offset);
      // The ABI offset is relative to the thread pointer
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      return &reinterpret_cast<const folly::linux_glibc_rseq*>(address)->cpu_id;
    }
  }
  return nullptr;
}

void run_direct_rseq_getcpu(unsigned iters, const std::uint32_t* cpu_id) {
  run_getcpu(iters, [cpu_id] {
    return __atomic_load_n(cpu_id, __ATOMIC_RELAXED);
  });
}

void run_rseq_benchmark(unsigned iters, auto run_glibc) {
  folly::BenchmarkSuspender suspender;
  if (auto* cpu_id = find_glibc_rseq_cpu_id()) {
    suspender.dismissing([&] { run_glibc(iters, cpu_id); });
    return;
  }

  // The public glibc helpers cannot see our registration
  const rseq_registration owned;
  suspender.dismissing([&] { run_direct_rseq_getcpu(iters, owned.cpu_id()); });
}

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ_HAS_HEADER
BENCHMARK(rseq_getcpu_16x, iters) {
  run_rseq_benchmark(iters, [](unsigned count, const std::uint32_t*) {
    run_getcpu(count, [] { return folly::linux_glibc_rseq_getcpu(); });
  });
}

BENCHMARK(rseq_getcpu_assume_16x, iters) {
  run_rseq_benchmark(iters, [](unsigned count, const std::uint32_t*) {
    run_getcpu(count, [] {
      folly::assume(folly::linux_glibc_rseq_available());
      return folly::linux_glibc_rseq_getcpu();
    });
  });
}
#endif

BENCHMARK(rseq_getcpu_direct_16x, iters) {
  run_rseq_benchmark(iters, run_direct_rseq_getcpu);
}
#endif

} // namespace

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
}
