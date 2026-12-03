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
#include <ctime>
#include <limits>
#include <stdexcept>
#include <type_traits>

#include <folly/Portability.h>
#include <folly/lang/Exception.h>
#include <folly/portability/Time.h>

namespace folly {
namespace chrono {

struct coarse_steady_clock;
struct coarse_system_clock;

//  steady_clock_spec
//
//  All clocks with this spec share epoch and tick rate.
struct steady_clock_spec {
  using fine_clock = std::chrono::steady_clock;
  using coarse_clock = coarse_steady_clock;
};

//  system_clock_spec
//
//  All clocks with this spec share epoch and tick rate.
struct system_clock_spec {
  using fine_clock = std::chrono::system_clock;
  using coarse_clock = coarse_system_clock;
};

enum class clock_granularity { unknown, fine, coarse };

//  clock_traits
//
//  Detects and reexports per-clock traits.
//
//  Specializeable for clocks for which trait detection fails..
template <typename Clock>
struct clock_traits {
 private:
  template <typename C>
  using detect_spec_ = typename C::folly_spec;

 public:
  using spec = detected_or_t<void, detect_spec_, Clock>;
};

namespace detail {

template <typename Clock>
struct clock_traits_granularity_ {
  using granu = clock_granularity;
  using spec = typename clock_traits<Clock>::spec;

  template <typename S>
  using fine_clock_ = typename S::fine_clock;

  template <typename S>
  using coarse_clock_ = typename S::coarse_clock;

  static constexpr bool is_fine =
      std::is_same_v<Clock, detected_or_t<void, fine_clock_, spec>>;
  static constexpr bool is_coarse =
      std::is_same_v<Clock, detected_or_t<void, coarse_clock_, spec>>;

  // clang-format off
  static constexpr clock_granularity granularity =
      is_fine ? granu::fine : is_coarse ? granu::coarse : granu::unknown;
  // clang-format on
};

} // namespace detail

//  granularity_v
//
//  Whether Clock is the fine or coarse clock of its clock_traits<Clock>::spec.
template <typename Clock>
static constexpr clock_granularity granularity_v =
    detail::clock_traits_granularity_<Clock>::granularity;

template <>
struct clock_traits<std::chrono::steady_clock> {
  using spec = steady_clock_spec;
};
template <>
struct clock_traits<std::chrono::system_clock> {
  using spec = system_clock_spec;
};

struct coarse_steady_clock {
  using folly_spec = steady_clock_spec;

  using duration = std::chrono::steady_clock::duration;
  using rep = duration::rep;
  using period = duration::period;
  using time_point = std::chrono::time_point<coarse_steady_clock>;
  constexpr static bool is_steady = true;

  static time_point now() noexcept {
#ifndef CLOCK_MONOTONIC_COARSE
    auto time = std::chrono::steady_clock::now().time_since_epoch();
#else
    timespec ts;
    int ret = clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    if (kIsDebug && (ret != 0)) {
      throw_exception<std::runtime_error>(
          "Error using CLOCK_MONOTONIC_COARSE.");
    }
    auto time =
        std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
#endif
    return time_point(std::chrono::duration_cast<duration>(time));
  }
};

struct coarse_system_clock {
  using folly_spec = system_clock_spec;

  using duration = std::chrono::system_clock::duration;
  using rep = duration::rep;
  using period = duration::period;
  using time_point = std::chrono::time_point<coarse_system_clock>;
  constexpr static bool is_steady = false;

  static time_point now() noexcept {
#ifndef CLOCK_REALTIME_COARSE
    auto time = std::chrono::system_clock::now().time_since_epoch();
#else
    timespec ts;
    int ret = clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    if (kIsDebug && (ret != 0)) {
      throw_exception<std::runtime_error>("Error using CLOCK_REALTIME_COARSE.");
    }
    auto time =
        std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
#endif
    return time_point(std::chrono::duration_cast<duration>(time));
  }

