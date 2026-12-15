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

// Lookup throughput of sorted_vector_map / sorted_vector_set.  In the first
// rows each iteration is one independent lookup of a pseudo-random key.  Hits
// look up stored keys; misses look up keys that sort between stored keys.  The
// last rows compare the untagged, branch_full, and branch_free searches
// on the same maps and access patterns.

#include <folly/container/sorted_vector_types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <folly/Benchmark.h>
#include <folly/Conv.h>
#include <folly/init/Init.h>

namespace {

constexpr size_t kLookups = 4096;

std::vector<size_t> lookupIndices(size_t size) {
  std::mt19937_64 rng(42);
  std::vector<size_t> indices(kLookups);
  for (auto& index : indices) {
    index = rng() % size;
  }
  return indices;
}

uint32_t intKey(size_t i, bool hit) {
  return static_cast<uint32_t>(2 * i + (hit ? 0 : 1));
}

std::string stringKey(size_t i, bool hit) {
  auto digits = folly::to<std::string>(2 * i + (hit ? 0 : 1));
  return "key_" + std::string(10 - digits.size(), '0') + digits;
}

template <typename Key, typename MakeKey>
std::vector<Key> lookupKeys(size_t size, bool hit, MakeKey makeKey) {
  std::vector<Key> keys;
  keys.reserve(kLookups);
  for (auto index : lookupIndices(size)) {
    keys.push_back(makeKey(index, hit));
  }
  return keys;
}

template <typename Container, typename Lookup>
void runLookups(
    size_t iters,
    const Container& container,
    const std::vector<typename Container::key_type>& keys,
    Lookup lookup) {
  size_t sum = 0;
  for (size_t i = 0; i < iters; ++i) {
    sum += lookup(container, keys[i % kLookups]);
  }
  folly::doNotOptimizeAway(sum);
}

template <typename Key, typename MakeKey>
void mapFind(size_t iters, size_t size, bool hit, MakeKey makeKey) {
  folly::BenchmarkSuspender suspender;
  folly::sorted_vector_map<Key, uint32_t> map;
  map.reserve(size);
  for (size_t i = 0; i < size; ++i) {
    map.emplace_hint(map.end(), makeKey(i, true), static_cast<uint32_t>(i));
  }
  auto const keys = lookupKeys<Key>(size, hit, makeKey);
  suspender.dismiss();
  runLookups(iters, map, keys, [](const auto& m, const Key& key) {
    auto it = m.find(key);
    return it == m.end() ? 0 : it->second;
  });
}

template <typename Lookup>
void setLookup(size_t iters, size_t size, bool hit, Lookup lookup) {
  folly::BenchmarkSuspender suspender;
  folly::sorted_vector_set<uint32_t> set;
  set.reserve(size);
  for (size_t i = 0; i < size; ++i) {
    set.insert(set.end(), intKey(i, true));
  }
  auto const keys = lookupKeys<uint32_t>(size, hit, intKey);
  suspender.dismiss();
  runLookups(iters, set, keys, lookup);
}

void setLowerBound(size_t iters, size_t size) {
  setLookup(iters, size, false, [](const auto& s, uint32_t key) {
    return static_cast<size_t>(s.lower_bound(key) - s.begin());
  });
}

void setEqualRange(size_t iters, size_t size) {
  setLookup(iters, size, true, [](const auto& s, uint32_t key) {
    auto const range = s.equal_range(key);
    return static_cast<size_t>(
        (range.first - s.begin()) + (range.second - s.begin()));
  });
}

void mapFindIntHit(size_t iters, size_t size) {
  mapFind<uint32_t>(iters, size, true, intKey);
}
void mapFindIntMiss(size_t iters, size_t size) {
  mapFind<uint32_t>(iters, size, false, intKey);
}
void mapFindStringHit(size_t iters, size_t size) {
  mapFind<std::string>(iters, size, true, stringKey);
}
void mapFindStringMiss(size_t iters, size_t size) {
  mapFind<std::string>(iters, size, false, stringKey);
}

// `find(key)` is the standard-library baseline. The tagged rows use the same
// maps and lookup sequence. Above 100% in the relative column means faster
// than the untagged search. Check the emitted probe decisions before comparing
// tagged rows; on unsupported targets the tags use the standard algorithms.
//
// - hotRandomKey: one map in cache, uniformly random keys.
// - hotSameKey: one map in cache with 512-byte values, looked up with the same
//   key every time, like a per-model settings table read once per item.
// - coldMaps: millions of small per-object maps with 20-byte entries, one
//   lookup per map in random order, with the same key in every map, like a
//   per-item map read for one id.  The key sits at about the same index in
//   every map.  The lines these lookups read add up to about 1 GiB, more than
//   any L3 cache, so each map has left the L3 cache when it is looked up.
// - coldMapsRandomKey: the same maps with uniformly random keys.
// - Dependent rows make each lookup's address depend on the previous result,
//   so they measure latency rather than throughput.
//
// Run with --bm_slice_usec=200000 (or --bm_mode=adaptive --bm_max_secs=20) so
// that each trial averages many lookups.

enum class LookupMode { Std, BranchFull, BranchFree };

template <LookupMode Mode, typename Map, typename Key>
typename Map::const_iterator lookup(const Map& map, const Key& key) {
  if constexpr (Mode == LookupMode::BranchFree) {
    return map.find(folly::sorted_vector_branch_free, key);
  } else if constexpr (Mode == LookupMode::BranchFull) {
    return map.find(folly::sorted_vector_branch_full, key);
  } else {
    return map.find(key);
  }
}

template <LookupMode Mode>
void hotRandomKey(size_t iters, size_t size) {
  folly::BenchmarkSuspender suspender;
  folly::sorted_vector_map<uint32_t, uint32_t> map;
  map.reserve(size);
  for (size_t i = 0; i < size; ++i) {
    map.emplace_hint(map.end(), intKey(i, true), static_cast<uint32_t>(i));
  }
  auto const keys = lookupKeys<uint32_t>(size, true, intKey);
  suspender.dismiss();
  runLookups(iters, map, keys, [](const auto& m, uint32_t key) {
    auto it = lookup<Mode>(m, key);
    return it == m.end() ? 0 : it->second;
  });
}

struct LargeValue {
  uint32_t value = 0; // Always 0; read by the dependent rows.
  std::array<char, 508> payload{};
};
static_assert(sizeof(LargeValue) == 512);

template <LookupMode Mode, bool kDependent>
void hotSameKey(size_t iters, size_t size) {
  folly::BenchmarkSuspender suspender;
  folly::sorted_vector_map<uint32_t, LargeValue> map;
  map.reserve(size);
  for (size_t i = 0; i < size; ++i) {
    map.emplace_hint(map.end(), intKey(i, true), LargeValue{});
  }
  // The same stored key in every slot; the dependent rows pick the slot from
  // the previous result.
  std::vector<uint32_t> const keys(kLookups, intKey(size / 3, true));
  suspender.dismiss();
  size_t sum = 0;
  size_t pos = 0;
  for (size_t i = 0; i < iters; ++i) {
    auto it = lookup<Mode>(map, keys[pos]);
    size_t const value = it == map.end() ? 0 : it->second.value;
    sum += value + 1;
    pos = (pos + 1 + (kDependent ? value : 0)) % kLookups;
  }
  folly::doNotOptimizeAway(sum);
}

// A map from a 32-bit id to a 16-byte record has 20-byte entries.
using Record = std::array<char, 16>;
static_assert(sizeof(std::pair<int32_t, Record>) == 20);

// A lookup reads only the lines on its search path, about bit_width(size) - 2
// of them, so the pool holds enough maps for those lines to total 1 GiB, more
// than any L3 cache.  At 79 entries that is 3.4M maps and 5.3 GB of entries.
// The lookup order is long enough to visit almost every map before it repeats.
constexpr size_t kColdReadBytes = size_t{1} << 30;
constexpr size_t kColdLookups = size_t{1} << 23;

struct ColdMaps {
  std::vector<folly::sorted_vector_map<int32_t, Record>> maps;
  std::vector<uint32_t> order; // The map of each lookup, in random order.
  std::vector<int32_t> randomKeys; // The key of each random-key lookup.
  int32_t sameKey = 0;
};

// Each map holds each key of a universe of 2 * size keys with probability
// 1/2, so maps average `size` entries and a given key sits at about the same
// index in every map.  Pools are built on first use and kept, so both rows of
// a pair read the same memory.
const ColdMaps& coldMaps(size_t size) {
  static std::vector<std::pair<size_t, std::unique_ptr<ColdMaps>>> pools;
  for (auto const& [poolSize, pool] : pools) {
    if (poolSize == size) {
      return *pool;
    }
  }
  auto const universe = static_cast<int32_t>(2 * size);
  size_t const linesPerLookup = std::max<size_t>(std::bit_width(size), 3) - 2;
  size_t const numMaps = kColdReadBytes / (linesPerLookup * 64);
  std::mt19937_64 rng(42);
  auto pool = std::make_unique<ColdMaps>();
  pool->maps.resize(numMaps);
  std::vector<int32_t> mapKeys;
  for (auto& map : pool->maps) {
    mapKeys.clear();
    for (int32_t key = 0; key < universe; ++key) {
      if ((rng() & 1) != 0) {
        mapKeys.push_back(key);
      }
    }
    map.reserve(mapKeys.size());
    for (auto key : mapKeys) {
      map.emplace_hint(map.end(), key, Record{});
    }
  }
  pool->order.resize(kColdLookups);
  for (auto& index : pool->order) {
    index = static_cast<uint32_t>(rng() % numMaps);
  }
  pool->randomKeys.resize(kColdLookups);
  for (auto& key : pool->randomKeys) {
    key = static_cast<int32_t>(rng() % static_cast<uint64_t>(universe));
  }
  // Three eighths of the way through the universe, so its index in each map
  // stays clear of the first probes.
  pool->sameKey = universe * 3 / 8;
  pools.emplace_back(size, std::move(pool));
  return *pools.back().second;
}

template <LookupMode Mode, bool kRandomKey, bool kDependent>
void coldMapLookups(size_t iters, size_t size) {
  folly::BenchmarkSuspender suspender;
  auto const& pool = coldMaps(size);
  suspender.dismiss();
  size_t sum = 0;
  size_t pos = 0;
  for (size_t i = 0; i < iters; ++i) {
    auto const& map = pool.maps[pool.order[pos]];
    auto it =
        lookup<Mode>(map, kRandomKey ? pool.randomKeys[pos] : pool.sameKey);
    bool const hit = it != map.end();
    // Records are zero, so `next` is 0, but it depends on the result.
    size_t const next = hit ? static_cast<unsigned char>(it->second[0]) : 0;
    sum += hit ? 1 : 0;
    pos = (pos + 1 + (kDependent ? next : 0)) & (kColdLookups - 1);
  }
  folly::doNotOptimizeAway(sum);
}

void hot_random_key_std_bench(size_t iters, size_t size) {
  hotRandomKey<LookupMode::Std>(iters, size);
}
void hot_random_key_branch_full_bench(size_t iters, size_t size) {
  hotRandomKey<LookupMode::BranchFull>(iters, size);
}
void hot_random_key_branch_free_bench(size_t iters, size_t size) {
  hotRandomKey<LookupMode::BranchFree>(iters, size);
}
void hot_same_key_std_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::Std, false>(iters, size);
}
void hot_same_key_branch_full_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::BranchFull, false>(iters, size);
}
void hot_same_key_branch_free_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::BranchFree, false>(iters, size);
}
void hot_same_key_dependent_std_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::Std, true>(iters, size);
}
void hot_same_key_dependent_branch_full_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::BranchFull, true>(iters, size);
}
void hot_same_key_dependent_branch_free_bench(size_t iters, size_t size) {
  hotSameKey<LookupMode::BranchFree, true>(iters, size);
}
void cold_maps_std_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::Std, false, false>(iters, size);
}
void cold_maps_branch_full_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFull, false, false>(iters, size);
}
void cold_maps_branch_free_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFree, false, false>(iters, size);
}
void cold_maps_dependent_std_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::Std, false, true>(iters, size);
}
void cold_maps_dependent_branch_full_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFull, false, true>(iters, size);
}
void cold_maps_dependent_branch_free_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFree, false, true>(iters, size);
}
void cold_maps_random_key_std_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::Std, true, false>(iters, size);
}
void cold_maps_random_key_branch_full_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFull, true, false>(iters, size);
}
void cold_maps_random_key_branch_free_bench(size_t iters, size_t size) {
  coldMapLookups<LookupMode::BranchFree, true, false>(iters, size);
}

