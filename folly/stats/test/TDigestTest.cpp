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

#include <folly/stats/TDigest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <random>

#include <folly/portability/GTest.h>

using namespace folly;

/*
 * Tests run at a reasonable speed with these settings, but it is good to
 * occasionally test with kNumRandomRuns = 3000 and kNumSamples = 50000
 */
const int32_t kNumSamples = 3000;
const int32_t kNumRandomRuns = 10;
const int32_t kSeed = 0;

namespace {

// std::default_random_engine and the standard distributions are
// implementation-defined; this draws the same samples on every platform.
class Sampler {
 public:
  explicit Sampler(uint32_t seed) : gen_(seed) {}

  // Open at both ends, for std::log.
  double uniform() { return (gen_() + 0.5) * (1.0 / 4294967296.0); }

  size_t pick(size_t bound) {
    return static_cast<size_t>(uniform() * static_cast<double>(bound));
  }

  double normal(double mean, double stddev) {
    if (hasSpare_) {
      hasSpare_ = false;
      return mean + stddev * spare_;
    }
    double const radius = std::sqrt(-2.0 * std::log(uniform()));
    double const angle = 2.0 * kPi * uniform();
    spare_ = radius * std::sin(angle);
    hasSpare_ = true;
    return mean + stddev * radius * std::cos(angle);
  }

  double lognormal() { return std::exp(normal(0.0, 1.0)); }

 private:
  static constexpr double kPi = 3.14159265358979323846;

  std::mt19937 gen_;
  double spare_ = 0.0;
  bool hasSpare_ = false;
};

} // namespace

TEST(TDigest, Basic) {
  TDigest digest(100);

  std::vector<double> values;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
  }

  digest = digest.merge(values);

  EXPECT_EQ(100, digest.count());
  EXPECT_EQ(5050, digest.sum());
  EXPECT_EQ(50.5, digest.mean());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(100, digest.max());

  EXPECT_EQ(1, digest.estimateQuantile(0.001));
  EXPECT_EQ(2.0 - 0.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(50.375, digest.estimateQuantile(0.5));
  EXPECT_EQ(100.0 - 0.5, digest.estimateQuantile(0.99));
  EXPECT_EQ(100, digest.estimateQuantile(0.999));

  EXPECT_EQ(0.495, digest.estimateCdf(50.0));
  EXPECT_EQ(0.005, digest.estimateCdf(1));
  EXPECT_EQ(0.01, digest.estimateCdf(2.0 - 0.5));
  EXPECT_EQ(0.99, digest.estimateCdf(100.0 - 0.5));
  EXPECT_EQ(0.995, digest.estimateCdf(100));
}

TEST(TDigest, ClearRetainsStorageAndMaxSize) {
  TDigest digest(37);
  TDigest::MergeWorkingBuffer workingBuffer;
  const std::vector<double> values{-8, -1, 0, 3, 9};
  digest.merge(sorted_equivalent, values, workingBuffer);
  const auto* storage = digest.getCentroids().data();
  const auto capacity = digest.getCentroids().capacity();
  ASSERT_GT(capacity, 0);

  digest.clear();
  digest.clear();
  EXPECT_TRUE(digest.empty());
  EXPECT_EQ(0, digest.count());
  EXPECT_EQ(0, digest.sum());
  EXPECT_EQ(0, digest.mean());
  EXPECT_TRUE(std::isnan(digest.min()));
  EXPECT_TRUE(std::isnan(digest.max()));
  EXPECT_EQ(0.0, digest.estimateQuantile(0.5));
  EXPECT_EQ(37, digest.maxSize());
  EXPECT_EQ(storage, digest.getCentroids().data());
  EXPECT_EQ(capacity, digest.getCentroids().capacity());

  for (int round = 0; round < 20; ++round) {
    SCOPED_TRACE(round);
    const std::vector<double> next{100.0 + round, 200.0 + round};
    const auto expected = TDigest(37).merge(next);
    digest.merge(sorted_equivalent, next, workingBuffer);
    EXPECT_EQ(expected.count(), digest.count());
    EXPECT_EQ(expected.sum(), digest.sum());
    EXPECT_EQ(expected.min(), digest.min());
    EXPECT_EQ(expected.max(), digest.max());
    EXPECT_EQ(expected.estimateQuantile(0.5), digest.estimateQuantile(0.5));
    digest.clear();
  }
}

