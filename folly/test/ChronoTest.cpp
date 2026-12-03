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

#include <folly/Chrono.h>

#include <cstdint>
#include <limits>

#include <folly/portability/GTest.h>

using namespace std::chrono;
using namespace folly::chrono;

namespace {
struct UnrelatedClock {};
} // namespace

static_assert( //
    std::is_same_v<
        clock_traits<steady_clock>::spec,
        clock_traits<coarse_steady_clock>::spec>);
static_assert( //
    std::is_same_v<
        steady_clock::time_point::duration,
        coarse_steady_clock::time_point::duration>);

static_assert( //
    std::is_same_v<
        clock_traits<system_clock>::spec,
        clock_traits<coarse_system_clock>::spec>);
static_assert( //
    std::is_same_v<
        system_clock::time_point::duration,
        coarse_system_clock::time_point::duration>);

static_assert(granularity_v<steady_clock> == clock_granularity::fine);
static_assert(granularity_v<coarse_steady_clock> == clock_granularity::coarse);
static_assert(granularity_v<system_clock> == clock_granularity::fine);
static_assert(granularity_v<coarse_system_clock> == clock_granularity::coarse);
static_assert(granularity_v<UnrelatedClock> == clock_granularity::unknown);

static_assert( //
    std::is_same_v<clock_traits<steady_clock>::spec::fine_clock, steady_clock>);
static_assert( //
    std::is_same_v<
        clock_traits<steady_clock>::spec::coarse_clock,
        coarse_steady_clock>);
static_assert( //
    std::is_same_v<clock_traits<system_clock>::spec::fine_clock, system_clock>);
static_assert( //
    std::is_same_v<
        clock_traits<system_clock>::spec::coarse_clock,
        coarse_system_clock>);

namespace {

class ChronoTest : public testing::Test {};
} // namespace

TEST_F(ChronoTest, to_coarse_time_point_steady) {
  auto const tp = steady_clock::time_point{} + seconds(7);
  auto const coarse = to_coarse_time_point(tp);
  static_assert(
      std::is_same_v<decltype(coarse), coarse_steady_clock::time_point const>);
  EXPECT_EQ(tp.time_since_epoch(), coarse.time_since_epoch());
}

TEST_F(ChronoTest, to_fine_time_point_steady) {
  auto const tp = coarse_steady_clock::time_point{} + seconds(7);
  auto const fine = to_fine_time_point(tp);
  static_assert(std::is_same_v<decltype(fine), steady_clock::time_point const>);
  EXPECT_EQ(tp.time_since_epoch(), fine.time_since_epoch());
}

TEST_F(ChronoTest, to_coarse_time_point_system) {
  auto const tp = system_clock::time_point{} + seconds(7);
  auto const coarse = to_coarse_time_point(tp);
  static_assert(
      std::is_same_v<decltype(coarse), coarse_system_clock::time_point const>);
  EXPECT_EQ(tp.time_since_epoch(), coarse.time_since_epoch());
}

TEST_F(ChronoTest, to_fine_time_point_system) {
  auto const tp = coarse_system_clock::time_point{} + seconds(7);
  auto const fine = to_fine_time_point(tp);
  static_assert(std::is_same_v<decltype(fine), system_clock::time_point const>);
  EXPECT_EQ(tp.time_since_epoch(), fine.time_since_epoch());
}

namespace {

using Tick = duration<int64_t, std::nano>;
using UnsignedTick = duration<uint64_t, std::nano>;
constexpr auto floor_ticks = wait_rounding::floor;
constexpr auto ceil_ticks = wait_rounding::ceil;

template <int64_t Count, typename Duration = Tick>
struct FixedClock {
  using duration = Duration;
  using time_point = std::chrono::time_point<FixedClock>;
  static constexpr time_point now() { return time_point{Duration{Count}}; }
};

struct SameDomainWithoutNow {
  using duration = steady_clock::duration;
  using folly_spec = steady_clock_spec;
};

static_assert(
    saturating_deadline_cast<coarse_steady_clock>(
        time_point<SameDomainWithoutNow>{steady_clock::duration{7}},
        ceil_ticks) ==
    coarse_steady_clock::time_point{coarse_steady_clock::duration{7}});

struct SamplingOrder {
  static inline int order = 0;
  using duration = Tick;