// Timed for both search policies with identical maps, key order and results.
struct LookupStep {
  uint32_t map_index;
  int32_t key;
  uint32_t expected;
};

template <LookupMode Mode, bool kDependent, typename GetMap>
FOLLY_NOINLINE void run_lookup_trace(
    size_t iters, const std::vector<LookupStep>& steps, GetMap get_map) {
  size_t sum = 0;
  size_t pos = 0;
  for (size_t i = 0; i < iters; ++i) {
    auto const& step = steps[pos];
    auto const& map = get_map(step.map_index);
    auto const it = lookup<Mode>(map, step.key);
    uint32_t const value = it == map.end() ? 0 : it->second.value;
    sum += value;
    if constexpr (kDependent) {
      // Keep the same order, but make the next address depend on the result.
      pos += value ^ step.expected;
    }
    pos = (pos + 1) & (steps.size() - 1);
  }
  folly::doNotOptimizeAway(sum);
}

template <LookupMode Mode, typename GetMap>
void lookup_trace_bench(
    size_t iters,
    const std::vector<LookupStep>& steps,
    GetMap get_map,
    bool dependent,
    folly::BenchmarkSuspender& suspender) {
  if (dependent) {
    suspender.dismissing([&] {
      run_lookup_trace<Mode, true>(iters, steps, get_map);
    });
  } else {
    suspender.dismissing([&] {
      run_lookup_trace<Mode, false>(iters, steps, get_map);
    });
  }
}