TEST(TDigest, Cdf) {
  TDigest digest(100);
  // Throw on invalid inputs
  EXPECT_ANY_THROW(
      digest.estimateCdf(std::numeric_limits<double>::quiet_NaN()));

  // digest is empty
  EXPECT_TRUE(std::isnan(digest.estimateCdf(1)));

  // Singleton centroids
  digest = digest.merge(std::vector<double>{1, 2, 3});
  EXPECT_EQ(0, digest.estimateCdf(1 - 1e-9)); // Out of bounds
  EXPECT_EQ(0.5 / 3, digest.estimateCdf(1));
  EXPECT_EQ(1.0 / 3, digest.estimateCdf(1 + 1e-9));

  EXPECT_EQ(1 / 3.0, digest.estimateCdf(2 - 1e-9));
  EXPECT_EQ(1.5 / 3.0, digest.estimateCdf(2));
  EXPECT_EQ(2 / 3.0, digest.estimateCdf(2 + 1e-9));

  EXPECT_EQ(2.0 / 3, digest.estimateCdf(3 - 1e-9));
  EXPECT_EQ(2.5 / 3, digest.estimateCdf(3));
  EXPECT_EQ(1.0, digest.estimateCdf(3 + 1e-9)); // Out of bounds

  // Single centroid
  auto digest2 = TDigest(10);
  digest2 = digest2.merge(std::vector<double>{1});
  EXPECT_EQ(0.5, digest2.estimateCdf(1));

  // This is a hypothesical digest with 2 centroids
  // for data points 0, 1, 2, 3, 4, 5
  // This is used to test the behavior of the CDF function at the two tails
  auto centroids = std::vector<TDigest::Centroid>(
      {TDigest::Centroid(1, 3), TDigest::Centroid(4, 3)});
  auto digest3 = TDigest(
      /*centroids*/ centroids,
      /*sum*/ 15,
      /*count*/ 6,
      /*max_val*/ 5,
      /*min_val*/ 0,
      /*maxsize*/ 2);

  // Left tail
  EXPECT_EQ(0.5 / 6, digest3.estimateCdf(0));
  EXPECT_FLOAT_EQ(1.0 / 6, digest3.estimateCdf(0 + 1e-10));
  // Center between min and first centroid
  EXPECT_FLOAT_EQ(1.0 / 6 + (3.0 / 2 - 1) * 0.5 / 6, digest3.estimateCdf(0.5));

  // Right tail
  EXPECT_EQ(5.5 / 6, digest3.estimateCdf(5));
  EXPECT_FLOAT_EQ(5.0 / 6, digest3.estimateCdf(5 - 1e-10));
  // Center between last centroid and max
  EXPECT_FLOAT_EQ(5.0 / 6 - (3.0 / 2 - 1) * 0.5 / 6, digest3.estimateCdf(4.5));
}

TEST(TDigest, Merge) {
  TDigest digest(100);

  std::vector<double> values;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
  }
  digest = digest.merge(values);

  values.clear();
  for (int i = 101; i <= 200; ++i) {
    values.push_back(i);
  }
  digest = digest.merge(values);

  EXPECT_EQ(200, digest.count());
  EXPECT_EQ(20100, digest.sum());
  EXPECT_EQ(100.5, digest.mean());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(200, digest.max());

  EXPECT_EQ(1, digest.estimateQuantile(0.001));
  EXPECT_EQ(4.0 - 1.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(100.25, digest.estimateQuantile(0.5));
  EXPECT_EQ(200.0 - 1.5, digest.estimateQuantile(0.99));
  EXPECT_EQ(200, digest.estimateQuantile(0.999));
}

TEST(TDigest, MergeSmall) {
  TDigest digest(100);

  std::vector<double> values;
  values.push_back(1);

  digest = digest.merge(values);

  EXPECT_EQ(1, digest.count());
  EXPECT_EQ(1, digest.sum());
  EXPECT_EQ(1, digest.mean());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(1, digest.max());

  EXPECT_EQ(1.0, digest.estimateQuantile(0.001));
  EXPECT_EQ(1.0, digest.estimateQuantile(0.01));
  EXPECT_EQ(1.0, digest.estimateQuantile(0.5));
  EXPECT_EQ(1.0, digest.estimateQuantile(0.99));
  EXPECT_EQ(1.0, digest.estimateQuantile(0.999));
}

