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

template <std::size_t Bytes>
struct payload {
  std::uint64_t words[Bytes / sizeof(std::uint64_t)]{};
};

template <std::size_t Bytes>
using sync_type = folly::seq_synchronized<payload<Bytes>>;

template <std::size_t Bytes>
using sync_type_n = folly::seq_synchronized<
    payload<Bytes>,
    {.step = folly::seq_count_step::arbitrary}>;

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

#define FOLLY_SEQ_BENCH_SYNC_PROBES(bytes)                                   \
  extern "C" FOLLY_KEEP void probe_folly_seq_synchronized_store_##bytes(     \
      sync_type<bytes>& sync, payload<bytes> const& value) {                 \
    sync.store(value);                                                       \
  }                                                                          \
  extern "C" FOLLY_KEEP void probe_folly_seq_synchronized_store_n_##bytes(   \
      sync_type_n<bytes>& sync,                                              \
      payload<bytes> const& value,                                           \
      std::uintptr_t n) {                                                    \
    sync.store(value, n);                                                    \
  }                                                                          \
  extern "C" FOLLY_KEEP void probe_folly_seq_synchronized_update_##bytes(    \
      sync_type<bytes>& sync, std::uint64_t addend) {                        \
    auto value = sync.unsynchronized_load();                                 \
    value.words[0] += addend;                                                \
    sync.store(value);                                                       \
  }                                                                          \
  extern "C" FOLLY_KEEP std::uint64_t                                        \
  probe_folly_seq_synchronized_load_##bytes(                                 \
      sync_type<bytes> const& sync, payload<bytes>& out) {                   \
    auto const snapshot = sync.load();                                       \
    out = snapshot.value;                                                    \
    return snapshot.stamp.to_raw();                                          \
  }                                                                          \
  extern "C" FOLLY_KEEP std::uint64_t                                        \
  probe_folly_seq_synchronized_stamp_##bytes(sync_type<bytes> const& sync) { \
    return sync.stamp().to_raw();                                            \
  }

FOLLY_SEQ_BENCH_SYNC_PROBES(8)
FOLLY_SEQ_BENCH_SYNC_PROBES(16)
FOLLY_SEQ_BENCH_SYNC_PROBES(32)
FOLLY_SEQ_BENCH_SYNC_PROBES(64)

#undef FOLLY_SEQ_BENCH_SYNC_PROBES

namespace {

template <
    folly::seq_count_step Step,
    folly::seq_sync_mm Mm = folly::seq_sync_mm::thread>
using twin_sync = folly::seq_synchronized<
    payload<16>,
    {.mm = Mm, .storage = folly::seq_value_storage::twin, .step = Step}>;

using unit_twin = twin_sync<folly::seq_count_step::unit>;
using arbitrary_twin = twin_sync<folly::seq_count_step::arbitrary>;
using signal_twin =
    twin_sync<folly::seq_count_step::unit, folly::seq_sync_mm::signal>;

} // namespace

extern "C" FOLLY_KEEP void probe_folly_atomic_seq_twin_unit_store_16(
    unit_twin& sync, payload<16> const& value) {
  sync.store(value);
}

extern "C" FOLLY_KEEP bool probe_folly_atomic_seq_twin_unit_try_load_16(
    unit_twin const& sync, payload<16>& out) {
  if (auto const snapshot = sync.try_load()) {
    out = snapshot->value;
    return true;
  }
  return false;
}

extern "C" FOLLY_KEEP void probe_folly_atomic_seq_twin_arbitrary_store_16(
    arbitrary_twin& sync, payload<16> const& value, std::uintptr_t n) {
  sync.store(value, n);
}

extern "C" FOLLY_KEEP bool probe_folly_atomic_seq_twin_arbitrary_try_load_16(
    arbitrary_twin const& sync, payload<16>& out) {
  if (auto const snapshot = sync.try_load()) {
    out = snapshot->value;
    return true;
  }
  return false;
}

extern "C" FOLLY_KEEP void probe_folly_atomic_signal_seq_twin_store_16(
    signal_twin& sync, payload<16> const& value) {
  sync.store(value);
}

extern "C" FOLLY_KEEP bool probe_folly_atomic_signal_seq_twin_try_load_16(
    signal_twin const& sync, payload<16>& out) {
  if (auto const snapshot = sync.try_load()) {
    out = snapshot->value;
    return true;
  }
  return false;
}

//  Benchmarks of the writer and reader paths of seq_count and
//  seq_synchronized, alone and with the other side running on another
//  thread.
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