constexpr size_t kRequestLookups = 32;
constexpr uint32_t kSettingsSize = 1530;
enum class HotTrace {
  Fixed,
  RequestIds,
  RequestIdsShuffled,
  Window,
  WindowShuffled,
  Uniform
};

std::vector<LookupStep> make_hot_trace(HotTrace trace) {
  std::mt19937_64 rng(42);
  std::vector<LookupStep> steps;
  steps.reserve(kLookups);
  std::array<uint32_t, 4> request_ids{};
  uint32_t window_start = 0;
  constexpr uint32_t window_size = kSettingsSize / 16;
  for (size_t i = 0; i < kLookups; ++i) {
    uint32_t rank = kSettingsSize / 3;
    bool const hit = trace == HotTrace::Fixed || rng() % 4 != 0;
    switch (trace) {
      case HotTrace::Fixed:
        break;
      case HotTrace::RequestIds:
      case HotTrace::RequestIdsShuffled:
        if (i % kRequestLookups == 0) {
          for (auto& id : request_ids) {
            id = static_cast<uint32_t>(rng() % kSettingsSize);
          }
        }
        rank = request_ids[i % request_ids.size()];
        break;
      case HotTrace::Window:
      case HotTrace::WindowShuffled:
        if (i % kRequestLookups == 0) {
          window_start =
              static_cast<uint32_t>(rng() % (kSettingsSize - window_size + 1));
        }
        rank = window_start + static_cast<uint32_t>(rng() % window_size);
        break;
      case HotTrace::Uniform:
        rank = static_cast<uint32_t>(rng() % kSettingsSize);
        break;
    }
    steps.push_back(
        {0, static_cast<int32_t>(intKey(rank, hit)), hit ? rank + 1 : 0});
  }
  if (trace == HotTrace::RequestIdsShuffled ||
      trace == HotTrace::WindowShuffled) {
    std::shuffle(steps.begin(), steps.end(), rng);
  }
  return steps;
}