  static std::time_t to_time_t(const time_point& t) noexcept {
    auto d = t.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(d).count();
  }

  static time_point from_time_t(std::time_t t) noexcept {
    return time_point(
        std::chrono::duration_cast<duration>(std::chrono::seconds(t)));
  }
};

struct to_coarse_time_point_fn {
  template <
      typename Clock,
      typename Duration,
      typename...,
      typename CoarseClock = typename clock_traits<Clock>::spec::coarse_clock,
      typename CoarseTimePoint = std::chrono::time_point<CoarseClock, Duration>>
  FOLLY_ERASE constexpr CoarseTimePoint operator()(
      std::chrono::time_point<Clock, Duration> const& tp) const noexcept {
    return CoarseTimePoint{tp.time_since_epoch()};
  }
};
inline constexpr to_coarse_time_point_fn to_coarse_time_point{};

struct to_fine_time_point_fn {
  template <
      typename Clock,
      typename Duration,
      typename...,
      typename FineClock = typename clock_traits<Clock>::spec::fine_clock,
      typename FineTimePoint = std::chrono::time_point<FineClock, Duration>>
  FOLLY_ERASE constexpr FineTimePoint operator()(
      std::chrono::time_point<Clock, Duration> const& tp) const noexcept {
    return FineTimePoint{tp.time_since_epoch()};
  }
};
inline constexpr to_fine_time_point_fn to_fine_time_point{};

enum class wait_rounding { floor, ceil, toward_zero, away_from_zero };

namespace detail {

template <typename Duration>
concept integral_wait_duration = std::integral<typename Duration::rep> &&
    !std::same_as<typename Duration::rep, bool> &&
    std::numeric_limits<typename Duration::rep>::digits +
            std::is_signed_v<typename Duration::rep> <=
        64 &&
    Duration::period::num <= std::numeric_limits<int64_t>::max() &&
    Duration::period::den <= std::numeric_limits<int64_t>::max();

struct wait_count {
  uint64_t magnitude;
  bool negative;
};

struct wait_term {
  wait_count count;
  uint64_t num;
  uint64_t den;
};

struct wait_terms {
  wait_term base{};
  wait_term addend{};
  wait_term subtrahend{};
};

wait_count wait_ticks_exact(
    const wait_terms& terms,
    uint64_t target_num,
    uint64_t target_den,
    wait_rounding rounding) noexcept;

template <typename Rep>
constexpr wait_count to_wait_count(Rep count) noexcept {
  if constexpr (std::is_signed_v<Rep>) {
    if (count < 0) {
      // Negate count + 1, then add one back as uint64_t to handle INT64_MIN.
      auto mag = static_cast<uint64_t>(-(static_cast<int64_t>(count) + 1)) + 1;
      return {mag, true};
    }
  }
  return {static_cast<uint64_t>(count), false};
}

template <typename Rep>
constexpr Rep from_wait_count(wait_count count) noexcept {
  using Limits = std::numeric_limits<Rep>;
  if (!count.negative) {
    return count.magnitude > static_cast<uint64_t>(Limits::max())
        ? Limits::max()
        : static_cast<Rep>(count.magnitude);
  }
  if constexpr (std::is_unsigned_v<Rep>) {
    return 0;
  } else {
    // Clamp first: the magnitude of INT64_MIN does not fit in int64_t.
    return count.magnitude >= to_wait_count(Limits::min()).magnitude
        ? Limits::min()
        : static_cast<Rep>(-static_cast<int64_t>(count.magnitude));
  }
}

template <integral_wait_duration Duration>
constexpr wait_term to_wait_term(Duration d) noexcept {
  return {
      to_wait_count(d.count()), Duration::period::num, Duration::period::den};
}

template <integral_wait_duration ToDuration>
ToDuration sum_wait_terms(
    wait_rounding rounding, const wait_terms& terms) noexcept {
  using Period = typename ToDuration::period;
  return ToDuration{from_wait_count<typename ToDuration::rep>(
      wait_ticks_exact(terms, Period::num, Period::den, rounding))};
}

template <typename FromClock, typename ToClock>
constexpr bool shared_wait_clock_domain = std::same_as<FromClock, ToClock> ||
    (!std::same_as<typename clock_traits<FromClock>::spec, void> &&
     std::same_as<
         typename clock_traits<FromClock>::spec,
         typename clock_traits<ToClock>::spec>);

} // namespace detail

/// saturating_duration_cast
///
/// Rounds to target ticks and clamps to the target duration's finite range.
template <
    detail::integral_wait_duration ToDuration,
    detail::integral_wait_duration FromDuration>
constexpr ToDuration saturating_duration_cast(
    FromDuration duration, wait_rounding rounding) noexcept {
  using ToPeriod = typename ToDuration::period;
  using FromPeriod = typename FromDuration::period;
  if constexpr (std::same_as<ToDuration, FromDuration>) {
    return duration;
  } else if constexpr (std::ratio_equal_v<ToPeriod, FromPeriod>) {
    return ToDuration{detail::from_wait_count<typename ToDuration::rep>(
        detail::to_wait_count(duration.count()))};
  } else {
    return detail::sum_wait_terms<ToDuration>(
        rounding, detail::wait_terms{.base = detail::to_wait_term(duration)});
  }
}

/// saturating_deadline_after
///
/// Adds a timeout to a sampled start, rounding and clamping only the result.
template <
    typename ToDuration,
    typename Clock,
    detail::integral_wait_duration StartDuration,
    detail::integral_wait_duration Timeout>
  requires detail::integral_wait_duration<ToDuration>
std::chrono::time_point<Clock, ToDuration> saturating_deadline_after(
    std::chrono::time_point<Clock, StartDuration> start,
    Timeout timeout,
    wait_rounding rounding) noexcept {
  return std::chrono::time_point<Clock, ToDuration>{
      detail::sum_wait_terms<ToDuration>(
          rounding,
          detail::wait_terms{
              .base = detail::to_wait_term(start.time_since_epoch()),
              .addend = detail::to_wait_term(timeout),
          })};
}

/// saturating_project_deadline
///
/// Projects an absolute deadline from supplied clock samples without reading
/// either clock. Rounds and clamps only the result.
template <
    detail::integral_wait_duration ToDuration,
    typename FromClock,
    detail::integral_wait_duration FromDuration,
    detail::integral_wait_duration SourceDuration,
    typename ToClock,
    detail::integral_wait_duration TargetDuration>
std::chrono::time_point<ToClock, ToDuration> saturating_project_deadline(
    std::chrono::time_point<FromClock, FromDuration> deadline,
    std::chrono::time_point<FromClock, SourceDuration> source_sample,
    std::chrono::time_point<ToClock, TargetDuration> target_sample,
    wait_rounding rounding) noexcept {
  return std::chrono::time_point<ToClock, ToDuration>{detail::sum_wait_terms<
      ToDuration>(
      rounding,
      detail::wait_terms{
          .base = detail::to_wait_term(target_sample.time_since_epoch()),
          .addend = detail::to_wait_term(deadline.time_since_epoch()),
          .subtrahend = detail::to_wait_term(source_sample.time_since_epoch()),
      })};
}

/// saturating_deadline_cast
///
/// Converts a deadline without sampling clocks that share an epoch and rate.
/// Otherwise projects the remaining time from one pair of samples, reading the
/// target clock first. Finite endpoints are not untimed-wait sentinels.
template <
    typename ToClock,
    typename ToDuration = typename ToClock::duration,
    typename FromClock,
    detail::integral_wait_duration FromDuration>
  requires detail::integral_wait_duration<ToDuration>
constexpr std::chrono::time_point<ToClock, ToDuration> saturating_deadline_cast(
    std::chrono::time_point<FromClock, FromDuration> deadline,
    wait_rounding rounding) {
  using ToTimePoint = std::chrono::time_point<ToClock, ToDuration>;
  if constexpr (detail::shared_wait_clock_domain<FromClock, ToClock>) {
    return ToTimePoint{saturating_duration_cast<ToDuration>(
        deadline.time_since_epoch(), rounding)};
  } else {
    const auto target_sample = ToClock::now();
    const auto source_sample = FromClock::now();
    return saturating_project_deadline<ToDuration>(
        deadline, source_sample, target_sample, rounding);
  }
}

enum class wait_deadline_status { expired, finite, at_or_above_cutoff };

/// wait_deadline_result
///
/// The normalized deadline is valid only when the status is finite.
template <typename Deadline>
struct wait_deadline_result {
  wait_deadline_status status;
  Deadline deadline{};
};

namespace detail {

// A finite count is a sign, a binary significand, and a power of two.
struct wait_operand {
  enum class kind { finite, infinity, invalid };

