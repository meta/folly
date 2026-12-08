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

#pragma once

#include <limits>
#include <stdexcept>

#include <glog/logging.h>

#include <folly/ConstexprMath.h>
#include <folly/Conv.h>
#include <folly/lang/Exception.h>

namespace folly {

namespace detail {

template <typename T, typename BucketT>
HistogramBuckets<T, BucketT>::HistogramBuckets(
    ValueType bucketSize,
    ValueType min,
    ValueType max,
    const BucketType& defaultBucket)
    : bucketSize_(bucketSize), min_(min), max_(max) {
  // Negated form: NaN must be rejected, and NaN <= 0.0 is false.
  if (!(bucketSize_ > ValueType(0))) {
    throw_exception<std::invalid_argument>(to<std::string>(
        "HistogramBuckets: bucketSize must be positive: ", bucketSize_));
  }
  // Negated form: NaN must be rejected, and NaN >= max_ is false.
  if (!(min_ < max_)) {
    throw_exception<std::invalid_argument>(to<std::string>(
        "HistogramBuckets: min must be less than max: ", min_, " vs. ", max_));
  }

  // The quotient has to be representable before it can be counted in
  // buckets. For floating point types a tiny bucket size over a wide range
  // runs past what an int64_t holds, and the conversion below is undefined.
  // Note: double(INT64_MAX - 2) rounds up to 2^63, which is itself out of
  // range for int64_t, so require strict inequality against 2^63 and ensure
  // room for the +1 rounding and +2 sentinel buckets.
  constexpr double kTwoTo63 = 9223372036854775808.0; // 0x1p63
  const double quotient = double(max - min) / double(bucketSize);
  if (!(quotient < kTwoTo63)) {
    throw_exception<std::invalid_argument>(to<std::string>(
        "HistogramBuckets: too many buckets between ", min, " and ", max));
  }

  // Deliberately make this a signed type, because we're about
  // to compare it against max-min, which is nominally signed, too.
  int64_t numBuckets = int64_t((max - min) / bucketSize);
  if (numBuckets > std::numeric_limits<int64_t>::max() - 3) {
    throw_exception<std::invalid_argument>(to<std::string>(
        "HistogramBuckets: too many buckets between ", min, " and ", max));
  }
  // Round up if the bucket size does not fit evenly
  if (numBuckets * bucketSize < max - min) {
    ++numBuckets;
  }
  // Add 2 for the extra 'below min' and 'above max' buckets
  numBuckets += 2;
  buckets_.assign(size_t(numBuckets), defaultBucket);
}

template <typename T, typename BucketType>
size_t HistogramBuckets<T, BucketType>::getBucketIdx(ValueType value) const {
  // Negated form: NaN must land in the below-min bucket, and NaN >= min_ is
  // false. Letting it through would convert NaN to an index, which is
  // undefined and can read or write outside the bucket list.
  if (!(value >= min_)) {
    return 0;
  } else if (value >= max_) {
    return buckets_.size() - 1;
  } else {
    // the 1 is the below_min bucket
    return size_t(((value - min_) / bucketSize_) + 1);
  }
}

template <typename T, typename BucketType>
template <typename CountFn>
uint64_t HistogramBuckets<T, BucketType>::computeTotalCount(
    CountFn countFromBucket) const {
  uint64_t count = 0;
  for (size_t n = 0; n < buckets_.size(); ++n) {
    uint64_t bucketCount =
        countFromBucket(const_cast<const BucketType&>(buckets_[n]));
    addHelper(count, bucketCount);
  }
  return count;
}

template <typename T, typename BucketType>
template <typename CountFn>
size_t HistogramBuckets<T, BucketType>::getPercentileBucketIdx(
    double pct, CountFn countFromBucket, double* lowPct, double* highPct)
    const {
  // Negated form: NaN must be rejected, and NaN < 0.0 is false.
  if (!(pct >= 0.0)) {
    throw_exception<std::invalid_argument>(
        to<std::string>("HistogramBuckets: pct must be >= 0.0: ", pct));
  }
  // Negated form: NaN must be rejected, and NaN > 1.0 is false.
  if (!(pct <= 1.0)) {
    throw_exception<std::invalid_argument>(
        to<std::string>("HistogramBuckets: pct must be <= 1.0: ", pct));
  }

  auto numBuckets = buckets_.size();

  // Compute the counts in each bucket
  std::vector<uint64_t> counts(numBuckets);
  uint64_t totalCount = 0;
  for (size_t n = 0; n < numBuckets; ++n) {
    uint64_t bucketCount =
        countFromBucket(const_cast<const BucketType&>(buckets_[n]));
    counts[n] = bucketCount;
    addHelper(totalCount, bucketCount);
  }

  // If there are no elements, just return the lowest bucket.
  // Note that we return bucket 1, which is the first bucket in the
  // histogram range; bucket 0 is for all values below min_.
  if (totalCount == 0) [[unlikely]] {
    // Set lowPct and highPct both to 0.
    // getPercentileEstimate() will recognize this to mean that the histogram
    // is empty.
    if (lowPct) {
      *lowPct = 0.0;
    }
    if (highPct) {
      *highPct = 0.0;
    }
    return 1;
  }

  // Loop through all the buckets, keeping track of each bucket's
  // percentile range: [0,10], [10,17], [17,45], etc.  When we find a range
  // that includes our desired percentile, we return that bucket index.
  double prevPct = 0.0;
  double curPct = 0.0;
  uint64_t curCount = 0;
  size_t idx;
  for (idx = 0; idx < numBuckets; ++idx) {
    if (counts[idx] == 0) {
      // skip empty buckets
      continue;
    }

    prevPct = curPct;
    addHelper(curCount, counts[idx]);
    curPct = static_cast<double>(curCount) / totalCount;
    if (pct <= curPct) {
      // This is the desired bucket
      break;
    }
  }

  if (lowPct) {
    *lowPct = prevPct;
  }
  if (highPct) {
    *highPct = curPct;
  }
  return idx;
}

template <typename T, typename BucketType>
template <typename CountFn, typename AvgFn>
T HistogramBuckets<T, BucketType>::getPercentileEstimate(
    double pct, CountFn countFromBucket, AvgFn avgFromBucket) const {
  // Find the bucket where this percentile falls
  double lowPct;
  double highPct;
  size_t bucketIdx =
      getPercentileBucketIdx(pct, countFromBucket, &lowPct, &highPct);
  if (lowPct == 0.0 && highPct == 0.0) [[unlikely]] {
    // Invalid range -- the buckets must all be empty
    // Return the default value for ValueType.
    return ValueType();
  }
  if (lowPct == highPct) [[unlikely]] {
    // Unlikely to have exact equality,
    // but just return the bucket average in this case.
    // We handle this here to avoid division by 0 below.
    return avgFromBucket(buckets_[bucketIdx]);
  }

  CHECK_GE(pct, lowPct);
  CHECK_LE(pct, highPct);
  CHECK_LT(lowPct, highPct);

  // Compute information about this bucket
  ValueType avg = avgFromBucket(buckets_[bucketIdx]);
  ValueType low;
  ValueType high;
  if (bucketIdx == 0) {
    if (kIsExact && min_ < avg) {
      // This normally shouldn't happen: this bucket only tracks values less
      // than min_. Saturation pins a sum at a global limit while its count
      // keeps growing (or merges combine saturated buckets), so the average
      // can leave the bucket range. Just return the minimum possible value
      // for now.
      LOG(ERROR) << "invalid average value in histogram minimum bucket: " << avg
                 << " > " << min_ << ": possible integer overflow?";
      return getBucketMin(bucketIdx);
    }
    // For the below-min bucket, just assume the lowest value ever seen is
    // twice as far away from min_ as avg.
    high = min_;
    if constexpr (std::integral<ValueType>) {
      // The average can saturate at the most negative value; extrapolate
      // with clamped arithmetic instead of overflowing. Clamp only the
      // final bound so the doubled-distance model holds whenever the bound
      // is representable.
      auto dist = constexpr_sub_overflow_clamped(high, avg);
      low = constexpr_sub_overflow_clamped(avg, dist);
    } else {
      low = high - (2 * (high - avg));
    }
    // Restore low <= avg ordering when a saturated distance pushes the
    // clamped extrapolation above avg.
    if (low > avg) [[unlikely]] {
      low = std::numeric_limits<ValueType>::min();
    }
  } else if (bucketIdx == buckets_.size() - 1) {
    if (kIsExact && avg < max_) {
      // The same defensive case as in the minimum bucket above: saturation
      // can move the average outside the bucket range. Just return the
      // maximum possible value for now.
      LOG(ERROR) << "invalid average value in histogram maximum bucket: " << avg
                 << " < " << max_ << ": possible integer overflow?";
      return getBucketMax(bucketIdx);
    }
    // Similarly for the above-max bucket, assume the highest value ever seen
    // is twice as far away from max_ as avg.
    low = max_;
    if constexpr (std::integral<ValueType>) {
      auto dist = constexpr_sub_overflow_clamped(avg, low);
      high = constexpr_add_overflow_clamped(avg, dist);
    } else {
      high = low + (2 * (avg - low));
    }
    // Restore high >= avg ordering when a saturated distance pushes the
    // clamped extrapolation below avg.
    if (high < avg) [[unlikely]] {
      high = std::numeric_limits<ValueType>::max();
    }
  } else {
    low = getBucketMin(bucketIdx);
    high = getBucketMax(bucketIdx);
    if (kIsExact && (avg < low || avg > high)) {
      // Saturation can move the average outside the bucket range; see the
      // comments above. Return the midpoint between low and high as a best
      // guess, since avg is meaningless.
      LOG(ERROR) << "invalid average value in histogram bucket: " << avg
                 << " not in range [" << low << ", " << high
                 << "]: possible integer overflow?";
      return (low + high) / 2;
    }
  }

  // Since we know the average value in this bucket, we can do slightly better
  // than just assuming the data points in this bucket are uniformly
  // distributed between low and high.
  //
  // Assume that the median value in this bucket is the same as the average
  // value.
  double medianPct = (lowPct + highPct) / 2.0;
  auto lerpEstimate = [](ValueType x0, ValueType x1, double t) {
    if constexpr (std::integral<ValueType>) {
      // Saturated averages can push the ValueType subtraction out of range;
      // interpolate in double space instead, then clamp back into range.
      return pctCastHelper<T>(double(x0) + ((double(x1) - double(x0)) * t));
    } else {
      return T(x0 + ((x1 - x0) * t));
    }
  };
  if (pct < medianPct) {
    // Assume that the data points lower than the median of this bucket
    // are uniformly distributed between low and avg
    double pctThroughSection = (pct - lowPct) / (medianPct - lowPct);
    return lerpEstimate(low, avg, pctThroughSection);
  } else {
    // Assume that the data points greater than the median of this bucket
    // are uniformly distributed between avg and high
    double pctThroughSection = (pct - medianPct) / (highPct - medianPct);
    return lerpEstimate(avg, high, pctThroughSection);
  }
}

} // namespace detail

template <typename T>
std::string Histogram<T>::debugString() const {
  std::string ret = folly::to<std::string>(
      "num buckets: ",
      buckets_.getNumBuckets(),
      ", bucketSize: ",
      buckets_.getBucketSize(),
      ", min: ",
      buckets_.getMin(),
      ", max: ",
      buckets_.getMax(),
      "\n");

  for (size_t i = 0; i < buckets_.getNumBuckets(); ++i) {
    folly::toAppend(
        "  ",
        buckets_.getBucketMin(i),
        ": ",
        buckets_.getByIndex(i).count,
        "\n",
        &ret);
  }

  return ret;
}

template <typename T>
void Histogram<T>::toTSV(std::ostream& out, bool skipEmptyBuckets) const {
  for (size_t i = 0; i < buckets_.getNumBuckets(); ++i) {
    // Do not output empty buckets in order to reduce data file size.
    if (skipEmptyBuckets && getBucketByIndex(i).count == 0) {
      continue;
    }
    const auto& bucket = getBucketByIndex(i);
    out << getBucketMin(i) << '\t' << getBucketMax(i) << '\t' << bucket.count
        << '\t' << bucket.sum << '\n';
  }
}

} // namespace folly