using SettingsMap = folly::sorted_vector_map<int32_t, LargeValue>;

const SettingsMap& settings_map() {
  static const auto map = [] {
    SettingsMap map;
    map.reserve(kSettingsSize);
    for (uint32_t rank = 0; rank < kSettingsSize; ++rank) {
      map.emplace_hint(
          map.end(),
          static_cast<int32_t>(intKey(rank, true)),
          LargeValue{rank + 1});
    }
    return map;
  }();
  return map;
}

template <LookupMode Mode>
void hot_trace_bench(size_t iters, HotTrace trace, bool dependent) {
  folly::BenchmarkSuspender suspender;
  auto const& map = settings_map();
  auto const steps = make_hot_trace(trace);
  lookup_trace_bench<Mode>(
      iters,
      steps,
      [&](uint32_t) -> const SettingsMap& { return map; },
      dependent,
      suspender);
}

struct TraceRecord {
  uint32_t value;
  std::array<char, 12> payload{};
};
using TraceMap = folly::sorted_vector_map<int32_t, TraceRecord>;
static_assert(sizeof(TraceMap::value_type) == 20);

struct MapTracePool {
  std::vector<TraceMap> maps;
  std::vector<LookupStep> narrow;
  std::vector<LookupStep> varied;
  std::vector<LookupStep> uniform;
};