TEST(TDigest, MergeLarge) {
  TDigest digest(100);

  std::vector<double> values;
  for (int i = 1; i <= 1000; ++i) {
    values.push_back(i);
  }
  digest = digest.merge(values);

  EXPECT_EQ(1000, digest.count());
  EXPECT_EQ(500500, digest.sum());
  EXPECT_EQ(500.5, digest.mean());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(1000, digest.max());

  EXPECT_EQ(1.5, digest.estimateQuantile(0.001));
  EXPECT_EQ(10.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(500.25, digest.estimateQuantile(0.5));
  EXPECT_EQ(990.25, digest.estimateQuantile(0.99));
  EXPECT_EQ(999.5, digest.estimateQuantile(0.999));
}

TEST(TDigest, MergeLargeAsDigests) {
  std::vector<TDigest> digests;
  TDigest digest(100);

  std::vector<double> values;
  for (int i = 1; i <= 1000; ++i) {
    values.push_back(i);
  }
  // Ensure that the values do not monotonically increase across digests.
  std::shuffle(
      values.begin(), values.end(), std::mt19937(std::random_device()()));
  for (int i = 0; i < 10; ++i) {
    std::vector<double> unsorted_values(
        values.begin() + (i * 100), values.begin() + (i + 1) * 100);
    digests.push_back(digest.merge(unsorted_values));
  }

  digest = TDigest::merge(digests);

  EXPECT_EQ(1000, digest.count());
  EXPECT_EQ(500500, digest.sum());
  EXPECT_EQ(500.5, digest.mean());
  EXPECT_EQ(1, digest.min());
  EXPECT_EQ(1000, digest.max());

  EXPECT_EQ(1.5, digest.estimateQuantile(0.001));
  EXPECT_EQ(10.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(990.25, digest.estimateQuantile(0.99));
  EXPECT_EQ(999.5, digest.estimateQuantile(0.999));
}

TEST(TDigest, NegativeValues) {
  std::vector<TDigest> digests;
  TDigest digest(100);

  std::vector<double> values;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
    values.push_back(-i);
  }

  digest = digest.merge(values);

  EXPECT_EQ(200, digest.count());
  EXPECT_EQ(0, digest.sum());
  EXPECT_EQ(0, digest.mean());
  EXPECT_EQ(-100, digest.min());
  EXPECT_EQ(100, digest.max());

  EXPECT_EQ(-100, digest.estimateQuantile(0.0));
  EXPECT_EQ(-100, digest.estimateQuantile(0.001));
  EXPECT_EQ(-98.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(98.5, digest.estimateQuantile(0.99));
  EXPECT_EQ(100, digest.estimateQuantile(0.999));
  EXPECT_EQ(100, digest.estimateQuantile(1.0));
}

TEST(TDigest, NegativeValuesMergeDigests) {
  std::vector<TDigest> digests;
  TDigest digest(100);

  std::vector<double> values;
  std::vector<double> negativeValues;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
    negativeValues.push_back(-i);
  }

  auto digest1 = digest.merge(values);
  auto digest2 = digest.merge(negativeValues);

  std::array<TDigest, 2> a{{digest1, digest2}};

  digest = TDigest::merge(a);

  EXPECT_EQ(200, digest.count());
  EXPECT_EQ(0, digest.sum());
  EXPECT_EQ(0, digest.mean());
  EXPECT_EQ(-100, digest.min());
  EXPECT_EQ(100, digest.max());

  EXPECT_EQ(-100, digest.estimateQuantile(0.0));
  EXPECT_EQ(-100, digest.estimateQuantile(0.001));
  EXPECT_EQ(-98.5, digest.estimateQuantile(0.01));
  EXPECT_EQ(98.5, digest.estimateQuantile(0.99));
  EXPECT_EQ(100, digest.estimateQuantile(0.999));
  EXPECT_EQ(100, digest.estimateQuantile(1.0));
}

TEST(TDigest, ConstructFromCentroids) {
  std::vector<TDigest::Centroid> centroids{};

  TDigest digest(100);
  std::vector<double> values;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
  }
  auto digest1 = digest.merge(values);

  size_t centroid_count = digest1.getCentroids().size();

  TDigest digest2(
      digest1.getCentroids(),
      digest1.sum(),
      digest1.count(),
      digest1.max(),
      digest1.min(),
      100);

  EXPECT_EQ(digest1.sum(), digest2.sum());
  EXPECT_EQ(digest1.count(), digest2.count());
  EXPECT_EQ(digest1.min(), digest2.min());
  EXPECT_EQ(digest1.max(), digest2.max());
  EXPECT_EQ(digest1.getCentroids().size(), digest2.getCentroids().size());

  TDigest digest3(
      digest1.getCentroids(),
      digest1.sum(),
      digest1.count(),
      digest1.max(),
      digest1.min(),
      centroid_count - 1);
  EXPECT_EQ(digest1.sum(), digest3.sum());
  EXPECT_EQ(digest1.count(), digest3.count());
  EXPECT_EQ(digest1.min(), digest3.min());
  EXPECT_EQ(digest1.max(), digest3.max());
  EXPECT_NE(digest1.getCentroids().size(), digest3.getCentroids().size());
}