  wait_term term{{}, 1, 1};
  uint64_t high{0};
  int exponent{0};
  kind type{kind::finite};
};

wait_operand to_wait_operand(long double, uint64_t num, uint64_t den) noexcept;

wait_deadline_result<wait_count> normalize_wait_ticks(
    const wait_operand& value,
    const wait_operand& reference,
    const wait_term& start,
    wait_count cutoff);

template <typename Duration>
wait_operand to_wait_operand(Duration d) {
  if constexpr (integral_wait_duration<Duration>) {
    return {.term = to_wait_term(d)};
  } else {
    return to_wait_operand(
        static_cast<long double>(d.count()),
        Duration::period::num,
        Duration::period::den);
  }
}

template <typename Clock>
wait_deadline_result<std::chrono::time_point<Clock>> normalize_wait_deadline(
    const wait_operand& value,
    const wait_operand& reference,
    std::chrono::time_point<Clock> start,
    std::chrono::time_point<Clock> cutoff) {
  using Duration = typename Clock::duration;
  const auto result = normalize_wait_ticks(
      value,
      reference,
      to_wait_term(start.time_since_epoch()),
      to_wait_count(cutoff.time_since_epoch().count()));
  return {
      result.status,
      std::chrono::time_point<Clock>{
          Duration{from_wait_count<typename Duration::rep>(result.deadline)}},
  };
}

} // namespace detail

/// normalize_wait_for
///
/// Classifies a timeout against zero and the caller's cutoff before rounding
/// the deadline up. NaN is expired; positive infinity is above the cutoff.
template <typename Clock, typename Rep, typename Period>
  requires detail::integral_wait_duration<typename Clock::duration>
wait_deadline_result<std::chrono::time_point<Clock>> normalize_wait_for(
    std::chrono::duration<Rep, Period> timeout,
    std::chrono::time_point<Clock> cutoff) {
  const auto start = Clock::now();
  return detail::normalize_wait_deadline(
      detail::to_wait_operand(timeout), {}, start, cutoff);
}

/// normalize_wait_until
///
/// Normalizes a deadline using one sample per clock, target first. Classifies
/// against the source sample and target cutoff before rounding up.
template <typename Clock, typename FromClock, typename Duration>
  requires detail::integral_wait_duration<typename Clock::duration>
wait_deadline_result<std::chrono::time_point<Clock>> normalize_wait_until(
    std::chrono::time_point<FromClock, Duration> deadline,
    std::chrono::time_point<Clock> cutoff) {
  const auto start = Clock::now();
  const auto source = [&] {
    if constexpr (std::same_as<Clock, FromClock>) {
      return start;
    } else {
      return FromClock::now();
    }
  }();
  return detail::normalize_wait_deadline(
      detail::to_wait_operand(deadline.time_since_epoch()),
      detail::to_wait_operand(source.time_since_epoch()),
      start,
      cutoff);
}

} // namespace chrono
} // namespace folly