MapTracePool make_map_trace_pool(size_t map_count) {
  constexpr int32_t size = 79;
  std::mt19937_64 rng(42);
  MapTracePool pool;
  pool.maps.resize(map_count);
  std::vector<int32_t> shifts(map_count);
  std::vector<uint32_t> order(map_count);
  for (size_t i = 0; i < map_count; ++i) {
    order[i] = static_cast<uint32_t>(i);
    shifts[i] = 8 + static_cast<int32_t>(rng() % (size - 16));
    auto& map = pool.maps[i];
    map.reserve(size);
    for (int32_t rank = 0; rank < size; ++rank) {
      map.emplace_hint(
          map.end(),
          2 * (rank - shifts[i]),
          TraceRecord{static_cast<uint32_t>(rank + 1)});
    }
  }
  std::shuffle(order.begin(), order.end(), rng);

  size_t const steps = std::bit_ceil(std::max(map_count, kLookups));
  pool.narrow.reserve(steps);
  pool.varied.reserve(steps);
  pool.uniform.reserve(steps);
  int32_t request_id = 0;
  for (size_t i = 0; i < steps; ++i) {
    if (i % kRequestLookups == 0) {
      request_id = static_cast<int32_t>(rng() % 5) - 2;
    }
    uint32_t const index = order[i % map_count];
    int32_t const id = request_id + static_cast<int32_t>(i % 2);
    bool const hit = rng() % 4 != 0;
    auto const step = [&](int32_t rank) {
      return LookupStep{
          index,
          2 * (rank - shifts[index]) + (hit ? 0 : 1),
          hit ? static_cast<uint32_t>(rank + 1) : 0};
    };
    // Same map order and hits/misses. Translate the narrow probes to hold
    // ranks steady; use literal request IDs for the varied-rank probes.
    pool.narrow.push_back(step(size / 3 + id));
    pool.varied.push_back(step(shifts[index] + id));
    pool.uniform.push_back(step(static_cast<int32_t>(rng() % size)));
  }
  return pool;
}

const MapTracePool& map_trace_pool(size_t map_count) {
  static std::vector<std::pair<size_t, std::unique_ptr<MapTracePool>>> pools;
  for (auto const& [count, pool] : pools) {
    if (count == map_count) {
      return *pool;
    }
  }
  auto pool = std::make_unique<MapTracePool>(make_map_trace_pool(map_count));
  return *pools.emplace_back(map_count, std::move(pool)).second;
}

template <LookupMode Mode>
void pool_trace_bench(
    size_t iters,
    size_t map_count,
    std::vector<LookupStep> MapTracePool::* trace,
    bool dependent) {
  folly::BenchmarkSuspender suspender;
  auto const& pool = map_trace_pool(map_count);
  lookup_trace_bench<Mode>(
      iters,
      pool.*trace,
      [&](uint32_t index) -> const TraceMap& { return pool.maps[index]; },
      dependent,
      suspender);
}