  struct Target {
    using duration = Tick;
    static auto now() {
      order = 10 * order + 1;
      return time_point<Target>{Tick{100}};
    }
  };

  struct Source {
    using duration = Tick;
    static auto now() {
      order = 10 * order + 2;
      return time_point<Source>{Tick{200}};
    }
  };
};

} // namespace

TEST_F(ChronoTest, saturating_duration_cast_rounds_in_both_directions) {
  EXPECT_EQ(1ms, saturating_duration_cast<milliseconds>(1us, ceil_ticks));
  EXPECT_EQ(0ms, saturating_duration_cast<milliseconds>(1us, floor_ticks));
  EXPECT_EQ(0ms, saturating_duration_cast<milliseconds>(-1us, ceil_ticks));
  EXPECT_EQ(-1ms, saturating_duration_cast<milliseconds>(-1us, floor_ticks));
  EXPECT_EQ(-1ms, saturating_duration_cast<milliseconds>(-1000us, floor_ticks));
}

TEST_F(ChronoTest, saturating_duration_cast_rounds_relative_to_zero) {
  constexpr auto toward = wait_rounding::toward_zero;
  constexpr auto away = wait_rounding::away_from_zero;
  EXPECT_EQ(1ms, saturating_duration_cast<milliseconds>(1200us, toward));
  EXPECT_EQ(-1ms, saturating_duration_cast<milliseconds>(-1200us, toward));
  EXPECT_EQ(2ms, saturating_duration_cast<milliseconds>(1200us, away));
  EXPECT_EQ(-2ms, saturating_duration_cast<milliseconds>(-1200us, away));
  EXPECT_EQ(0ms, saturating_duration_cast<milliseconds>(0us, away));
  EXPECT_EQ(-1ms, saturating_duration_cast<milliseconds>(-1000us, away));
}

TEST_F(ChronoTest, saturating_duration_cast_handles_integral_limits) {
  using Hours = duration<int64_t, std::ratio<3600>>;
  static_assert(
      saturating_duration_cast<Tick>(UnsignedTick::max(), ceil_ticks) ==
      Tick::max());
  EXPECT_EQ(
      Tick::max(), saturating_duration_cast<Tick>(Hours::max(), ceil_ticks));
  EXPECT_EQ(
      Tick::min(), saturating_duration_cast<Tick>(Hours::min(), ceil_ticks));
  EXPECT_EQ(
      UnsignedTick::zero(),
      saturating_duration_cast<UnsignedTick>(Tick::min(), floor_ticks));
  EXPECT_EQ(
      UnsignedTick::max() - UnsignedTick{1},
      saturating_duration_cast<UnsignedTick>(
          UnsignedTick::max() - UnsignedTick{1}, ceil_ticks));
}

TEST_F(ChronoTest, saturating_duration_cast_avoids_ratio_overflow) {
  constexpr auto max = std::numeric_limits<int64_t>::max();
  using From = duration<int64_t, std::ratio<max - 1, max>>;
  using To = duration<int64_t, std::ratio<max - 2, max - 1>>;
  // The ratio is 1 + 1 / (max * (max - 2)).
  EXPECT_EQ(To{2}, saturating_duration_cast<To>(From{1}, ceil_ticks));
  EXPECT_EQ(To{1}, saturating_duration_cast<To>(From{1}, floor_ticks));
  EXPECT_EQ(To{-2}, saturating_duration_cast<To>(From{-1}, floor_ticks));
}

