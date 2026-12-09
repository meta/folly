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

#include <folly/synchronization/Seq.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#include <folly/Benchmark.h>
#include <folly/CPortability.h>
#include <folly/init/Init.h>
#include <folly/lang/Keep.h>
#include <folly/portability/Asm.h>

//  Code generation probes and their argument types.

namespace folly_seq_bench {

using seq_type = folly::seq_count<std::uint64_t>;
using seq_stamp = seq_type::stamp_type;
using seq_type_n =
    folly::seq_count<std::uint64_t, {.step = folly::seq_count_step::arbitrary}>;

/// A seq-count and the two words it protects.
template <typename Seq>
struct seq_pair_t {
  Seq seq;
  std::atomic<std::uint64_t> data[2]{};
};

using seq_pair = seq_pair_t<seq_type>;
using seq_pair_n = seq_pair_t<seq_type_n>;

} // namespace folly_seq_bench

using namespace folly_seq_bench;

extern "C" FOLLY_KEEP std::uint64_t probe_folly_seq_count_write_begin(
    seq_type& seq) {
  return seq.write_begin().to_raw();
}

extern "C" FOLLY_KEEP void probe_folly_seq_count_write_end(
    seq_type& seq, std::uint64_t begin) {
  seq.write_end(seq_stamp::from_raw(begin));
}

extern "C" FOLLY_KEEP void probe_folly_seq_count_write_end_n(
    seq_type_n& seq, std::uint64_t begin, std::uint64_t n) {
  seq.write_end(seq_type_n::stamp_type::from_raw(begin), n);
}

extern "C" FOLLY_KEEP std::uint64_t probe_folly_seq_count_read_begin(
    seq_type const& seq) {
  return seq.read_begin().to_raw();
}

extern "C" FOLLY_KEEP bool probe_folly_seq_count_read_retry(
    seq_type const& seq, std::uint64_t begin) {
  return seq.read_retry(seq_stamp::from_raw(begin));
}

extern "C" FOLLY_KEEP std::uint64_t probe_folly_seq_count_count_since(
    std::uint64_t newer, std::uint64_t older) {
  return seq_stamp::from_raw(newer).count_since(seq_stamp::from_raw(older));
}

extern "C" FOLLY_KEEP void probe_folly_seq_count_write_pair(
    seq_pair& pair, std::uint64_t a, std::uint64_t b) {
  auto const begin = pair.seq.write_begin();
  pair.data[0].store(a, std::memory_order_release);
  pair.data[1].store(b, std::memory_order_release);
  pair.seq.write_end(begin);
}

extern "C" FOLLY_KEEP void probe_folly_seq_count_write_pair_n(
    seq_pair_n& pair, std::uint64_t a, std::uint64_t b, std::uint64_t n) {
  auto const begin = pair.seq.write_begin();
  pair.data[0].store(a, std::memory_order_release);
  pair.data[1].store(b, std::memory_order_release);
  pair.seq.write_end(begin, n);
}

extern "C" FOLLY_KEEP bool probe_folly_seq_count_try_read_pair(
    seq_pair const& pair, std::uint64_t* out) {
  auto const begin = pair.seq.read_begin();
  if (begin.busy()) {
    return false;
  }
  auto const a = pair.data[0].load(std::memory_order_acquire);
  auto const b = pair.data[1].load(std::memory_order_acquire);
  if (pair.seq.read_retry(begin)) {
    return false;
  }
  out[0] = a;
  out[1] = b;
  return true;
}

//  Benchmarks of the writer and reader paths of seq_count, alone and
//  with the other side running on another thread.
//
//  The probe functions are kept for disassembly and are not benchmarked.
//  The timed loop is noinline, with timing started inside it so its call is
//  not timed. Operations can inline into each loop iteration.

