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

#include <chrono>
#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>

#include <folly/ConstexprMath.h>

namespace folly {
namespace detail {

/*
 * Helper function to compute the average, given a specified input type and
 * return type.
 */

// If the input is long double, divide using long double to avoid losing
// precision.
//
// If the ReturnType is integral, the result might be clamped to avoid overflow.
template <typename ReturnType>
ReturnType avgHelper(long double sum, uint64_t count) {
  if (count == 0) {
    return ReturnType(0);
  }
  const long double countf = count;
  if constexpr (std::integral<ReturnType>) {
    return constexpr_clamp_cast<ReturnType>(sum / countf);
  }
  return static_cast<ReturnType>(sum / countf);
}

// In all other cases divide using double precision.
// This should be relatively fast, and accurate enough for most use cases.
//
// If the ReturnType is integral, the result might be clamped to avoid overflow.
template <typename ReturnType, typename ValueType>
  requires(!std::same_as<ValueType, long double>)
ReturnType avgHelper(ValueType sum, uint64_t count) {
  if (count == 0) {
    return ReturnType(0);
  }
  const double sumf = double(sum);
  const double countf = double(count);
  if constexpr (std::integral<ReturnType>) {
    return constexpr_clamp_cast<ReturnType>(sumf / countf);
  }
  return static_cast<ReturnType>(sumf / countf);
}

// Helpers to add bucket counts and values without
// ever causing undefined behavior
//
// For non-integral vlaues everyhing is easy
template <typename ValueType>
  requires(!std::integral<ValueType>)
void addHelper(ValueType& a, const ValueType& b) {
  a += b;
}

template <typename ValueType>
  requires(!std::integral<ValueType>)
void subtractHelper(ValueType& a, const ValueType& b) {
  a -= b;
}

// For integral values we use folly/ConstexprMath.h to make
// the math safe and predictable
template <typename ValueType>
  requires(std::integral<ValueType>)
void addHelper(ValueType& a, const ValueType& b) {
  a = constexpr_add_overflow_clamped(a, b);
}

template <typename ValueType>
  requires(std::integral<ValueType>)
void subtractHelper(ValueType& a, const ValueType& b) {
  a = constexpr_sub_overflow_clamped(a, b);
}

// Adds unsigned magnitude p to signed accumulator a, saturating at the
// numeric limits instead of overflowing. The narrowed sum is computed up
// front (unsigned wrap is well-defined) and selected only when it fits.
template <typename ValueType>
void applyRepeatedAdd(ValueType& a, uint64_t p) {
  static_assert(std::is_signed_v<ValueType>, "signed type required");
  using Limits = std::numeric_limits<ValueType>;
  constexpr uint64_t kMax = uint64_t(Limits::max());
  // total = a + p
  if (a >= ValueType(0)) {
    auto s = static_cast<ValueType>(uint64_t(a) + p);
    a = p > kMax - uint64_t(a) ? Limits::max() : s;
    return;
  }
  const uint64_t am = uint64_t(0) - uint64_t(a);
  if (p >= am) {
    const uint64_t t = p - am;
    auto s = static_cast<ValueType>(t);
    a = t > kMax ? Limits::max() : s;
    return;
  }
  const uint64_t t = am - p; // <= am <= kMinMag, so s always fits
  auto s = static_cast<ValueType>(uint64_t(0) - t);
  a = s;
}

// Subtracts unsigned magnitude p from signed accumulator a, saturating at
// the numeric limits instead of overflowing. The narrowed difference is
// computed up front (unsigned wrap is well-defined) and selected only when
// it fits.
template <typename ValueType>
void applyRepeatedSub(ValueType& a, uint64_t p) {
  static_assert(std::is_signed_v<ValueType>, "signed type required");
  using Limits = std::numeric_limits<ValueType>;
  constexpr uint64_t kMax = uint64_t(Limits::max());
  constexpr uint64_t kMinMag = kMax + 1; // exact magnitude of ValueType min
  // total = a - p
  if (a >= ValueType(0)) {
    const uint64_t av = uint64_t(a);
    if (av >= p) {
      const uint64_t t = av - p; // <= av <= kMax, so s always fits
      auto s = static_cast<ValueType>(t);
      a = s;
      return;
    }
    const uint64_t t = p - av;
    auto s = static_cast<ValueType>(uint64_t(0) - t);
    a = t > kMinMag ? Limits::min() : s;
    return;
  }
  const uint64_t am = uint64_t(0) - uint64_t(a);
  if (p > kMinMag - am) {
    a = Limits::min();
    return;
  }
  const uint64_t t = am + p; // <= kMinMag here
  auto s = static_cast<ValueType>(uint64_t(0) - t);
  a = t == kMinMag ? Limits::min() : s;
}

// Applies a +/- (magnitude * nSamples) to the accumulator in a single
// saturating step, for signed ValueType. Equivalent to performing nSamples
// sequential clamped additions (or subtractions) of an addend with the given
// magnitude and sign: because the addend is constant, the running total
// moves monotonically and saturates at the same limit either way.
//
// All arithmetic is done on uint64_t magnitudes, so the exact magnitude of
// ValueType min is representable and no intermediate step can overflow.
// Runs in O(1), so even the maximum nSamples cannot cause an unbounded loop.
//
// magnitude must be the exact magnitude of the addend (2^63 is allowed for
// 64-bit types, i.e. the magnitude of the most negative value).
//
// Deliberately not simplified: applying the product in Limits::max()-sized
// chunks with a clamped add per step costs a loop plus a clamp branch per
// trip (up to 2x slower on saturating inputs), and a single unsigned
// headroom comparison compiles to branch selects (~40-50% slower under
// mixed add/subtract workloads). This form is one product, one comparison
// and branchless compute-then-select joins (-O2 microbenchmarks on x86-64
// and AArch64).
template <typename ValueType>
void applyRepeatedAccum(
    ValueType& a, bool negative, uint64_t magnitude, uint64_t nSamples) {
  static_assert(std::is_signed_v<ValueType>, "signed type required");
  using Limits = std::numeric_limits<ValueType>;
  uint64_t p = 0;
  if (!checked_mul(&p, magnitude, nSamples)) [[unlikely]] {
    // The true product is at least 2^64, which dwarfs any accumulator value.
    a = negative ? Limits::min() : Limits::max();
    return;
  }
  if (!negative) {
    applyRepeatedAdd(a, p);
  } else {
    applyRepeatedSub(a, p);
  }
}

// Adds (or, when isSubtract, subtracts) value nSamples times to accumulator
// a in a single step.
//
// For integral ValueTypes this is equivalent to nSamples sequential clamped
// additions (or subtractions) of value: because the addend is constant, the
// running total moves monotonically and saturates at the same limit either
// way. Runs in O(1), so even the maximum nSamples cannot cause an unbounded
// loop.
//
// Floating-point ValueTypes instead get a single multiplication followed by
// one addition or subtraction, with ordinary floating-point rounding and
// infinity behavior.
//
// Signed magnitudes are computed in unsigned space so the magnitude of the
// most negative value stays representable and no step can overflow. A product
// that overflows uint64_t dwarfs any accumulator, so it saturates at the
// corresponding limit.
template <typename ValueType>
void repeatedImpl(
    ValueType& a, ValueType value, uint64_t nSamples, bool isSubtract) {
  // Note: std::is_integral is false for __int128 on mainstream standard
  // libraries (folly::is_integral exists for that reason), so 128-bit
  // integers would silently take the floating-point path below. Reject them
  // loudly instead; floating-point types of any width stay supported.
  static_assert(
      std::floating_point<ValueType> || sizeof(ValueType) <= sizeof(uint64_t),
      "128-bit integral ValueTypes are not supported by the repeated "
      "helpers");
  using Limits = std::numeric_limits<ValueType>;
  if (value == ValueType(0) || nSamples == 0) {
    return;
  }
  if constexpr (std::integral<ValueType>) {
    if constexpr (std::signed_integral<ValueType>) {
      const bool valueNegative = value < ValueType(0);
      const uint64_t magnitude =
          valueNegative ? uint64_t(0) - uint64_t(value) : uint64_t(value);
      // Subtracting value n times == adding (-value) n times.
      applyRepeatedAccum(a, valueNegative != isSubtract, magnitude, nSamples);
    } else {
      const uint64_t magnitude = uint64_t(value);
      uint64_t p = 0;
      if (!checked_mul(&p, magnitude, nSamples)) [[unlikely]] {
        a = isSubtract ? ValueType(0) : Limits::max();
        return;
      }
      if (isSubtract) {
        auto s = static_cast<ValueType>(uint64_t(a) - p);
        a = p >= uint64_t(a) ? ValueType(0) : s;
      } else {
        static_assert(std::unsigned_integral<ValueType>);
        auto s = static_cast<ValueType>(uint64_t(a) + p);
        a = p > uint64_t(Limits::max()) - uint64_t(a) ? Limits::max() : s;
      }
    }
  } else {
    // Floating point sums relax to +/-inf rather than overflowing, so one
    // multiplication followed by one addition or subtraction gives an O(1)
    // repeated update with ordinary rounding and infinity behavior.
    if (isSubtract) {
      subtractHelper(a, value * static_cast<ValueType>(nSamples));
    } else {
      addHelper(a, value * static_cast<ValueType>(nSamples));
    }
  }
}

// Repeatedly add the same value nSamples times to accumulator a. O(1).
// Integral ValueTypes clamp at the numeric limits instead of overflowing;
// floating-point ValueTypes get one multiplication followed by one addition
// with ordinary rounding and infinity behavior.
template <typename ValueType>
void repeatedValueHelper(ValueType& a, ValueType value, uint64_t nSamples) {
  repeatedImpl(a, value, nSamples, /*isSubtract=*/false);
}

// Repeatedly subtract the same value nSamples times from accumulator a.
// O(1). Integral ValueTypes clamp at the numeric limits instead of
// overflowing; floating-point ValueTypes get one multiplication followed by
// one subtraction with ordinary rounding and infinity behavior.
template <typename ValueType>
void subtractRepeatedHelper(ValueType& a, ValueType value, uint64_t nSamples) {
  repeatedImpl(a, value, nSamples, /*isSubtract=*/true);
}

// Converts a floating-point percentile-interpolation result to ValueType.
// Integral types clamp to their representable range: a saturated bucket
// average can push the double expression out of range, where a plain cast
// would be undefined behavior. Floating-point types cast directly.
template <typename ValueType>
ValueType pctCastHelper(double value) {
  if constexpr (std::integral<ValueType>) {
    return constexpr_clamp_cast<ValueType>(value);
  } else {
    return static_cast<ValueType>(value);
  }
}

/*
 * Helper function to compute the rate per Interval,
 * given the specified count recorded over the elapsed time period.
 */
template <
    typename ReturnType = double,
    typename Duration = std::chrono::seconds,
    typename Interval = Duration>
  requires std::constructible_from<Duration, Interval>
ReturnType rateHelper(ReturnType count, Duration elapsed) {
  if (elapsed == Duration(0)) {
    return 0;
  }

  // elapsed is non-zero, and we increase elapsed to at least Interval{1}
  // for rate calculation to smooth out rate calculation at the beginning for
  // a timeseries' lifecycle, when elapsed is very short compared to the overall
  // timeseries duration.
  elapsed = std::max(elapsed, Duration(Interval{1}));

  // Use std::chrono::duration_cast to convert between the native
  // duration and the desired interval.  However, convert the rates,
  // rather than just converting the elapsed duration.  Converting the
  // elapsed time first may collapse it down to 0 if the elapsed interval
  // is less than the desired interval, which will incorrectly result in
  // an infinite rate.
  using NativeRate = std::chrono::duration<
      double,
      std::ratio<Duration::period::den, Duration::period::num>>;
  using DesiredRate = std::chrono::duration<
      double,
      std::ratio<Interval::period::den, Interval::period::num>>;

  // We use Rep=double to avoid rouding down too much here.
  NativeRate native((double)count / elapsed.count());
  DesiredRate desired = std::chrono::duration_cast<DesiredRate>(native);
  return static_cast<ReturnType>(desired.count());
}

template <typename T>
struct Bucket {
 public:
  using ValueType = T;

  Bucket() : sum(ValueType()), count(0) {}

  void clear() {
    sum = ValueType();
    count = 0;
  }

  void add(const ValueType& s, uint64_t c) {
    addHelper(sum, s);
    addHelper(count, c);
  }

  Bucket& operator+=(const Bucket& o) {
    add(o.sum, o.count);
    return *this;
  }

  Bucket& operator-=(const Bucket& o) {
    subtractHelper(sum, o.sum);
    subtractHelper(count, o.count);
    return *this;
  }

  template <typename ReturnType>
  ReturnType avg() const {
    return avgHelper<ReturnType>(sum, count);
  }

  ValueType sum;
  uint64_t count;
};
} // namespace detail
} // namespace folly