TEST_F(ChronoTest, saturating_deadline_after_clamps_only_the_final_sum) {
  using Clock = FixedClock<0>;
  const auto max = static_cast<uint64_t>(Tick::max().count());
  EXPECT_EQ(
      Clock::time_point{Tick::max() - Tick{5}},
      saturating_deadline_after<Tick>(
          Clock::time_point{Tick{-10}}, UnsignedTick{max + 5}, ceil_ticks));
  EXPECT_EQ(
      Clock::time_point::max(),
      saturating_deadline_after<Tick>(
          Clock::time_point{Tick{10}}, Tick::max(), ceil_ticks));
  EXPECT_EQ(
      Clock::time_point::min(),
      saturating_deadline_after<Tick>(
          Clock::time_point{Tick{-10}}, Tick::min(), floor_ticks));
}

TEST_F(ChronoTest, saturating_deadline_after_rounds_only_the_final_sum) {
  using Clock = FixedClock<0>;
  using HalfTick = duration<int, std::ratio<1, 2'000'000'000>>;
  const time_point<Clock, HalfTick> start{HalfTick{1}};
  EXPECT_EQ(
      Clock::time_point{Tick{1}},
      saturating_deadline_after<Tick>(start, HalfTick{1}, ceil_ticks));
  EXPECT_EQ(
      Clock::time_point{Tick{1}},
      saturating_deadline_after<Tick>(start, HalfTick{1}, floor_ticks));
}

TEST_F(ChronoTest, saturating_deadline_cast_projects_before_saturating) {
  using Source = FixedClock<Tick::min().count()>;
  using Target = FixedClock<Tick::min().count() + 1>;
  EXPECT_EQ(
      Target::time_point::max(),
      saturating_deadline_cast<Target>(
          Source::time_point{Tick::max() - Tick{1}}, ceil_ticks));
  EXPECT_EQ(
      Target::time_point{Tick::max() - Tick{1}},
      saturating_deadline_cast<Target>(
          Source::time_point{Tick::max() - Tick{2}}, ceil_ticks));
}

TEST_F(ChronoTest, saturating_deadline_cast_handles_four_distinct_periods) {
  constexpr auto max = std::numeric_limits<int64_t>::max();
  using SourceTick = duration<int64_t, std::ratio<max - 2, max - 1>>;
  using TargetTick = duration<int64_t, std::ratio<max - 1, max>>;
  using DeadlineTick = duration<int64_t, std::ratio<max - 3, max - 2>>;
  using ResultTick = duration<int64_t, std::ratio<max - 4, max - 3>>;
  using Source = FixedClock<max - 1, SourceTick>;
  using Target = FixedClock<max, TargetTick>;
  const time_point<Source, DeadlineTick> deadline{DeadlineTick{max - 2}};
  // The anchors and deadline are exact whole seconds; projection yields
  // (max - 2) seconds, or max - 1 + 2 / (max - 4) result ticks.
  const time_point<Target, ResultTick> expected_floor{ResultTick{max - 1}};
  const time_point<Target, ResultTick> expected_ceil{ResultTick{max}};
  const auto floor =
      saturating_deadline_cast<Target, ResultTick>(deadline, floor_ticks);
  const auto ceil =
      saturating_deadline_cast<Target, ResultTick>(deadline, ceil_ticks);
  EXPECT_EQ(expected_floor, floor);
  EXPECT_EQ(expected_ceil, ceil);
}

TEST_F(ChronoTest, saturating_project_deadline_uses_supplied_samples) {
  using Source = FixedClock<0>;
  using Target = FixedClock<1>;
  constexpr int64_t epoch = int64_t{1} << 53;
  const auto projected = saturating_project_deadline<Tick>(
      Source::time_point{Tick{epoch + 1}},
      Source::time_point{Tick{epoch}},
      Target::time_point{Tick{100}},
      ceil_ticks);
  EXPECT_EQ(Target::time_point{Tick{101}}, projected);
}

