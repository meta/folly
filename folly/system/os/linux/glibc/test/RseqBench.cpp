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

#include <cstdio>

#include <folly/Benchmark.h>
#include <folly/CPortability.h>
#include <folly/init/Init.h>
#include <folly/lang/Keep.h>

extern "C" FOLLY_KEEP int probe_folly_linux_glibc_rseq_getcpu() noexcept {
  return folly::linux_glibc_rseq_getcpu();
}

namespace {

constexpr unsigned kCallsPerIteration = 16;

FOLLY_NOINLINE void run_rseq_getcpu(unsigned iters) {
  while (iters-- != 0) {
    for (unsigned call = 0; call < kCallsPerIteration; ++call) {
      folly::doNotOptimizeAway(folly::linux_glibc_rseq_getcpu());
    }
  }
}

// Batch calls so the measured time exceeds the benchmark runner's baseline.
BENCHMARK(rseq_getcpu_16x, iters) {
  run_rseq_getcpu(iters);
}

} // namespace

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  if (!folly::linux_glibc_rseq_available()) {
    std::fputs("glibc rseq unavailable; skipping benchmark\n", stderr);
    return 0;
  }
  folly::runBenchmarks();
}
