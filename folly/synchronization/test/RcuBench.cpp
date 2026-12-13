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

#include <atomic>
#include <cstdint>

#include <folly/Benchmark.h>
#include <folly/synchronization/Rcu.h>

using namespace folly;
using rcu_domain = folly::rcu_domain;

BENCHMARK(RcuReader, iters) {
  BenchmarkSuspender susp;

  {
    std::scoped_lock<rcu_domain> g(rcu_default_domain());
  }
  susp.dismiss();

  // run the test loop
  while (iters--) {
    std::scoped_lock<rcu_domain> g(rcu_default_domain());
  }
}

BENCHMARK(rcu_reader_lock_guard, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();

  {
    std::lock_guard<rcu_domain> g(domain);
  }
  susp.dismiss();

  while (iters--) {
    std::lock_guard<rcu_domain> g(domain);
  }
}

BENCHMARK(rcu_reader_unique_lock, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();

  {
    std::unique_lock<rcu_domain> g(domain);
  }
  susp.dismiss();

  while (iters--) {
    std::unique_lock<rcu_domain> g(domain);
  }
}

BENCHMARK(rcu_reader_with_load, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();
  int value = 42;
  std::atomic<int*> ptr{&value};
  folly::compiler_must_not_predict(ptr);
  std::uint64_t sum = 0;

  susp.dismiss();

  while (iters--) {
    std::scoped_lock<rcu_domain> g(domain);
    auto* current = ptr.load(std::memory_order_acquire);
    folly::compiler_must_not_predict(current);
    sum += *current;
  }
  folly::compiler_must_not_elide(sum);
}

BENCHMARK(RcuReaderRawLock, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();

  domain.lock();
  domain.unlock();
  susp.dismiss();

  while (iters--) {
    domain.lock();
    domain.unlock();
  }
}

BENCHMARK(RcuReaderLocalRef, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();
  rcu_domain::local_ref local(domain);

  local.lock();
  local.unlock();
  susp.dismiss();

  while (iters--) {
    local.lock();
    local.unlock();
  }
}

BENCHMARK(RcuReaderRawLockWithLoad, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();
  int value = 42;
  std::atomic<int*> ptr{&value};
  folly::compiler_must_not_predict(ptr);
  std::uint64_t sum = 0;

  susp.dismiss();

  while (iters--) {
    domain.lock();
    auto* current = ptr.load(std::memory_order_acquire);
    folly::compiler_must_not_predict(current);
    sum += *current;
    domain.unlock();
  }
  folly::compiler_must_not_elide(sum);
}

BENCHMARK(RcuReaderLocalRefWithLoad, iters) {
  BenchmarkSuspender susp;
  auto& domain = rcu_default_domain();
  rcu_domain::local_ref local(domain);
  int value = 42;
  std::atomic<int*> ptr{&value};
  folly::compiler_must_not_predict(ptr);
  std::uint64_t sum = 0;

  susp.dismiss();

  while (iters--) {
    local.lock();
    auto* current = ptr.load(std::memory_order_acquire);
    folly::compiler_must_not_predict(current);
    sum += *current;
    local.unlock();
  }
  folly::compiler_must_not_elide(sum);
}

BENCHMARK(RcuReaderNested, iters) {
  BenchmarkSuspender susp;

  {
    std::scoped_lock<rcu_domain> g(rcu_default_domain());
  }
  susp.dismiss();

  // run the test loop
  {
    std::scoped_lock<rcu_domain> outer(rcu_default_domain());
    while (iters--) {
      std::scoped_lock<rcu_domain> inner(rcu_default_domain());
    }
  }
}

BENCHMARK(RcuRetire, iters) {
  BenchmarkSuspender susp;

  rcu_retire<int>(nullptr, [](int*) noexcept {});
  susp.dismiss();

  while (iters--) {
    rcu_retire<int>(nullptr, [](int*) noexcept {});
  }
}

int main(int argc, char* argv[]) {
  folly::gflags::ParseCommandLineFlags(&argc, &argv, true);
  folly::runBenchmarks();

  return 0;
}