TEST_F(ChronoTest, saturating_deadline_cast_samples_target_first) {
  using Source = SamplingOrder::Source;
  using Target = SamplingOrder::Target;
  SamplingOrder::order = 0;
  const auto projected = saturating_deadline_cast<Target>(
      time_point<Source>{Tick{203}}, ceil_ticks);
  EXPECT_EQ(12, SamplingOrder::order);
  EXPECT_EQ(time_point<Target>{Tick{103}}, projected);
}

TEST_F(ChronoTest, normalize_wait_for_classifies_before_rounding) {
  using Clock = FixedClock<100>;
  using Status = wait_deadline_status;
  using FloatTick = duration<double, std::nano>;
  const Clock::time_point cutoff{Tick{110}};

  const auto below = normalize_wait_for(FloatTick{9.5}, cutoff);
  EXPECT_EQ(Status::finite, below.status);
  EXPECT_EQ(cutoff, below.deadline);
  EXPECT_EQ(
      Status::at_or_above_cutoff, normalize_wait_for(Tick{10}, cutoff).status);
  EXPECT_EQ(
      Status::expired, normalize_wait_for(FloatTick{-0.5}, cutoff).status);
  EXPECT_EQ(Status::expired, normalize_wait_for(Tick::zero(), cutoff).status);
}

TEST_F(ChronoTest, normalize_wait_for_handles_the_full_target_range) {
  using Clock = FixedClock<Tick::min().count()>;
  using Status = wait_deadline_status;
  const auto cutoff = Clock::time_point::max();

  const auto before =
      normalize_wait_for(UnsignedTick::max() - UnsignedTick{1}, cutoff);
  EXPECT_EQ(Status::finite, before.status);
  EXPECT_EQ(Clock::time_point{Tick::max() - Tick{1}}, before.deadline);
  EXPECT_EQ(
      Status::at_or_above_cutoff,
      normalize_wait_for(UnsignedTick::max(), cutoff).status);
}

TEST_F(ChronoTest, normalize_wait_for_handles_nonfinite_counts) {
  using Clock = FixedClock<100>;
  using Status = wait_deadline_status;
  using Seconds = duration<double>;
  using Limits = std::numeric_limits<double>;
  const auto cutoff = Clock::time_point::max();

  EXPECT_EQ(
      Status::expired,
      normalize_wait_for(Seconds{Limits::quiet_NaN()}, cutoff).status);
  EXPECT_EQ(
      Status::expired,
      normalize_wait_for(Seconds{-Limits::infinity()}, cutoff).status);
  EXPECT_EQ(
      Status::at_or_above_cutoff,
      normalize_wait_for(Seconds{Limits::infinity()}, cutoff).status);
  EXPECT_EQ(
      Status::at_or_above_cutoff,
      normalize_wait_for(duration<long double>::max(), cutoff).status);
}

TEST_F(ChronoTest, normalize_wait_until_preserves_a_subnormal_at_the_cutoff) {
  using Source = FixedClock<-1>;
  using Target = FixedClock<100>;
  using Status = wait_deadline_status;
  using Atto = duration<long double, std::atto>;
  using Deadline = time_point<Source, Atto>;
  const Target::time_point cutoff{Tick{101}};
  const auto tiny = std::numeric_limits<long double>::denorm_min();

  const auto below = normalize_wait_until(Deadline{Atto{-tiny}}, cutoff);
  EXPECT_EQ(Status::finite, below.status);
  EXPECT_EQ(cutoff, below.deadline);
  EXPECT_EQ(
      Status::at_or_above_cutoff,
      normalize_wait_until(Deadline{Atto{tiny}}, cutoff).status);
}

TEST_F(ChronoTest, normalize_wait_until_samples_target_first_once) {
  using Source = SamplingOrder::Source;
  using Target = SamplingOrder::Target;
  SamplingOrder::order = 0;
  const auto result = normalize_wait_until(
      time_point<Source>{Tick{203}}, time_point<Target>{Tick{110}});
  EXPECT_EQ(12, SamplingOrder::order);
  EXPECT_EQ(wait_deadline_status::finite, result.status);
  EXPECT_EQ(time_point<Target>{Tick{103}}, result.deadline);
}
