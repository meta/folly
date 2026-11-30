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

// Lookup throughput of sorted_vector_map / sorted_vector_set.  Each iteration
// is one independent lookup of a pseudo-random key.  Hits look up stored
// keys; misses look up keys that sort between stored keys.

#include <folly/container/sorted_vector_types.h>

#include <cstdint>
#include <random>
#include <string>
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

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
  return 0;
}