TEST(TDigest, LargeOutlierTest) {
  folly::TDigest digest(100);

  std::vector<double> values;
  for (double i = 0; i < 19; ++i) {
    values.push_back(i);
  }
  values.push_back(1000000);

  std::sort(values.begin(), values.end());
  digest = digest.merge(values);
  EXPECT_LT(
      (int64_t)digest.estimateQuantile(0.5),
      (int64_t)digest.estimateQuantile(0.90));
}

TEST(TDigest, FloatingPointSortedTest) {
  // When combining centroids, floating point accuracy can lead to us building
  // and unsorted digest if we are not careful. This tests that we are properly
  // sorting the digest.
  double val = 1.4;
  TDigest digest1(100);
  std::vector<double> values1;
  for (int i = 1; i <= 100; ++i) {
    values1.push_back(val);
  }
  digest1 = digest1.merge(values1);

  TDigest digest2(100);
  std::vector<double> values2;
  for (int i = 1; i <= 100; ++i) {
    values2.push_back(val);
  }
  digest2 = digest2.merge(values2);

  std::array<TDigest, 2> a{{digest1, digest2}};
  auto mergeDigest1 = TDigest::merge(a);

  TDigest digest3(100);
  std::vector<double> values3;
  for (int i = 1; i <= 100; ++i) {
    values3.push_back(val);
  }
  digest3 = digest2.merge(values3);
  std::array<TDigest, 2> b{{digest3, mergeDigest1}};
  auto mergeDigest2 = TDigest::merge(b);

  auto centroids = mergeDigest2.getCentroids();
  EXPECT_EQ(std::is_sorted(centroids.begin(), centroids.end()), true);
}

TEST(TDigest, InlineMerge) {
  // Whe ingest the same values on two different instance of a TDigest
  // merging one inline and the other outline, the result should be the same.
  TDigest digest(100);
  TDigest digestInlined(100);
  std::vector<double> values;
  for (int i = 1; i <= 100; ++i) {
    values.push_back(i);
  }

  TDigest::MergeWorkingBuffer workingBuffer;

  digest = digest.merge(sorted_equivalent, values);
  digestInlined.merge(sorted_equivalent, values, workingBuffer);

  EXPECT_EQ(digest.sum(), digestInlined.sum());
  EXPECT_EQ(digest.count(), digestInlined.count());
  EXPECT_EQ(digest.min(), digestInlined.min());
  EXPECT_EQ(digest.max(), digestInlined.max());

  ASSERT_EQ(digest.getCentroids().size(), digestInlined.getCentroids().size());

  for (size_t i = 0; i < digest.getCentroids().size(); ++i) {
    EXPECT_EQ(
        digest.getCentroids()[i].mean(),
        digestInlined.getCentroids()[i].mean());
    EXPECT_EQ(
        digest.getCentroids()[i].weight(),
        digestInlined.getCentroids()[i].weight());
  }
}

class DistributionTest
    : public ::testing::TestWithParam<
          std::tuple<std::pair<bool, size_t>, double, bool>> {};