void hot_trace_std_bench(size_t iters, HotTrace trace, bool dependent) {
  hot_trace_bench<LookupMode::Std>(iters, trace, dependent);
}
void hot_trace_branch_full_bench(size_t iters, HotTrace trace, bool dependent) {
  hot_trace_bench<LookupMode::BranchFull>(iters, trace, dependent);
}
void hot_trace_branch_free_bench(size_t iters, HotTrace trace, bool dependent) {
  hot_trace_bench<LookupMode::BranchFree>(iters, trace, dependent);
}
void pool_trace_std_bench(
    size_t iters,
    size_t count,
    std::vector<LookupStep> MapTracePool::* trace,
    bool dependent) {
  pool_trace_bench<LookupMode::Std>(iters, count, trace, dependent);
}
void pool_trace_branch_full_bench(
    size_t iters,
    size_t count,
    std::vector<LookupStep> MapTracePool::* trace,
    bool dependent) {
  pool_trace_bench<LookupMode::BranchFull>(iters, count, trace, dependent);
}
void pool_trace_branch_free_bench(
    size_t iters,
    size_t count,
    std::vector<LookupStep> MapTracePool::* trace,
    bool dependent) {
  pool_trace_bench<LookupMode::BranchFree>(iters, count, trace, dependent);
}

} // namespace

BENCHMARK_PARAM(mapFindIntHit, 15)
BENCHMARK_PARAM(mapFindIntHit, 16)
BENCHMARK_PARAM(mapFindIntHit, 255)
BENCHMARK_PARAM(mapFindIntHit, 256)
BENCHMARK_PARAM(mapFindIntHit, 4095)
BENCHMARK_PARAM(mapFindIntHit, 4096)
BENCHMARK_PARAM(mapFindIntHit, 65536)
BENCHMARK_PARAM(mapFindIntHit, 1048576)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(mapFindIntMiss, 15)
BENCHMARK_PARAM(mapFindIntMiss, 16)
BENCHMARK_PARAM(mapFindIntMiss, 255)
BENCHMARK_PARAM(mapFindIntMiss, 256)
BENCHMARK_PARAM(mapFindIntMiss, 4095)
BENCHMARK_PARAM(mapFindIntMiss, 4096)
BENCHMARK_PARAM(mapFindIntMiss, 65536)
BENCHMARK_PARAM(mapFindIntMiss, 1048576)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(mapFindStringHit, 16)
BENCHMARK_PARAM(mapFindStringHit, 256)
BENCHMARK_PARAM(mapFindStringHit, 4096)
BENCHMARK_PARAM(mapFindStringHit, 65536)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(mapFindStringMiss, 16)
BENCHMARK_PARAM(mapFindStringMiss, 256)
BENCHMARK_PARAM(mapFindStringMiss, 4096)
BENCHMARK_PARAM(mapFindStringMiss, 65536)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(setLowerBound, 15)
BENCHMARK_PARAM(setLowerBound, 16)
BENCHMARK_PARAM(setLowerBound, 255)
BENCHMARK_PARAM(setLowerBound, 256)
BENCHMARK_PARAM(setLowerBound, 4095)
BENCHMARK_PARAM(setLowerBound, 4096)
BENCHMARK_PARAM(setLowerBound, 65536)
BENCHMARK_PARAM(setLowerBound, 1048576)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(setEqualRange, 15)
BENCHMARK_PARAM(setEqualRange, 16)
BENCHMARK_PARAM(setEqualRange, 255)
BENCHMARK_PARAM(setEqualRange, 256)
BENCHMARK_PARAM(setEqualRange, 4095)
BENCHMARK_PARAM(setEqualRange, 4096)
BENCHMARK_PARAM(setEqualRange, 65536)
BENCHMARK_PARAM(setEqualRange, 1048576)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(hot_random_key_std_bench, 16)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_full_bench, 16)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_free_bench, 16)
BENCHMARK_PARAM(hot_random_key_std_bench, 2048)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_full_bench, 2048)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_free_bench, 2048)
BENCHMARK_PARAM(hot_random_key_std_bench, 65536)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_full_bench, 65536)
BENCHMARK_RELATIVE_PARAM(hot_random_key_branch_free_bench, 65536)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(hot_same_key_std_bench, 128)
BENCHMARK_RELATIVE_PARAM(hot_same_key_branch_full_bench, 128)
BENCHMARK_RELATIVE_PARAM(hot_same_key_branch_free_bench, 128)
BENCHMARK_PARAM(hot_same_key_std_bench, 1530)
BENCHMARK_RELATIVE_PARAM(hot_same_key_branch_full_bench, 1530)
BENCHMARK_RELATIVE_PARAM(hot_same_key_branch_free_bench, 1530)
BENCHMARK_PARAM(hot_same_key_dependent_std_bench, 1530)
BENCHMARK_RELATIVE_PARAM(hot_same_key_dependent_branch_full_bench, 1530)
BENCHMARK_RELATIVE_PARAM(hot_same_key_dependent_branch_free_bench, 1530)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(cold_maps_std_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_branch_full_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_branch_free_bench, 79)
BENCHMARK_PARAM(cold_maps_dependent_std_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_dependent_branch_full_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_dependent_branch_free_bench, 79)
BENCHMARK_PARAM(cold_maps_random_key_std_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_random_key_branch_full_bench, 79)
BENCHMARK_RELATIVE_PARAM(cold_maps_random_key_branch_free_bench, 79)

