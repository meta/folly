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

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <limits>
#include <thread>

#include <fmt/core.h>

#include <folly/Portability.h>
#include <folly/lang/SafeAssert.h>

namespace {

using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
constexpr std::array writer_gaps{25ns, 50ns, 100ns, 250ns, 1000ns};
constexpr unsigned max_burst_exponent = 10;
constexpr std::size_t reader_count = 4;
constexpr std::size_t reads_per_reader =
    folly::kIsSanitizeThread ? 10'000 : 250'000;
constexpr std::uint64_t write_limit = 100'000'000;
constexpr std::uint64_t write_batch = 64;
static_assert(write_limit % write_batch == 0);

using payload = std::array<std::uint64_t, 2>;
using twin_sync = folly::
    seq_synchronized<payload, {.storage = folly::seq_value_storage::twin}>;

struct samples {
  std::array<std::size_t, std::numeric_limits<std::size_t>::digits> histogram{};
  std::size_t maximum = 0;
  std::size_t mismatches = 0;
};

samples read_samples(twin_sync const& sync) {
  samples result;
  for (std::size_t j = 0; j < reads_per_reader; ++j) {
    // Count the same validation attempts that load() makes internally.
    auto snap = sync.try_load();
    std::size_t attempts = 1;
    while (!snap) {
      ++attempts;
      snap = sync.try_load();
    }
    auto const count = snap->stamp.count();
    result.mismatches += snap->stamp.busy() ||
        snap->value != payload{count, ~std::uint64_t{count}};
    auto const bucket = std::bit_width(attempts) - 1;
    ++result.histogram[static_cast<std::size_t>(bucket)];
    result.maximum = std::max(result.maximum, attempts);
  }
  return result;
}

void print_stats(
    std::chrono::nanoseconds gap,
    std::uint64_t writes_per_gap,
    std::uint64_t writes,
    std::chrono::duration<double, std::nano> elapsed,
    samples const& total) {
  auto const measured_writes = writes - write_batch;
  auto const interval = measured_writes == 0
      ? 0.0
      : elapsed.count() / static_cast<double>(measured_writes);
  fmt::print(
      "Twin read attempts: gap_ns={} writes_per_gap={} readers={} "
      "trials={} writes={} mean_write_interval_ns={:.1f} max={} "
      "write_cap_reached={}\n",
      gap.count(),
      writes_per_gap,
      reader_count,
      reader_count * reads_per_reader,
      measured_writes,
      interval,
      total.maximum,
      writes == write_limit ? "yes" : "no");
  for (std::size_t i = 0; i < total.histogram.size(); ++i) {
    if (auto const count = total.histogram[i]) {
      auto const first = std::size_t{1} << i;
      auto const last = first + (first - 1);
      fmt::print("[{}, {}] attempts: {}\n", first, last, count);
    }
  }
}

void run_case(std::chrono::nanoseconds gap, std::uint64_t writes_per_gap) {
  twin_sync sync{payload{0, ~std::uint64_t{0}}};
  std::array<samples, reader_count> results;
  std::array<std::thread, reader_count> readers;
  std::atomic<std::size_t> readers_remaining{reader_count};
  std::latch ready{reader_count};
  std::latch start{1};
  for (std::size_t i = 0; i < reader_count; ++i) {
    readers[i] = std::thread([&, i] {
      ready.count_down();
      start.wait();
      results[i] = read_samples(sync);
      readers_remaining.fetch_sub(1, std::memory_order_relaxed);
    });
  }

  std::uint64_t writes = 0;
  auto const publish_until = [&](std::uint64_t end) {
    while (writes != end) {
      ++writes;
      sync.store(payload{writes, ~writes});
    }
  };
  ready.wait();
  publish_until(write_batch);
  auto const begin = clock_type::now();
  start.count_down();
  // Check for finished readers at burst boundaries, at most once per batch.
  // The cap stops the writer even when a reader keeps retrying.
  auto const batch = std::max(write_batch, writes_per_gap);
  while (writes != write_limit &&
         readers_remaining.load(std::memory_order_relaxed) != 0) {
    auto const batch_end = std::min(writes + batch, write_limit);
    if (gap == 0ns) {
      publish_until(batch_end);
      continue;
    }
    while (writes != batch_end) {
      auto const burst_end = writes + writes_per_gap;
      publish_until(std::min(burst_end, batch_end));
      if (writes == burst_end) {
        // Leave a completed slot stable for the gap. Sleeping would not
        // provide nanosecond-scale pacing.
        auto const deadline = clock_type::now() + gap;
        while (clock_type::now() < deadline) {
        }
      }
    }
  }
  auto const elapsed = clock_type::now() - begin;
  for (auto& reader : readers) {
    reader.join();
  }

  samples total;
  for (auto const& result : results) {
    total.maximum = std::max(total.maximum, result.maximum);
    total.mismatches += result.mismatches;
    for (std::size_t i = 0; i < total.histogram.size(); ++i) {
      total.histogram[i] += result.histogram[i];
    }
  }
  print_stats(gap, writes_per_gap, writes, elapsed, total);
  FOLLY_SAFE_CHECK(
      total.mismatches == 0, "mismatched snapshots: ", total.mismatches);
  auto const final_count = sync.stamp().count();
  FOLLY_SAFE_CHECK(
      final_count == writes,
      "final count: ",
      final_count,
      "; writes: ",
      writes);
}

} // namespace

int main() {
  run_case(0ns, 0);
  for (unsigned exponent = 0; exponent <= max_burst_exponent; ++exponent) {
    auto const writes_per_gap = std::uint64_t{1} << exponent;
    for (auto gap : writer_gaps) {
      run_case(gap, writes_per_gap);
    }
  }
}
