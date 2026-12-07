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

#include <folly/stats/DigestBuilder.h>

#include <chrono>
#include <cstdint>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include <folly/Range.h>
#include <folly/portability/GTest.h>
#include <folly/stats/TDigest.h>

using namespace folly;

template <size_t MergeSize>
class SimpleDigest {
 public:
  explicit SimpleDigest(size_t sz) : sz_(sz) {}

  SimpleDigest merge(Range<const double*> r) const {
    EXPECT_EQ(MergeSize, r.size());
    for (size_t i = 0; i < MergeSize; ++i) {
      EXPECT_GE(MergeSize, r[i]);
    }
    SimpleDigest ret(sz_);
    ret.empty_ = empty_ && r.empty();
    return ret;
  }

  struct MergeWorkingBuffer {};

  void merge(Range<double*> r, MergeWorkingBuffer&) {
    *this = merge(Range<const double*>(r));
  }

  static SimpleDigest merge(Range<const SimpleDigest*> r) {
    EXPECT_EQ(1, r.size());
    return *r.begin();
  }

  int64_t getSize() const { return sz_; }
  bool empty() const { return empty_; }

 private:
  int64_t sz_;
  bool empty_ = true;
};

TEST(DigestBuilder, SingleThreadUnfilledBuffer) {
  DigestBuilder<SimpleDigest<999>> builder(1000, 100);
  for (int i = 0; i < 999; ++i) {
    builder.append(i);
  }
  EXPECT_EQ(100, builder.build().getSize());
}

TEST(DigestBuilder, SingleThreadFilledBuffer) {
  DigestBuilder<SimpleDigest<1000>> builder(1000, 100);
  for (int i = 0; i < 1000; ++i) {
    builder.append(i);
  }
  EXPECT_EQ(100, builder.build().getSize());
}

TEST(DigestBuilder, MultipleThreads) {
  DigestBuilder<SimpleDigest<1000>> builder(1000, 100);
  std::vector<std::thread> threads;
  threads.reserve(10);
  for (int i = 0; i < 10; ++i) {
    threads.emplace_back([i, &builder]() {
      for (int j = 0; j < 100; ++j) {
        builder.append(i * 100 + j);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(100, builder.build().getSize());
}

TEST(DigestBuilder, TDigestRepeatedBuildsConsumeOnlyNewSamples) {
  for (const size_t bufferSize : {8, 1000}) {
    DigestBuilder<TDigest> builder(bufferSize, 37);
    for (int round = 0; round < 4; ++round) {
      const double value = 10.0 + round;
      for (size_t i = 0; i < 2 * bufferSize + 1; ++i) {
        builder.append(value);
      }
      const auto digest = builder.build();
      EXPECT_EQ(2 * bufferSize + 1, digest.count());
      EXPECT_EQ((2 * bufferSize + 1) * value, digest.sum());
      EXPECT_EQ(value, digest.min());
      EXPECT_EQ(value, digest.max());
      EXPECT_EQ(value, digest.estimateQuantile(0.5));
      EXPECT_EQ(37, digest.maxSize());
      EXPECT_TRUE(builder.build().empty());
    }
  }
}

TEST(DigestBuilder, TDigestConcurrentFullBuffersPreserveSamples) {
  DigestBuilder<TDigest> builder(8, 37);
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([i, &builder] {
      for (int j = 0; j < 1000; ++j) {
        builder.append(i + 1);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  const auto digest = builder.build();
  EXPECT_EQ(4000, digest.count());
  EXPECT_EQ(10000, digest.sum());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(4, digest.max());
}

namespace {

std::vector<double> scrambledRange(int64_t n) {
  std::vector<double> values;
  values.reserve(n);
  for (int64_t i = 0; i < n; ++i) {
    values.push_back(static_cast<double>(i * 7919 % n));
  }
  return values;
}

std::vector<std::pair<double, double>> centroidsOf(const TDigest& digest) {
  std::vector<std::pair<double, double>> out;
  for (const auto& c : digest.getCentroids()) {
    out.emplace_back(c.mean(), c.weight());
  }
  return out;
}

} // namespace

TEST(DigestBuilder, TDigestUnsortedFullBuffersKeepExactExtremes) {
  // 8 and 700 take the comparison sort, 701 and 1000 the radix sort.
  for (const size_t bufferSize : {8, 700, 701, 1000}) {
    DigestBuilder<TDigest> builder(bufferSize, 37);
    const int64_t n = 5 * bufferSize + 3;
    for (const double value : scrambledRange(n)) {
      builder.append(value);
    }
    const auto digest = builder.build();
    EXPECT_EQ(n, digest.count()) << "bufferSize=" << bufferSize;
    EXPECT_EQ(n * (n - 1) / 2, digest.sum()) << "bufferSize=" << bufferSize;
    EXPECT_EQ(0, digest.min()) << "bufferSize=" << bufferSize;
    EXPECT_EQ(n - 1, digest.max()) << "bufferSize=" << bufferSize;
    EXPECT_NEAR(n / 2.0, digest.estimateQuantile(0.5), n * 0.05)
        << "bufferSize=" << bufferSize;
  }
}

TEST(DigestBuilder, TDigestEmittedDigestUnaffectedByLaterRounds) {
  for (const size_t bufferSize : {8, 1000}) {
    DigestBuilder<TDigest> builder(bufferSize, 37);
    const auto values = scrambledRange(3 * bufferSize);
    for (const double value : values) {
      builder.append(value);
    }
    const auto first = builder.build();
    const auto firstCentroids = centroidsOf(first);
    const auto firstMedian = first.estimateQuantile(0.5);

    for (int round = 0; round < 3; ++round) {
      for (const double value : values) {
        builder.append(value + 1e6 * (round + 1));
      }
      builder.build();
    }

    EXPECT_EQ(firstCentroids, centroidsOf(first))
        << "bufferSize=" << bufferSize;
    EXPECT_EQ(firstMedian, first.estimateQuantile(0.5))
        << "bufferSize=" << bufferSize;
    EXPECT_EQ(3 * bufferSize, first.count()) << "bufferSize=" << bufferSize;
  }
}