#define SORTED_VECTOR_TRACE_CASE(family, label, ...)                    \
  BENCHMARK_NAMED_PARAM(family##_std_bench, label, __VA_ARGS__, false)  \
  BENCHMARK_RELATIVE_NAMED_PARAM(                                       \
      family##_branch_full_bench, label, __VA_ARGS__, false)            \
  BENCHMARK_RELATIVE_NAMED_PARAM(                                       \
      family##_branch_free_bench, label, __VA_ARGS__, false)            \
  BENCHMARK_NAMED_PARAM(                                                \
      family##_std_bench, label##_dependent, __VA_ARGS__, true)         \
  BENCHMARK_RELATIVE_NAMED_PARAM(                                       \
      family##_branch_full_bench, label##_dependent, __VA_ARGS__, true) \
  BENCHMARK_RELATIVE_NAMED_PARAM(                                       \
      family##_branch_free_bench, label##_dependent, __VA_ARGS__, true)

// Synthetic settings table: 1,530 entries with 512-byte values. The shuffled
// cases change order only; all but the fixed-key control mix hits and misses.
BENCHMARK_DRAW_LINE();
SORTED_VECTOR_TRACE_CASE(hot_trace, fixed, HotTrace::Fixed)
SORTED_VECTOR_TRACE_CASE(hot_trace, request_ids, HotTrace::RequestIds)
SORTED_VECTOR_TRACE_CASE(
    hot_trace, request_ids_shuffled, HotTrace::RequestIdsShuffled)
SORTED_VECTOR_TRACE_CASE(hot_trace, window, HotTrace::Window)
SORTED_VECTOR_TRACE_CASE(hot_trace, window_shuffled, HotTrace::WindowShuffled)
SORTED_VECTOR_TRACE_CASE(hot_trace, uniform, HotTrace::Uniform)

// Synthetic per-object maps: 79 20-byte entries per map, about 0.2 MiB,
// 12 MiB and 1.5 GiB of entries. Actual cache residency is machine-dependent.
BENCHMARK_DRAW_LINE();
SORTED_VECTOR_TRACE_CASE(pool_trace, narrow_128, 128, &MapTracePool::narrow)
SORTED_VECTOR_TRACE_CASE(pool_trace, varied_128, 128, &MapTracePool::varied)
SORTED_VECTOR_TRACE_CASE(pool_trace, uniform_128, 128, &MapTracePool::uniform)
SORTED_VECTOR_TRACE_CASE(pool_trace, narrow_8192, 8192, &MapTracePool::narrow)
SORTED_VECTOR_TRACE_CASE(pool_trace, varied_8192, 8192, &MapTracePool::varied)
SORTED_VECTOR_TRACE_CASE(pool_trace, uniform_8192, 8192, &MapTracePool::uniform)
SORTED_VECTOR_TRACE_CASE(
    pool_trace, narrow_1m, size_t{1} << 20, &MapTracePool::narrow)
SORTED_VECTOR_TRACE_CASE(
    pool_trace, varied_1m, size_t{1} << 20, &MapTracePool::varied)
SORTED_VECTOR_TRACE_CASE(
    pool_trace, uniform_1m, size_t{1} << 20, &MapTracePool::uniform)

#undef SORTED_VECTOR_TRACE_CASE

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
  return 0;
}