namespace folly_seq_bench {

/// A reader critical section loading both words, failing if a writer critical
/// section intervenes.
FOLLY_ALWAYS_INLINE bool try_read_pair(
    seq_pair const& pair, std::uint64_t* out) {
  auto const begin = pair.seq.read_begin();
  if (begin.busy()) {
    return false;
  }
  auto const a = pair.data[0].load(std::memory_order_acquire);
  auto const b = pair.data[1].load(std::memory_order_acquire);
  if (pair.seq.read_retry(begin)) {
    return false;
  }
  out[0] = a;
  out[1] = b;
  return true;
}

template <bool CountSuccesses = false, typename State, typename Op>
FOLLY_NOINLINE auto run_benchmark_loop(
    folly::BenchmarkSuspender& suspender,
    State& state,
    std::size_t iters,
    Op& op) {
  return suspender.dismissing([&] {
    [[maybe_unused]] std::size_t successes = 0;
    for (std::size_t i = 0; i < iters; ++i) {
      if constexpr (CountSuccesses) {
        successes += op(state, i);
      } else {
        op(state, i);
      }
    }
    if constexpr (CountSuccesses) {
      return successes;
    }
  });
}

/// A writer critical section storing both words.
template <typename Seq, typename... Increment>
inline void write_pair(
    seq_pair_t<Seq>& pair,
    std::uint64_t a,
    std::uint64_t b,
    Increment... increment) {
  auto const begin = pair.seq.write_begin();
  pair.data[0].store(a, std::memory_order_release);
  pair.data[1].store(b, std::memory_order_release);
  pair.seq.write_end(begin, increment...);
}

/// Runs op once per iteration. The state escapes, so that the compiler keeps
/// every access to it.
template <typename State, typename Op>
void run_alone(std::size_t iters, Op op) {
  folly::BenchmarkSuspender braces;
  State state;
  folly::makeUnpredictable(state);
  run_benchmark_loop(braces, state, iters, op);
  folly::doNotOptimizeAway(state);
}

template <typename State, typename Run, typename Other>
void run_with_peer(Run run, Other other) {
  State state;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::thread thread([&ready, &stop, &state, other]() mutable {
    other(state, 0);
    ready.store(true, std::memory_order_release);
    for (std::uint64_t i = 1; !stop.load(std::memory_order_relaxed); ++i) {
      other(state, i);
    }
  });
  while (!ready.load(std::memory_order_acquire)) {
    folly::asm_volatile_pause();
  }
  run(state);
  stop.store(true, std::memory_order_relaxed);
  thread.join();
}

template <typename State, typename Timed, typename Other>
void run_against(std::size_t iters, Timed timed, Other other) {
  folly::BenchmarkSuspender braces;
  run_with_peer<State>(
      [&](State& state) { run_benchmark_loop(braces, state, iters, timed); },
      other);
}

// One timed attempt per iteration, even when no reads succeed.
template <typename State, typename Timed, typename Other>
void run_against(
    folly::UserCounters& counters,
    std::size_t iters,
    Timed timed,
    Other other) {
  folly::BenchmarkSuspender braces;
  std::size_t successes = 0;
  run_with_peer<State>(
      [&](State& state) {
        successes = run_benchmark_loop<true>(braces, state, iters, timed);
      },
      other);
  counters["attempts"] = static_cast<std::int64_t>(iters);
  counters["successes"] = static_cast<std::int64_t>(successes);
}

struct seq_write {
  void operator()(seq_pair& pair, std::uint64_t i) const {
    write_pair(pair, i, i);
  }
};

struct seq_write_n {
  void operator()(seq_pair_n& pair, std::uint64_t i) const {
    write_pair(pair, i, i, i % 4 + 1);
  }
};

struct seq_try_read {
  FOLLY_ALWAYS_INLINE bool operator()(
      seq_pair const& pair, std::uint64_t) const {
    std::uint64_t out[2];
    if (!try_read_pair(pair, out)) {
      return false;
    }
    folly::doNotOptimizeAway(out[0]);
    folly::doNotOptimizeAway(out[1]);
    return true;
  }
};

} // namespace folly_seq_bench

BENCHMARK(seq_count_write, iters) {
  run_alone<seq_pair>(iters, seq_write{});
}

BENCHMARK(seq_count_write_n, iters) {
  run_alone<seq_pair_n>(iters, seq_write_n{});
}

BENCHMARK(seq_count_try_read, iters) {
  run_alone<seq_pair>(iters, seq_try_read{});
}

BENCHMARK_DRAW_LINE();

BENCHMARK(seq_count_write_while_reading, iters) {
  run_against<seq_pair>(iters, seq_write{}, seq_try_read{});
}

BENCHMARK_COUNTERS(seq_count_try_read_while_writing, counters, iters) {
  run_against<seq_pair>(counters, iters, seq_try_read{}, seq_write{});
}

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
}