TEST_P(DistributionTest, ReasonableError) {
  std::pair<bool, size_t> underlyingDistribution;
  bool logarithmic;
  size_t modes;
  double quantile;
  double reasonableError = 0;
  bool digestMerge;

  std::tie(underlyingDistribution, quantile, digestMerge) = GetParam();

  std::tie(logarithmic, modes) = underlyingDistribution;
  if (quantile == 0.001 || quantile == 0.999) {
    reasonableError = 0.001;
  } else if (quantile == 0.01 || quantile == 0.99) {
    reasonableError = 0.01;
  } else if (quantile == 0.25 || quantile == 0.5 || quantile == 0.75) {
    reasonableError = 0.04;
  }

  std::vector<double> errors;

  Sampler sampler(kSeed);
  for (size_t iter = 0; iter < kNumRandomRuns; ++iter) {
    TDigest digest(100);

    std::vector<double> values;

    if (logarithmic) {
      for (size_t i = 0; i < kNumSamples; ++i) {
        auto mode = (size_t)sampler.lognormal() % modes;
        values.push_back(sampler.lognormal() + 100.0 * mode);
      }
    } else {
      for (size_t i = 0; i < kNumSamples; ++i) {
        auto distributionIdx = sampler.pick(modes);
        values.push_back(sampler.normal(100.0 * (distributionIdx + 1), 25));
      }
    }

    std::vector<TDigest> digests;
    for (size_t i = 0; i < kNumSamples / 1000; ++i) {
      folly::Range<const double*> r(values, i * 1000, 1000);
      if (digestMerge) {
        digests.push_back(digest.merge(r));
      } else {
        digest = digest.merge(r);
      }
    }

    std::sort(values.begin(), values.end());

    if (digestMerge) {
      digest = TDigest::merge(digests);
    }

    double est = digest.estimateQuantile(quantile);
    double qx = digest.estimateCdf(est);
    // Seeds 0-7 give a worst case of 0.0051-0.0084, mostly from multimodal
    // medians, which fall in the gap between clusters.
    EXPECT_LE(std::abs(qx - quantile), 0.01);
    auto it = std::lower_bound(values.begin(), values.end(), est);
    int32_t actualRank = std::distance(values.begin(), it);
    double actualQuantile = ((double)actualRank) / kNumSamples;
    errors.push_back(actualQuantile - quantile);
  }

  double sum = 0.0;

  for (auto error : errors) {
    sum += error;
  }

  double mean = sum / kNumRandomRuns;

  double numerator = 0.0;
  for (auto error : errors) {
    numerator += pow(error - mean, 2);
  }

  double stddev = std::sqrt(numerator / (kNumRandomRuns - 1));

  EXPECT_GE(reasonableError, stddev);
}

INSTANTIATE_TEST_SUITE_P(
    ReasonableErrors,
    DistributionTest,
    ::testing::Combine(
        ::testing::Values(
            std::make_pair(true, 1),
            std::make_pair(true, 3),
            std::make_pair(false, 1),
            std::make_pair(false, 10)),
        ::testing::Values(0.001, 0.01, 0.25, 0.50, 0.75, 0.99, 0.999),
        ::testing::Bool()));

TEST(TDigest, MergeWithNaNValuesDoesNotCorruptMemory) {
  const double qnan = std::numeric_limits<double>::quiet_NaN();
  // Small batch (<= kRadixSortThreshold = 700) hits stack std::sort(in, in +
  // n). Interleaving NaNs with descending finite values violates strict weak
  // ordering and drives libstdc++ __unguarded_linear_insert out of bounds.
  std::vector<double> smallVals;
  smallVals.reserve(200);
  for (int i = 0; i < 100; ++i) {
    smallVals.push_back(double(100 - i));
    smallVals.push_back(qnan);
  }
  TDigest dSmall = TDigest(100).merge(smallVals);
  EXPECT_EQ(dSmall.count(), 100.0);
  EXPECT_EQ(dSmall.min(), 1.0);
  EXPECT_EQ(dSmall.max(), 100.0);

  // Large batch (> 700) hits double_radix_sort_rec -> std::sort on <256
  // buckets.
  std::vector<double> largeVals;
  largeVals.reserve(1000);
  for (int i = 0; i < 800; ++i) {
    largeVals.push_back(double(800 - i));
  }
  for (int i = 0; i < 200; ++i) {
    largeVals.push_back(qnan);
  }
  TDigest dLarge = TDigest(100).merge(largeVals);
  EXPECT_EQ(dLarge.count(), 800.0);
  EXPECT_EQ(dLarge.min(), 1.0);
  EXPECT_EQ(dLarge.max(), 800.0);
}