template <std::size_t Bytes>
void update_from_writer(sync_type<Bytes>& sync, std::uint64_t addend) {
  auto value = sync.unsynchronized_load();
  value.words[0] += addend;
  sync.store(value);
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

template <std::size_t Bytes>
struct sync_store {
  payload<Bytes> value;
  void operator()(sync_type<Bytes>& sync, std::uint64_t i) {
    value.words[0] = i;
    sync.store(value);
  }
};

template <std::size_t Bytes>
struct sync_store_n {
  payload<Bytes> value;
  void operator()(sync_type_n<Bytes>& sync, std::uint64_t i) {
    value.words[0] = i;
    sync.store(value, i % 4 + 1);
  }
};

template <std::size_t Bytes>
struct sync_update {
  void operator()(sync_type<Bytes>& sync, std::uint64_t i) {
    update_from_writer(sync, i);
  }
};

template <std::size_t Bytes>
struct sync_load {
  FOLLY_ALWAYS_INLINE void operator()(
      sync_type<Bytes> const& sync, std::uint64_t) const {
    auto const snapshot = sync.load();
    for (auto word : snapshot.value.words) {
      folly::doNotOptimizeAway(word);
    }
    folly::doNotOptimizeAway(snapshot.stamp.to_raw());
  }
};

template <std::size_t Bytes>
struct sync_try_load {
  FOLLY_ALWAYS_INLINE bool operator()(
      sync_type<Bytes> const& sync, std::uint64_t) const {
    if (auto const snapshot = sync.try_load()) {
      for (auto word : snapshot->value.words) {
        folly::doNotOptimizeAway(word);
      }
      folly::doNotOptimizeAway(snapshot->stamp.to_raw());
      return true;
    }
    return false;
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

BENCHMARK_DRAW_LINE();

#define FOLLY_SEQ_BENCH_SYNC(type, op, bytes)          \
  BENCHMARK(seq_synchronized_##op##_##bytes, iters) {  \
    run_alone<type<bytes>>(iters, sync_##op<bytes>{}); \
  }

FOLLY_SEQ_BENCH_SYNC(sync_type, store, 8)
FOLLY_SEQ_BENCH_SYNC(sync_type, store, 16)
FOLLY_SEQ_BENCH_SYNC(sync_type, store, 32)
FOLLY_SEQ_BENCH_SYNC(sync_type, store, 64)
BENCHMARK_DRAW_LINE();
FOLLY_SEQ_BENCH_SYNC(sync_type_n, store_n, 8)
FOLLY_SEQ_BENCH_SYNC(sync_type_n, store_n, 16)
FOLLY_SEQ_BENCH_SYNC(sync_type_n, store_n, 32)
FOLLY_SEQ_BENCH_SYNC(sync_type_n, store_n, 64)
BENCHMARK_DRAW_LINE();
FOLLY_SEQ_BENCH_SYNC(sync_type, update, 8)
FOLLY_SEQ_BENCH_SYNC(sync_type, update, 16)
FOLLY_SEQ_BENCH_SYNC(sync_type, update, 32)
FOLLY_SEQ_BENCH_SYNC(sync_type, update, 64)
BENCHMARK_DRAW_LINE();
FOLLY_SEQ_BENCH_SYNC(sync_type, load, 8)
FOLLY_SEQ_BENCH_SYNC(sync_type, load, 16)
FOLLY_SEQ_BENCH_SYNC(sync_type, load, 32)
FOLLY_SEQ_BENCH_SYNC(sync_type, load, 64)
BENCHMARK_DRAW_LINE();

#undef FOLLY_SEQ_BENCH_SYNC

BENCHMARK(seq_synchronized_store_while_loading_16, iters) {
  run_against<sync_type<16>>(iters, sync_store<16>{}, sync_try_load<16>{});
}

BENCHMARK(seq_synchronized_store_while_loading_32, iters) {
  run_against<sync_type<32>>(iters, sync_store<32>{}, sync_try_load<32>{});
}

BENCHMARK_COUNTERS(
    seq_synchronized_try_load_while_storing_16, counters, iters) {
  run_against<sync_type<16>>(
      counters, iters, sync_try_load<16>{}, sync_store<16>{});
}

BENCHMARK_COUNTERS(
    seq_synchronized_try_load_while_storing_32, counters, iters) {
  run_against<sync_type<32>>(
      counters, iters, sync_try_load<32>{}, sync_store<32>{});
}

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
}
