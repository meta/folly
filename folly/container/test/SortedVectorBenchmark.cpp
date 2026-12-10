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
// last rows compare find(key) with find(sorted_vector_branching, key), the
// branching search, on the same maps and access patterns.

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

// Default search vs find(sorted_vector_branching, key), the branching search.
//
// Each pair of rows runs identical lookups on the same map objects: first with
// find(key), which takes the branch-free search for these scalar keys, then
// with find(sorted_vector_branching, key).  The relative column is the speed of
// the branching search: above 100% means it is faster.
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

template <bool kBranching, typename Map, typename Key>
typename Map::const_iterator lookup(const Map& map, const Key& key) {
  if constexpr (kBranching) {
    return map.find(folly::sorted_vector_branching, key);
  } else {
    return map.find(key);
  }
}

template <bool kBranching>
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
    auto it = lookup<kBranching>(m, key);
    return it == m.end() ? 0 : it->second;
  });
}

struct LargeValue {
  uint32_t value = 0; // Always 0; read by the dependent rows.
  std::array<char, 508> payload{};
};
static_assert(sizeof(LargeValue) == 512);

template <bool kBranching, bool kDependent>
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
    auto it = lookup<kBranching>(map, keys[pos]);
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

template <bool kBranching, bool kRandomKey, bool kDependent>
void coldMapLookups(size_t iters, size_t size) {
  folly::BenchmarkSuspender suspender;
  auto const& pool = coldMaps(size);
  suspender.dismiss();
  size_t sum = 0;
  size_t pos = 0;
  for (size_t i = 0; i < iters; ++i) {
    auto const& map = pool.maps[pool.order[pos]];
    auto it = lookup<kBranching>(
        map, kRandomKey ? pool.randomKeys[pos] : pool.sameKey);
    bool const hit = it != map.end();
    // Records are zero, so `next` is 0, but it depends on the result.
    size_t const next = hit ? static_cast<unsigned char>(it->second[0]) : 0;
    sum += hit ? 1 : 0;
    pos = (pos + 1 + (kDependent ? next : 0)) & (kColdLookups - 1);
  }
  folly::doNotOptimizeAway(sum);
}

void hotRandomKeyDefault(size_t iters, size_t size) {
  hotRandomKey<false>(iters, size);
}
void hotRandomKeyBranching(size_t iters, size_t size) {
  hotRandomKey<true>(iters, size);
}
void hotSameKeyDefault(size_t iters, size_t size) {
  hotSameKey<false, false>(iters, size);
}
void hotSameKeyBranching(size_t iters, size_t size) {
  hotSameKey<true, false>(iters, size);
}
void hotSameKeyDependentDefault(size_t iters, size_t size) {
  hotSameKey<false, true>(iters, size);
}
void hotSameKeyDependentBranching(size_t iters, size_t size) {
  hotSameKey<true, true>(iters, size);
}
void coldMapsDefault(size_t iters, size_t size) {
  coldMapLookups<false, false, false>(iters, size);
}
void coldMapsBranching(size_t iters, size_t size) {
  coldMapLookups<true, false, false>(iters, size);
}
void coldMapsDependentDefault(size_t iters, size_t size) {
  coldMapLookups<false, false, true>(iters, size);
}
void coldMapsDependentBranching(size_t iters, size_t size) {
  coldMapLookups<true, false, true>(iters, size);
}
void coldMapsRandomKeyDefault(size_t iters, size_t size) {
  coldMapLookups<false, true, false>(iters, size);
}
void coldMapsRandomKeyBranching(size_t iters, size_t size) {
  coldMapLookups<true, true, false>(iters, size);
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
BENCHMARK_PARAM(hotRandomKeyDefault, 16)
BENCHMARK_RELATIVE_PARAM(hotRandomKeyBranching, 16)
BENCHMARK_PARAM(hotRandomKeyDefault, 2048)
BENCHMARK_RELATIVE_PARAM(hotRandomKeyBranching, 2048)
BENCHMARK_PARAM(hotRandomKeyDefault, 65536)
BENCHMARK_RELATIVE_PARAM(hotRandomKeyBranching, 65536)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(hotSameKeyDefault, 128)
BENCHMARK_RELATIVE_PARAM(hotSameKeyBranching, 128)
BENCHMARK_PARAM(hotSameKeyDefault, 1530)
BENCHMARK_RELATIVE_PARAM(hotSameKeyBranching, 1530)
BENCHMARK_PARAM(hotSameKeyDependentDefault, 1530)
BENCHMARK_RELATIVE_PARAM(hotSameKeyDependentBranching, 1530)
BENCHMARK_DRAW_LINE();
BENCHMARK_PARAM(coldMapsDefault, 79)
BENCHMARK_RELATIVE_PARAM(coldMapsBranching, 79)
BENCHMARK_PARAM(coldMapsDependentDefault, 79)
BENCHMARK_RELATIVE_PARAM(coldMapsDependentBranching, 79)
BENCHMARK_PARAM(coldMapsRandomKeyDefault, 79)
BENCHMARK_RELATIVE_PARAM(coldMapsRandomKeyBranching, 79)

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
  return 0;
}
