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
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <latch>
#include <limits>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <signal.h>
#endif

#include <folly/Portability.h>
#include <folly/portability/GTest.h>
#include <folly/portability/PThread.h>
#include <folly/synchronization/WaitOptions.h>
#include <folly/synchronization/testing/DeterministicSchedule.h>

using folly::seq_count;
using folly::seq_count_stamp;
using folly::seq_synchronized;
using deterministic_schedule = folly::test::DeterministicSchedule;

static_assert(
    sizeof(seq_count<std::uint64_t>) == sizeof(std::atomic<std::uint64_t>));
static_assert(
    alignof(seq_count<std::uint64_t>) == alignof(std::atomic<std::uint64_t>));
static_assert(std::is_standard_layout_v<seq_count<std::uint64_t>>);
static_assert(
    seq_count<std::uint64_t>::policy.step == folly::seq_count_step::unit);
static_assert(!std::is_copy_constructible_v<seq_count<std::uint64_t>>);
static_assert(!std::is_copy_assignable_v<seq_count<std::uint64_t>>);

static_assert(sizeof(seq_count_stamp<std::uint64_t>) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<seq_count_stamp<std::uint64_t>>);

namespace {

template <typename Seq>
void complete_write(Seq& seq) {
  seq.write_end(seq.write_begin());
}

} // namespace

template <typename T>
class AtomicSeqCountTest : public testing::Test {};

using seq_count_value_types =
    testing::Types<std::uint8_t, std::uint16_t, std::uint32_t, std::uint64_t>;
TYPED_TEST_SUITE(AtomicSeqCountTest, seq_count_value_types);

TYPED_TEST(AtomicSeqCountTest, StampBusyAndCount) {
  using stamp = seq_count_stamp<TypeParam>;
  EXPECT_FALSE(stamp{}.busy());
  EXPECT_EQ(0, stamp{}.count());
  EXPECT_EQ(stamp{}, stamp::from_raw(0));
  EXPECT_NE(stamp::from_raw(2), stamp::from_raw(4));

  EXPECT_FALSE(stamp::from_raw(6).busy());
  EXPECT_EQ(3, stamp::from_raw(6).count());
  EXPECT_TRUE(stamp::from_raw(7).busy());
  EXPECT_EQ(3, stamp::from_raw(7).count());
  EXPECT_EQ(7, stamp::from_raw(7).to_raw());
}

TYPED_TEST(AtomicSeqCountTest, StampCountSince) {
  using stamp = seq_count_stamp<TypeParam>;
  constexpr auto max_raw_stamp = std::numeric_limits<TypeParam>::max();
  EXPECT_EQ(0, stamp::from_raw(0).count_since(stamp::from_raw(0)));
  EXPECT_EQ(0, stamp::from_raw(1).count_since(stamp::from_raw(0)));
  EXPECT_EQ(1, stamp::from_raw(2).count_since(stamp::from_raw(0)));
  EXPECT_EQ(1, stamp::from_raw(7).count_since(stamp::from_raw(4)));
  EXPECT_EQ(2, stamp::from_raw(4).count_since(stamp::from_raw(1)));
  EXPECT_EQ(
      1, stamp::from_raw(0).count_since(stamp::from_raw(max_raw_stamp - 1)));
  EXPECT_EQ(
      2, stamp::from_raw(2).count_since(stamp::from_raw(max_raw_stamp - 1)));
}

TYPED_TEST(AtomicSeqCountTest, WriteMarksAStampBusy) {
  seq_count<TypeParam> seq;
  EXPECT_EQ(seq_count_stamp<TypeParam>{}, seq.load());

  auto const begin = seq.write_begin();
  EXPECT_FALSE(begin.busy());
  EXPECT_EQ(0, begin.count());
  EXPECT_TRUE(seq.load().busy());
  EXPECT_EQ(0, seq.load().count());

  seq.write_end(begin);
  EXPECT_FALSE(seq.load().busy());
  EXPECT_EQ(1, seq.load().count());
}

TYPED_TEST(AtomicSeqCountTest, ReadRetriesAcrossAWrite) {
  seq_count<TypeParam> seq;
  auto const before = seq.read_begin();
  EXPECT_FALSE(seq.read_retry(before));

  auto const begin = seq.write_begin();
  auto const during = seq.read_begin();
  EXPECT_TRUE(seq.read_retry(before));
  EXPECT_TRUE(seq.read_retry(during)); // busy, though unchanged

  seq.write_end(begin);
  EXPECT_TRUE(seq.read_retry(before));
  EXPECT_TRUE(seq.read_retry(during));

  auto const after = seq.read_begin();
  EXPECT_FALSE(seq.read_retry(after));
}

TYPED_TEST(AtomicSeqCountTest, CountSinceAcrossWraparound) {
  constexpr int writes = 100;
  seq_count<TypeParam> seq;
  for (int i = 0; i < writes; ++i) {
    complete_write(seq);
  }
  auto const older = seq.load();
  for (int i = 0; i < writes; ++i) {
    complete_write(seq);
  }
  EXPECT_TRUE(seq.read_retry(older));
  EXPECT_EQ(writes, seq.load().count_since(older));
}

TYPED_TEST(AtomicSeqCountTest, WriteEndAddsIncrement) {
  constexpr folly::seq_count_policy Policy{
      .step = folly::seq_count_step::arbitrary,
  };
  seq_count<TypeParam, Policy> seq;
  auto const older = seq.load();

  auto const begin = seq.write_begin();
  EXPECT_TRUE(seq.read_retry(older));
  seq.write_end(begin, 3);
  EXPECT_FALSE(seq.load().busy());
  EXPECT_EQ(3, seq.load().count());

  complete_write(seq);
  EXPECT_EQ(4, seq.load().count());
  EXPECT_EQ(4, seq.load().count_since(older));
  EXPECT_EQ(4, seq.load().count_since(begin));
}

TYPED_TEST(AtomicSeqCountTest, IncrementsAcrossWraparound) {
  constexpr int writes = 100;
  constexpr int increment = 3;
  constexpr int batches = 30;
  constexpr folly::seq_count_policy Policy{
      .step = folly::seq_count_step::arbitrary,
  };
  seq_count<TypeParam, Policy> seq;
  for (int i = 0; i < writes; ++i) {
    complete_write(seq);
  }
  auto const older = seq.load();
  for (int i = 0; i < batches; ++i) {
    seq.write_end(seq.write_begin(), increment);
  }
  EXPECT_TRUE(seq.read_retry(older));
  EXPECT_EQ(batches * increment, seq.load().count_since(older));
}

namespace {

/// Writes a pair of equal values and checks that every snapshot holds an
/// equal pair, whose value is the count of its stamp.
template <template <typename> class Atom, bool Fences>
void run_snapshot_test(std::uint64_t writes) {
  constexpr auto store_order =
      Fences ? std::memory_order_relaxed : std::memory_order_release;
  constexpr auto load_order =
      Fences ? std::memory_order_relaxed : std::memory_order_acquire;

  seq_count<std::uint64_t, {}, Atom> seq;
  Atom<std::uint64_t> first{0};
  Atom<std::uint64_t> second{0};

  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= writes; ++i) {
      auto const begin = seq.write_begin();
      if constexpr (Fences) {
        std::atomic_thread_fence(std::memory_order_release);
      }
      first.store(i, store_order);
      second.store(i, store_order);
      seq.write_end(begin);
    }
  });

  std::uint64_t mismatches = 0;
  for (std::uint64_t value = 0; value != writes;) {
    auto const begin = seq.read_begin();
    value = first.load(load_order);
    auto const other = second.load(load_order);
    if constexpr (Fences) {
      std::atomic_thread_fence(std::memory_order_acquire);
    }
    if (seq.read_retry(begin)) {
      value = 0;
      continue;
    }
    mismatches += value != other;
    mismatches += value != begin.count();
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

/// Writer critical section i stores first = i unless 3 divides i, and stores
/// second = i only if 2 divides i, so sections that are odd multiples of 3
/// store nothing. Each successful reader critical section must see, for its
/// count k, the last i <= k that stored each value, or else 0.
template <template <typename> class Atom>
void run_partial_write_test(std::uint64_t writes) {
  seq_count<std::uint64_t, {}, Atom> seq;
  Atom<std::uint64_t> first{0};
  Atom<std::uint64_t> second{0};

  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= writes; ++i) {
      auto const begin = seq.write_begin();
      if (i % 3 != 0) {
        first.store(i, std::memory_order_release);
      }
      if (i % 2 == 0) {
        second.store(i, std::memory_order_release);
      }
      seq.write_end(begin);
    }
  });

  auto const last_first = [](std::uint64_t k) {
    return k == 0 || k % 3 != 0 ? k : k - 1;
  };
  auto const last_second = [](std::uint64_t k) { return k - k % 2; };

  std::uint64_t mismatches = 0;
  for (std::uint64_t count = 0; count != writes;) {
    auto const begin = seq.read_begin();
    auto const a = first.load(std::memory_order_acquire);
    auto const b = second.load(std::memory_order_acquire);
    if (seq.read_retry(begin)) {
      continue;
    }
    count = begin.count();
    mismatches += a != last_first(count);
    mismatches += b != last_second(count);
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

/// Adds batches of 1 to 4 values to a running count, using each batch's size
/// as its writer critical section's increment, and checks that each
/// successful reader critical section sees the running count of its stamp.
template <template <typename> class Atom>
void run_increment_test(std::uint64_t writes) {
  auto const batch = [](std::uint64_t i) { return i % 4 + 1; };
  std::uint64_t expected = 0;
  for (std::uint64_t i = 1; i <= writes; ++i) {
    expected += batch(i);
  }

  constexpr folly::seq_count_policy Policy{
      .step = folly::seq_count_step::arbitrary,
  };
  seq_count<std::uint64_t, Policy, Atom> seq;
  Atom<std::uint64_t> total{0};

  auto writer = deterministic_schedule::thread([&] {
    std::uint64_t sum = 0;
    for (std::uint64_t i = 1; i <= writes; ++i) {
      auto const begin = seq.write_begin();
      sum += batch(i);
      total.store(sum, std::memory_order_release);
      seq.write_end(begin, batch(i));
    }
  });

  std::uint64_t mismatches = 0;
  for (std::uint64_t value = 0; value != expected;) {
    auto const begin = seq.read_begin();
    value = total.load(std::memory_order_acquire);
    if (seq.read_retry(begin)) {
      value = 0;
      continue;
    }
    mismatches += value != begin.count();
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

constexpr std::uint64_t snapshot_writes =
    folly::kIsSanitizeThread ? 10'000 : 1'000'000;

} // namespace

TEST(AtomicSeqCountTest, SnapshotsWithReleaseAcquireData) {
  run_snapshot_test<std::atomic, false>(snapshot_writes);
}

TEST(AtomicSeqCountTest, SnapshotsWithFences) {
  run_snapshot_test<std::atomic, true>(snapshot_writes);
}

TEST(AtomicSeqCountTest, DeterministicSnapshots) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_snapshot_test<folly::test::DeterministicAtomic, false>(100);
  }
}

TEST(AtomicSeqCountTest, SnapshotsWithIncrements) {
  run_increment_test<std::atomic>(snapshot_writes);
}

TEST(AtomicSeqCountTest, DeterministicSnapshotsWithIncrements) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_increment_test<folly::test::DeterministicAtomic>(100);
  }
}

namespace {

template <folly::seq_count_step Step>
constexpr folly::seq_count_policy twin_policy{
    .storage = folly::seq_value_storage::twin, .step = Step};

template <folly::seq_sync_writers Writers>
void check_waiting_policy() {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{.writers = Writers};
  seq_count<std::uint32_t, Policy> seq;
  auto const options = folly::WaitOptions{}.spin_max(0ns);
  auto const first = seq.write_begin(options);
  std::atomic<bool> timed_out{false};
  std::uint32_t acquired{};
  std::thread waiter([&] {
    EXPECT_FALSE(seq.try_write_begin());
    EXPECT_FALSE(seq.try_write_begin_for(1ms, options));
    EXPECT_FALSE(seq.try_read_begin_for(1ms, options));
    timed_out.store(true, std::memory_order_release);
    auto const second = seq.write_begin(options);
    acquired = second.count();
    seq.write_end(second);
  });
  while (!timed_out.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  EXPECT_EQ(seq.load().to_raw(), first.to_raw() | 1u);
  seq.write_end(first);
  waiter.join();
  EXPECT_EQ(1u, acquired);
  EXPECT_EQ(2u, seq.read_begin_wait(options).count());
  auto const far = std::chrono::steady_clock::duration::max();
  auto const third = seq.try_write_begin_for(far, options);
  ASSERT_TRUE(third);
  EXPECT_EQ(2u, third->count());
  seq.write_end(*third);
}

struct wait_clock {
  using duration = std::chrono::nanoseconds;
  using rep = duration::rep;
  using period = duration::period;
  using time_point = std::chrono::time_point<wait_clock>;
  [[maybe_unused]] static constexpr bool is_steady = true;
  static inline unsigned samples = 0;
  static inline std::function<time_point()> sample;

  static time_point now() noexcept {
    ++samples;
    return sample ? sample() : time_point{duration{1}};
  }
};

template <folly::seq_sync_mm Mm, template <typename> class Atom>
void check_asymmetric_publication(std::uint64_t writes) {
  constexpr folly::seq_count_policy Policy{.mm = Mm};
  using count = seq_count<std::uint64_t, Policy, Atom>;
  static_assert(count::data_store_order == std::memory_order_relaxed);
  static_assert(count::data_load_order == std::memory_order_relaxed);
  count seq;
  Atom<std::uint64_t> data{0};
  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= writes; ++i) {
      auto const begin = seq.write_begin();
      data.store(i, count::data_store_order);
      seq.write_end(begin);
    }
  });
  std::uint64_t observed = 0;
  do {
    auto const begin = seq.read_begin();
    if (begin.busy()) {
      continue;
    }
    auto const value = data.load(count::data_load_order);
    if (!seq.read_retry(begin)) {
      EXPECT_EQ(begin.count(), value);
      observed = value;
    }
  } while (observed != writes);
  deterministic_schedule::join(writer);
}

} // namespace

using word = std::uintptr_t;

constexpr folly::seq_count_policy signal_solo_policy{
    .mm = folly::seq_sync_mm::signal};
using solo_seq_count = seq_count<word, signal_solo_policy>;

static_assert(sizeof(solo_seq_count) == sizeof(std::atomic<word>));
static_assert(alignof(solo_seq_count) == alignof(std::atomic<word>));
static_assert(std::is_standard_layout_v<solo_seq_count>);
static_assert(!std::is_copy_constructible_v<solo_seq_count>);
static_assert(!std::is_move_constructible_v<solo_seq_count>);
static_assert(!std::is_copy_assignable_v<solo_seq_count>);
constinit solo_seq_count signal_seq_constant_initialized;

namespace {

template <typename T>
struct observed_atomic {
  static constexpr bool is_always_lock_free =
      std::atomic<T>::is_always_lock_free;
  static inline unsigned reads = 0;
  static inline unsigned writes = 0;

  explicit observed_atomic(T value) noexcept : value_{value} {}

  T load(std::memory_order order) const noexcept {
    EXPECT_EQ(std::memory_order_relaxed, order);
    ++reads;
    return value_.load(order);
  }

  void store(T value, std::memory_order order) noexcept {
    EXPECT_EQ(std::memory_order_relaxed, order);
    ++writes;
    value_.store(value, order);
  }

 private:
  std::atomic<T> value_;
};

struct signal_state {
  solo_seq_count seq;
  std::atomic<word> first{0};
  std::atomic<word> second{0};
  std::atomic<word> observed_first{0};
  std::atomic<word> observed_second{0};
  std::atomic<word> observed_stamp{0};
  std::atomic<bool> failed{false};
  std::atomic<bool> done{false};
};

constinit signal_state solo_state;
static_assert(std::atomic<word>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

extern "C" void inspect_signal_state(int) {
  auto& state = solo_state;
  auto const begin = state.seq.read_begin();
  if (begin.busy()) {
    state.failed.store(true, std::memory_order_relaxed);
  } else {
    auto const first = state.first.load(std::memory_order_relaxed);
    auto const second = state.second.load(std::memory_order_relaxed);
    bool const failed = state.seq.read_retry(begin);
    state.failed.store(failed, std::memory_order_relaxed);
    if (!failed) {
      state.observed_first.store(first, std::memory_order_relaxed);
      state.observed_second.store(second, std::memory_order_relaxed);
      state.observed_stamp.store(begin.to_raw(), std::memory_order_relaxed);
    }
  }
  std::atomic_signal_fence(std::memory_order_release);
  state.done.store(true, std::memory_order_relaxed);
}

// The tests own SIGTERM during registration and send it only to this thread.
class signal_registration {
 public:
  using handler = decltype(inspect_signal_state);
  enum class result { error, blocked, installed };

  explicit signal_registration(handler* fn) noexcept {
#if defined(_WIN32)
    winHandler_ = fn;
    winPrevious_ = std::signal(SIGTERM, fn);
    if (winPrevious_ != SIG_ERR) {
      result_ = result::installed;
    }
#else
    sigset_t mask;
    if (pthread_sigmask(SIG_SETMASK, nullptr, &mask) != 0) {
      return;
    }
    auto const blocked = sigismember(&mask, SIGTERM);
    if (blocked != 0) {
      result_ = blocked == 1 ? result::blocked : result::error;
      return;
    }
    struct sigaction action{};
    action.sa_handler = fn;
    action.sa_flags = SA_RESTART;
    if (sigemptyset(&action.sa_mask) == 0 &&
        sigaction(SIGTERM, &action, &previous_) == 0) {
      result_ = result::installed;
    }
#endif
  }

  signal_registration(signal_registration const&) = delete;
  signal_registration(signal_registration&&) = delete;
  signal_registration& operator=(signal_registration const&) = delete;
  signal_registration& operator=(signal_registration&&) = delete;

  ~signal_registration() {
    if (result_ != result::installed) {
      return;
    }
#if defined(_WIN32)
    if (std::signal(SIGTERM, winPrevious_) == SIG_ERR) {
      std::abort();
    }
#else
    if (sigaction(SIGTERM, &previous_, nullptr) != 0) {
      std::abort();
    }
#endif
  }

  result status() const noexcept { return result_; }

  [[nodiscard]] int raise() const noexcept {
#if defined(_WIN32)
    // The Windows CRT can reset the handler on delivery.
    if (std::signal(SIGTERM, winHandler_) == SIG_ERR) {
      return -1;
    }
#endif
    return std::raise(SIGTERM);
  }

 private:
  result result_ = result::error;

#if defined(_WIN32)
  handler* winHandler_ = nullptr;
  handler* winPrevious_ = SIG_ERR;
#else
  struct sigaction previous_{};
#endif
};

void check_signal_snapshot(
    signal_registration const& registration,
    solo_seq_count::stamp_type base,
    bool failed,
    word first = 0,
    word second = 0,
    word count = 0) {
  auto& state = solo_state;
  state.done.store(false, std::memory_order_relaxed);
  ASSERT_EQ(0, registration.raise());
  // A successful send must be handled before restoring the old disposition.
  if (!state.done.load(std::memory_order_relaxed)) {
    std::abort();
  }
  std::atomic_signal_fence(std::memory_order_acquire);
  EXPECT_EQ(failed, state.failed.load(std::memory_order_relaxed));
  if (!failed) {
    EXPECT_EQ(first, state.observed_first.load(std::memory_order_relaxed));
    EXPECT_EQ(second, state.observed_second.load(std::memory_order_relaxed));
    auto const observed = solo_seq_count::stamp_type::from_raw(
        state.observed_stamp.load(std::memory_order_relaxed));
    EXPECT_EQ(count, observed.count_since(base));
  }
}

} // namespace

TEST(AtomicSignalSeqCountTest, OnlyRelaxedAccessesAndNoReaderPolling) {
  using atomic_type = observed_atomic<word>;
  seq_count<word, signal_solo_policy, observed_atomic> seq;
  seq.write_end(seq.write_begin());
  atomic_type::reads = 0;
  atomic_type::writes = 0;
  auto const begin = seq.read_begin();
  EXPECT_EQ(1, atomic_type::reads);
  EXPECT_FALSE(seq.read_retry(begin));
  EXPECT_EQ(2, atomic_type::reads);
  EXPECT_EQ(0, atomic_type::writes);

  auto const write = seq.write_begin();
  auto const busy = seq.read_begin();
  atomic_type::reads = 0;
  atomic_type::writes = 0;
  EXPECT_TRUE(seq.read_retry(busy));
  EXPECT_EQ(0, atomic_type::reads);
  EXPECT_EQ(0, atomic_type::writes);
  seq.write_end(write);
}

TEST(AtomicSignalSeqCountTest, SignalReadsCommittedPartialAndEmptyWrites) {
  signal_registration registration(inspect_signal_state);
  if (registration.status() == signal_registration::result::blocked) {
    GTEST_SKIP() << "SIGTERM is blocked on the test thread";
  }
  ASSERT_EQ(signal_registration::result::installed, registration.status());
  auto& state = solo_state;
  auto const base = state.seq.load();
  state.first.store(0, std::memory_order_relaxed);
  state.second.store(0, std::memory_order_relaxed);
  check_signal_snapshot(registration, base, false);

  auto const first = state.seq.write_begin();
  check_signal_snapshot(registration, base, true);
  state.first.store(1, std::memory_order_relaxed);
  check_signal_snapshot(registration, base, true);
  state.second.store(1, std::memory_order_relaxed);
  check_signal_snapshot(registration, base, true);
  state.seq.write_end(first);
  check_signal_snapshot(registration, base, false, 1, 1, 1);

  auto const partial = state.seq.write_begin();
  state.first.store(2, std::memory_order_relaxed);
  state.seq.write_end(partial);
  check_signal_snapshot(registration, base, false, 2, 1, 2);
  state.seq.write_end(state.seq.write_begin());
  check_signal_snapshot(registration, base, false, 2, 1, 3);
}

#if !defined(_WIN32)

TEST(AtomicSignalSeqCountTest, AsynchronousSignalOnTheWriterThread) {
  signal_registration registration(inspect_signal_state);
  if (registration.status() == signal_registration::result::blocked) {
    GTEST_SKIP() << "SIGTERM is blocked on the test thread";
  }
  ASSERT_EQ(signal_registration::result::installed, registration.status());
  auto& state = solo_state;
  state.second.store(0, std::memory_order_relaxed);
  auto const target = pthread_self();
  auto const deliver = [&] {
    state.done.store(false, std::memory_order_relaxed);
    int error = 0;
    std::thread sender([&] { error = pthread_kill(target, SIGTERM); });
    sender.join();
    ASSERT_EQ(0, error);
    auto const deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!state.done.load(std::memory_order_relaxed) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    // The send succeeded. Do not restore the old disposition on timeout.
    if (!state.done.load(std::memory_order_relaxed)) {
      std::abort();
    }
    std::atomic_signal_fence(std::memory_order_acquire);
  };

  auto const begin = state.seq.write_begin();
  state.first.store(1, std::memory_order_relaxed);
  deliver();
  state.second.store(1, std::memory_order_relaxed);
  state.seq.write_end(begin);
  if (HasFatalFailure()) {
    return;
  }
  EXPECT_TRUE(state.failed.load(std::memory_order_relaxed));
  ASSERT_NO_FATAL_FAILURE(deliver());
  EXPECT_FALSE(state.failed.load(std::memory_order_relaxed));
  EXPECT_EQ(1, state.observed_first.load(std::memory_order_relaxed));
  EXPECT_EQ(1, state.observed_second.load(std::memory_order_relaxed));
  auto const observed = solo_seq_count::stamp_type::from_raw(
      state.observed_stamp.load(std::memory_order_relaxed));
  EXPECT_EQ(1, observed.count_since(begin));
}

extern "C" void inspect_prior_signal(int, siginfo_t*, void*) {}

TEST(AtomicSignalSeqCountTest, PosixSignalRegistrationRestoresAction) {
  sigset_t signal;
  ASSERT_EQ(0, sigemptyset(&signal));
  ASSERT_EQ(0, sigaddset(&signal, SIGTERM));
  sigset_t original_mask;
  ASSERT_EQ(0, pthread_sigmask(SIG_SETMASK, nullptr, &original_mask));
  if (sigismember(&original_mask, SIGTERM) == 1) {
    GTEST_SKIP() << "SIGTERM is blocked on the test thread";
  }

  ASSERT_EQ(0, pthread_sigmask(SIG_BLOCK, &signal, nullptr));
  {
    signal_registration blocked(inspect_signal_state);
    EXPECT_EQ(signal_registration::result::blocked, blocked.status());
  }
  ASSERT_EQ(0, pthread_sigmask(SIG_SETMASK, &original_mask, nullptr));

  struct sigaction action{};
  action.sa_sigaction = inspect_prior_signal;
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  ASSERT_EQ(0, sigemptyset(&action.sa_mask));
  ASSERT_EQ(0, sigaddset(&action.sa_mask, SIGINT));
  struct sigaction original_action{};
  ASSERT_EQ(0, sigaction(SIGTERM, &action, &original_action));

  // Scope fatal assertions so the signal action and mask are always restored.
  [&] {
    struct sigaction expected{};
    ASSERT_EQ(0, sigaction(SIGTERM, nullptr, &expected));
    {
      signal_registration registration(inspect_signal_state);
      ASSERT_EQ(signal_registration::result::installed, registration.status());
    }
    struct sigaction restored{};
    ASSERT_EQ(0, sigaction(SIGTERM, nullptr, &restored));
    ASSERT_EQ(expected.sa_flags, restored.sa_flags);
    EXPECT_EQ(expected.sa_sigaction, restored.sa_sigaction);
    EXPECT_EQ(1, sigismember(&restored.sa_mask, SIGINT));
  }();

  if (sigaction(SIGTERM, &original_action, nullptr) != 0) {
    std::abort();
  }
}

#endif

namespace {

constexpr folly::seq_count_policy signal_twin_policy{
    .mm = folly::seq_sync_mm::signal,
    .storage = folly::seq_value_storage::twin,
    .step = folly::seq_count_step::unit};

struct twin_signal_state {
  folly::seq_count<word, signal_twin_policy> seq;
  std::atomic<word> slots[2][2]{};
  std::atomic<word> first{0};
  std::atomic<word> second{0};
  std::atomic<word> count{0};
  std::atomic<bool> accepted{false};
};

constinit twin_signal_state twin_state;

extern "C" void inspect_signal_twin(int) {
  auto& state = twin_state;
  auto const begin = state.seq.read_begin();
  auto const first =
      state.slots[begin.slot()][0].load(std::memory_order_relaxed);
  auto const second =
      state.slots[begin.slot()][1].load(std::memory_order_relaxed);
  if (!state.seq.read_retry(begin)) {
    state.first.store(first, std::memory_order_relaxed);
    state.second.store(second, std::memory_order_relaxed);
    state.count.store(begin.count(), std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_release);
    state.accepted.store(true, std::memory_order_relaxed);
  }
}

} // namespace

TEST(AtomicSignalSeqCountTest, PolicyTwinSurvivesInterruptedSlotReplacement) {
  signal_registration registration(inspect_signal_twin);
  if (registration.status() == signal_registration::result::blocked) {
    GTEST_SKIP() << "SIGTERM is blocked on the test thread";
  }
  ASSERT_EQ(signal_registration::result::installed, registration.status());
  auto& state = twin_state;
  auto const first = state.seq.write_begin();
  state.slots[first.next_slot()][0].store(11, std::memory_order_relaxed);
  state.slots[first.next_slot()][1].store(22, std::memory_order_relaxed);
  state.seq.write_end(first);
  auto const second = state.seq.write_begin();
  state.slots[second.next_slot()][0].store(33, std::memory_order_relaxed);
  state.accepted.store(false, std::memory_order_relaxed);
  auto const result = registration.raise();
  state.slots[second.next_slot()][1].store(44, std::memory_order_relaxed);
  state.seq.write_end(second);
  ASSERT_EQ(0, result);
  if (!state.accepted.load(std::memory_order_relaxed)) {
    std::abort();
  }
  std::atomic_signal_fence(std::memory_order_acquire);
  EXPECT_EQ(11u, state.first.load(std::memory_order_relaxed));
  EXPECT_EQ(22u, state.second.load(std::memory_order_relaxed));
  EXPECT_EQ(second.count(), state.count.load(std::memory_order_relaxed));
}

TEST(AtomicSeqCountTest, UnitTwinRetainsSlotThroughTheNextPublication) {
  seq_count<std::uint8_t, twin_policy<folly::seq_count_step::unit>> seq;
  for (int i = 0; i < 127; ++i) {
    complete_write(seq);
  }
  auto const before = seq.read_begin();
  EXPECT_EQ(1u, before.slot());
  auto const writer = seq.write_begin();
  EXPECT_EQ(0u, writer.next_slot());
  EXPECT_FALSE(seq.read_retry(before));
  EXPECT_EQ(1u, seq.read_begin().slot());
  seq.write_end(writer);
  EXPECT_EQ(0u, seq.load().count());
  EXPECT_EQ(0u, seq.load().slot());
  EXPECT_EQ(1u, seq.load().count_since(before));
  EXPECT_FALSE(seq.read_retry(before));
  auto const overwrite = seq.write_begin();
  EXPECT_EQ(before.slot(), overwrite.next_slot());
  EXPECT_TRUE(seq.read_retry(before));
  seq.write_end(overwrite);
}

TEST(AtomicSeqCountTest, ArbitraryTwinFlipsTheSlotForEvenSteps) {
  seq_count<std::uint8_t, twin_policy<folly::seq_count_step::arbitrary>> seq;
  seq.write_end(seq.write_begin(), 63);
  auto const before = seq.read_begin();
  auto const writer = seq.write_begin();
  EXPECT_FALSE(seq.read_retry(before));
  seq.write_end(writer, 2);
  EXPECT_EQ(writer.next_slot(), seq.load().slot());
  EXPECT_NE(before.slot(), seq.load().slot());
  EXPECT_EQ(1u, seq.load().count());
  EXPECT_EQ(2u, seq.load().count_since(before));
  EXPECT_TRUE(seq.read_retry(before));
}

TEST(AtomicSeqCountTest, SpinWriterAndReaderWaitOptions) {
  check_waiting_policy<folly::seq_sync_writers::spin>();
}

TEST(AtomicSeqCountTest, ParkedWriterAndReaderWaitOptions) {
  check_waiting_policy<folly::seq_sync_writers::block>();
}

TEST(AtomicSeqCountTest, TimedBeginTriesBeforeCheckingDeadline) {
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::spin,
  };
  seq_count<std::uint32_t, Policy> seq;
  wait_clock::samples = 0;
  auto const expired = wait_clock::time_point{};
  auto const reader = seq.try_read_begin_until(expired);
  ASSERT_TRUE(reader);
  EXPECT_EQ(0u, reader->count());
  auto const writer = seq.try_write_begin_until(expired);
  ASSERT_TRUE(writer);
  seq.write_end(*writer);
  EXPECT_EQ(0u, wait_clock::samples);
}

TEST(AtomicSeqCountTest, NonpositiveTimeoutStillTriesOnce) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::block,
  };
  seq_count<std::uint32_t, Policy> seq;
  EXPECT_TRUE(seq.try_read_begin_for(-1ns));
  auto const writer = seq.try_write_begin_for(0ns);
  ASSERT_TRUE(writer);
  EXPECT_FALSE(seq.try_read_begin_for(0ns));
  EXPECT_FALSE(seq.try_write_begin_for(-1ns));
  seq.write_end(*writer);
  auto const reader = seq.try_read_begin_for(0ns);
  ASSERT_TRUE(reader);
  EXPECT_EQ(1u, reader->count());
}

TEST(AtomicSeqCountTest, TimedRetriesDoNotTryAfterObservedExpiry) {
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::spin,
  };
  using counter = seq_count<std::uint32_t, Policy>;
  auto const expired = wait_clock::time_point{};
  auto const check = [&](auto attempt) {
    counter seq;
    auto const owner = seq.write_begin();
    bool published = false;
    wait_clock::sample = [&] {
      if (!published) {
        seq.write_end(owner);
        published = true;
      }
      return wait_clock::time_point{wait_clock::duration{1}};
    };
    // The first attempt misses. The clock sample runs the publication,
    // but reports an expired deadline before the next attempt.
    auto const result = attempt(seq, expired);
    wait_clock::sample = {};
    EXPECT_TRUE(published);
    EXPECT_FALSE(result);
  };
  check([](counter& seq, auto deadline) {
    return seq.try_read_begin_until(deadline);
  });
  check([](counter& seq, auto deadline) {
    return seq.try_write_begin_until(deadline);
  });
}

namespace {

template <typename T>
struct publish_observing_atomic : folly::test::DeterministicAtomic<T> {
  using base = folly::test::DeterministicAtomic<T>;
  using base::base;
  static inline T prior{};

  T exchange(T value, std::memory_order order) noexcept {
    return prior = base::exchange(value, order);
  }
};

} // namespace

TEST(AtomicSeqCountTest, ExpiredParkDoesNotMarkWaiters) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::block,
  };
  using counter = seq_count<std::uint32_t, Policy, publish_observing_atomic>;
  using stamp = counter::stamp_type;
  counter seq;
  auto const writer = seq.write_begin();
  // The retry sees time remaining; the park's own check sees expiry.
  wait_clock::samples = 0;
  wait_clock::sample = [] {
    return wait_clock::time_point{wait_clock::samples == 1 ? 0ns : 1ns};
  };
  auto const result = seq.try_read_begin_until(
      wait_clock::time_point{1ns}, folly::WaitOptions{}.spin_max(0ns));
  wait_clock::sample = {};
  seq.write_end(writer);
  EXPECT_FALSE(result);
  EXPECT_GE(wait_clock::samples, 2u);
  EXPECT_EQ(
      0u, publish_observing_atomic<std::uint32_t>::prior & stamp::waiters_mask);
}

TEST(AtomicSeqCountTest, MaximumDeadlineRemainsFinite) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::block,
  };
  seq_count<std::uint32_t, Policy> seq;
  auto const writer = seq.write_begin();
  auto const max = wait_clock::time_point::max();
  wait_clock::samples = 0;
  wait_clock::sample = [&] {
    return wait_clock::samples <= 2 ? max - 1ns : max;
  };
  auto const result =
      seq.try_read_begin_until(max, folly::WaitOptions{}.spin_max(0ns));
  wait_clock::sample = {};
  seq.write_end(writer);
  EXPECT_FALSE(result);
  EXPECT_GE(wait_clock::samples, 2u);
}

TEST(AtomicSeqCountTest, FarFutureMixedDurationDeadlineDoesNotOverflow) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::block,
  };
  seq_count<std::uint32_t, Policy> seq;
  auto const writer = seq.write_begin();
  auto const far = std::chrono::time_point<wait_clock, std::chrono::seconds>{
      std::chrono::seconds::max() - 1s};
  wait_clock::samples = 0;
  wait_clock::sample = [&] {
    if (wait_clock::samples == 2) {
      seq.write_end(writer);
    }
    return wait_clock::time_point{1ns};
  };
  auto const result =
      seq.try_write_begin_until(far, folly::WaitOptions{}.spin_max(0ns));
  wait_clock::sample = {};
  ASSERT_TRUE(result);
  EXPECT_EQ(1u, result->count());
  seq.write_end(*result);
}

TEST(AtomicSeqCountTest, MaximumSpinBudgetDoesNotOverflow) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy Policy{
      .writers = folly::seq_sync_writers::spin,
  };
  seq_count<std::uint32_t, Policy> seq;
  auto const writer = seq.write_begin();
  auto const timeout = seq.try_read_begin_for(
      1ms, folly::WaitOptions{}.spin_max(std::chrono::nanoseconds::max()));
  seq.write_end(writer);
  EXPECT_FALSE(timeout);
}

TEST(AtomicSeqCountTest, ReadersLightPublication) {
  check_asymmetric_publication<
      folly::seq_sync_mm::asymmetric_thread_favor_reads,
      std::atomic>(1024);
}

TEST(AtomicSeqCountTest, WritersLightPublication) {
  check_asymmetric_publication<
      folly::seq_sync_mm::asymmetric_thread_favor_writes,
      std::atomic>(1024);
}

TEST(AtomicSeqCountTest, DeterministicAsymmetricPublication) {
  deterministic_schedule sched(deterministic_schedule::uniform(0));
  check_asymmetric_publication<
      folly::seq_sync_mm::asymmetric_thread_favor_reads,
      folly::test::DeterministicAtomic>(100);
  check_asymmetric_publication<
      folly::seq_sync_mm::asymmetric_thread_favor_writes,
      folly::test::DeterministicAtomic>(100);
}

TEST(AtomicSeqCountTest, SnapshotsWithPartialWrites) {
  run_partial_write_test<std::atomic>(snapshot_writes);
}

TEST(AtomicSeqCountTest, DeterministicSnapshotsWithPartialWrites) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_partial_write_test<folly::test::DeterministicAtomic>(100);
  }
}

namespace {

using uint64_sync = seq_synchronized<std::uint64_t>;

constexpr auto word_size = sizeof(std::uintptr_t);
constexpr auto payload_words =
    (sizeof(std::uint64_t) + word_size - 1) / word_size;

static_assert(sizeof(uint64_sync) == (payload_words + 1) * word_size);
static_assert(alignof(uint64_sync) == alignof(std::uintptr_t));

struct empty_value {
  explicit constexpr empty_value(int) noexcept {}

  friend bool operator==(empty_value, empty_value) = default;
};

constexpr folly::seq_count_policy empty_twin_policy{
    .storage = folly::seq_value_storage::twin,
};
using empty_sync = seq_synchronized<empty_value>;
using empty_twin_sync = seq_synchronized<empty_value, empty_twin_policy>;
static_assert(empty_sync::slot_words == 0 && empty_twin_sync::slot_words == 0);
#if __has_cpp_attribute(no_unique_address) || \
    __has_cpp_attribute(msvc::no_unique_address)
static_assert(sizeof(empty_sync) == sizeof(seq_count<std::uintptr_t>));
static_assert(
    sizeof(empty_twin_sync) ==
    sizeof(seq_count<std::uintptr_t, empty_twin_policy>));
static_assert(sizeof(empty_sync::snapshot) == sizeof(empty_sync::stamp_type));
#endif

/// Four words with one value.
struct uniform {
  std::uint64_t field[4]{};

  static uniform of(std::uint64_t value) {
    uniform result;
    std::fill(std::begin(result.field), std::end(result.field), value);
    return result;
  }

  bool all(std::uint64_t value) const {
    return std::all_of(std::begin(field), std::end(field), [&](auto f) {
      return f == value;
    });
  }
};

/// Twelve bytes, filling no whole number of words on 64-bit platforms.
struct three_halves {
  std::uint32_t a{};
  std::uint32_t b{};
  std::uint32_t c{};

  friend bool operator==(three_halves const&, three_halves const&) = default;
};

struct misleading_copy {
  std::uint64_t value;

  explicit misleading_copy(std::uint64_t v) noexcept : value{v} {}
  misleading_copy(misleading_copy const&) = default;
  misleading_copy& operator=(misleading_copy const&) = default;
  template <typename U>
    requires std::is_same_v<U, misleading_copy>
  explicit misleading_copy(U&&) noexcept : value{0} {}

  misleading_copy const* operator&() const noexcept { return nullptr; }
};

template <typename Sync>
concept has_try_load = requires(Sync const& sync) { sync.try_load(); };

template <typename Sync>
concept has_spin_only_load = requires(Sync const& sync) {
  sync.load(folly::seq_spin_only);
};

static_assert(!has_try_load<seq_synchronized<misleading_copy>>);
static_assert(!has_spin_only_load<seq_synchronized<int, signal_solo_policy>>);
static_assert(requires(uint64_sync const& sync) { sync.load({}); });

template <typename T>
struct busy_observing_atomic : std::atomic<T> {
  using std::atomic<T>::atomic;
  static inline thread_local std::latch* observed_busy = nullptr;

  T load(std::memory_order order) const noexcept {
    auto const raw = std::atomic<T>::load(order);
    if (observed_busy && seq_count_stamp<T>::from_raw(raw).busy()) {
      observed_busy->count_down();
      observed_busy = nullptr;
    }
    return raw;
  }
};

constexpr folly::seq_count_policy try_only_policy{
    .writers = folly::seq_sync_writers::fail};
constexpr folly::seq_count_policy try_only_twin_policy{
    .writers = folly::seq_sync_writers::fail,
    .storage = folly::seq_value_storage::twin,
    .step = folly::seq_count_step::arbitrary};

template <typename Seq>
concept has_try_only_acquisition = requires(Seq& seq) {
  seq.try_write_begin();
} && !requires(Seq& seq) { seq.write_begin(); } && !requires(Seq& seq) {
  seq.try_write_begin_for(std::chrono::seconds{1});
} && !requires(Seq& seq) {
  seq.try_write_begin_until(wait_clock::time_point{});
};

static_assert(has_try_only_acquisition<seq_count<word, try_only_policy>>);
static_assert(has_try_only_acquisition<seq_count<word, try_only_twin_policy>>);

template <typename Sync>
consteval bool has_try_only_store() {
  using value = typename Sync::value_type;
  auto const update = [](value&) noexcept {};
  return requires(Sync& sync, value const& v) {
    sync.try_store(v);
  } && !requires(Sync& sync, value const& v) {
    sync.store(v);
  } && !requires(Sync& sync) {
    sync.update(update);
  } && !requires(Sync& sync, value const& v) {
    sync.try_store_for(v, std::chrono::seconds{1});
  } && !requires(Sync& sync, value const& v) {
    sync.try_store_until(v, wait_clock::time_point{});
  };
}

static_assert(has_try_only_store<seq_synchronized<word, try_only_policy>>());
static_assert(
    has_try_only_store<seq_synchronized<word, try_only_twin_policy>>());

template <typename T>
struct pausing_store_atomic : std::atomic<T> {
  using std::atomic<T>::atomic;
  static inline thread_local std::latch* entered = nullptr;
  static inline thread_local std::latch* finish = nullptr;

  void store(T value, std::memory_order order) noexcept {
    if (auto* const pause = std::exchange(entered, nullptr)) {
      pause->count_down();
      finish->wait();
    }
    std::atomic<T>::store(value, order);
  }
};

/// Stores uniform values and checks that each load() sees one as of its
/// stamp's count.
template <template <typename> class Atom>
void run_sync_load_test(std::uint64_t writes) {
  seq_synchronized<uniform, {}, Atom> sync;

  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= writes; ++i) {
      sync.store(uniform::of(i));
    }
  });

  std::uint64_t mismatches = 0;
  for (std::uint64_t count = 0; count != writes;) {
    auto const [value, stamp] = sync.load();
    count = stamp.count();
    mismatches += !value.all(count);
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

/// Writes a plain slot before each store(), and checks that each load() sees
/// the slot of the store() whose value it returns: load() synchronizes with
/// that store().
template <template <typename> class Atom>
void run_sync_publish_test(std::uint64_t writes) {
  seq_synchronized<std::uint64_t, {}, Atom> sync;
  std::vector<std::uint64_t> slots(writes + 1);

  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= writes; ++i) {
      slots[i] = i;
      sync.store(i);
    }
  });

  std::uint64_t mismatches = 0;
  for (std::uint64_t value = 0; value != writes;) {
    value = sync.load().value;
    mismatches += slots[value] != value;
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

/// Adds batches of 1 to 4 values, each 2, to a running sum, with each batch's
/// size as its store()'s increment, and checks that each load() sees a sum of
/// twice its stamp's count.
template <template <typename> class Atom>
void run_sync_batch_test(std::uint64_t batches) {
  auto const batch = [](std::uint64_t i) { return i % 4 + 1; };
  std::uint64_t expected = 0;
  for (std::uint64_t i = 1; i <= batches; ++i) {
    expected += batch(i);
  }

  constexpr folly::seq_count_policy Policy{
      .step = folly::seq_count_step::arbitrary,
  };
  seq_synchronized<std::uint64_t, Policy, Atom> sum;

  auto writer = deterministic_schedule::thread([&] {
    for (std::uint64_t i = 1; i <= batches; ++i) {
      sum.store(sum.unsynchronized_load() + 2 * batch(i), batch(i));
    }
  });

  std::uint64_t mismatches = 0;
  for (std::uint64_t count = 0; count != expected;) {
    auto const [value, stamp] = sum.load();
    count = stamp.count();
    mismatches += value != 2 * count;
  }

  deterministic_schedule::join(writer);
  EXPECT_EQ(0, mismatches);
}

} // namespace

TEST(AtomicSeqCountSyncTest, StoreThenLoad) {
  constexpr three_halves expected_value{1, 2, 3};
  seq_synchronized<three_halves> sync;
  EXPECT_EQ(three_halves{}, sync.load().value);
  EXPECT_EQ(0, sync.load().stamp.count());

  sync.store(expected_value);
  auto const [value, stamp] = sync.load();
  EXPECT_EQ(expected_value, value);
  EXPECT_EQ(1, stamp.count());
  EXPECT_EQ(stamp, sync.stamp());
  EXPECT_EQ(expected_value, sync.unsynchronized_load());
}

TEST(AtomicSeqCountSyncTest, ConstructWithValue) {
  constexpr three_halves expected_value{4, 5, 6};
  seq_synchronized<three_halves> sync{expected_value};
  auto const [value, stamp] = sync.load();
  EXPECT_EQ(expected_value, value);
  EXPECT_EQ(0, stamp.count());
}

TEST(AtomicSeqCountSyncTest, EmptyValuePublishesWithoutPayload) {
  constexpr empty_value value{0};
  empty_sync sync{value};
  EXPECT_EQ(0u, sync.load().stamp.count());

  sync.store(value);
  auto const stored = sync.try_load();
  ASSERT_TRUE(stored);
  EXPECT_EQ(value, stored->value);
  EXPECT_EQ(1u, stored->stamp.count());

  bool called = false;
  sync.update([&](empty_value&) noexcept { called = true; });
  EXPECT_TRUE(called);
  EXPECT_EQ(value, sync.unsynchronized_load());
  EXPECT_EQ(2u, sync.load().stamp.count());
}

TEST(AtomicSeqCountSyncTest, EmptyTwinValuePublishesWithoutPayload) {
  constexpr empty_value value{0};
  empty_twin_sync sync{value};
  auto const initial = sync.stamp();

  sync.store(value);
  auto const stored = sync.try_load();
  ASSERT_TRUE(stored);
  EXPECT_EQ(value, stored->value);
  EXPECT_EQ(1u, stored->stamp.count_since(initial));
  EXPECT_NE(initial.slot(), stored->stamp.slot());
  EXPECT_EQ(value, sync.unsynchronized_load());
}

TEST(AtomicSeqCountSyncTest, Loads) {
  run_sync_load_test<std::atomic>(snapshot_writes);
}

TEST(AtomicSeqCountSyncTest, LoadSynchronizesWithStore) {
  run_sync_publish_test<std::atomic>(snapshot_writes);
}

TEST(AtomicSeqCountSyncTest, DeterministicLoads) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_sync_load_test<folly::test::DeterministicAtomic>(100);
  }
}

TEST(AtomicSeqCountSyncTest, DeterministicLoadSynchronizesWithStore) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_sync_publish_test<folly::test::DeterministicAtomic>(100);
  }
}

TEST(AtomicSeqCountSyncTest, StoreAddsIncrement) {
  constexpr folly::seq_count_policy Policy{
      .step = folly::seq_count_step::arbitrary,
  };
  seq_synchronized<std::int64_t, Policy> sync;
  sync.store(10, 4);
  EXPECT_EQ(4, sync.load().stamp.count());

  sync.store(12);
  auto const [value, stamp] = sync.load();
  EXPECT_EQ(12, value);
  EXPECT_EQ(5, stamp.count());
}

TEST(AtomicSeqCountSyncTest, Batches) {
  run_sync_batch_test<std::atomic>(snapshot_writes);
}

TEST(AtomicSeqCountSyncTest, DeterministicBatches) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    deterministic_schedule sched(deterministic_schedule::uniform(seed));
    run_sync_batch_test<folly::test::DeterministicAtomic>(100);
  }
}

TEST(AtomicSeqCountSyncTest, CopiesTheValueWithoutUsingOverloadedAddress) {
  misleading_copy const initial{1};
  ASSERT_EQ(nullptr, &initial);
  seq_synchronized<misleading_copy> sync{initial};
  sync.store(misleading_copy{2});
  auto const loaded = sync.load();
  EXPECT_EQ(2u, loaded.value.value);
  EXPECT_EQ(1u, loaded.stamp.count());
}

TEST(AtomicSeqCountSyncTest, UnitTwinReadsWhileWriterIsPaused) {
  constexpr folly::seq_count_policy policy{
      .storage = folly::seq_value_storage::twin};
  using sync_type = seq_synchronized<three_halves, policy>;
  static_assert(
      sync_type::slot_words * sizeof(std::uintptr_t) >= sizeof(three_halves));
  constexpr three_halves initial{4, 5, 6};
  constexpr three_halves updated{7, 8, 9};
  sync_type sync{initial};
  std::latch entered{1};
  std::latch finish{1};
  std::thread writer([&] {
    sync.update([&](three_halves& value) noexcept {
      value = updated;
      entered.count_down();
      finish.wait();
    });
  });
  entered.wait();
  EXPECT_TRUE(sync.stamp().busy());
  auto const during = sync.try_load();
  EXPECT_TRUE(during);
  if (during) {
    EXPECT_EQ(initial, during->value);
    EXPECT_EQ(0u, during->stamp.count());
    EXPECT_FALSE(during->stamp.busy());
  }
  finish.count_down();
  writer.join();
  auto const after = sync.load();
  EXPECT_EQ(updated, after.value);
  EXPECT_EQ(1u, after.stamp.count());
}

TEST(AtomicSeqCountSyncTest, SpinOnlyLoadRetriesABusySoloStamp) {
  constexpr three_halves updated{4, 5, 6};
  seq_synchronized<three_halves, {}, busy_observing_atomic> sync;
  std::latch entered{1};
  std::latch observed_busy{1};
  std::thread writer([&] {
    sync.update([&](three_halves& value) noexcept {
      value = updated;
      entered.count_down();
      observed_busy.wait();
    });
  });

  entered.wait();
  busy_observing_atomic<std::uintptr_t>::observed_busy = &observed_busy;
  auto const loaded = sync.load(folly::seq_spin_only);
  writer.join();
  EXPECT_EQ(updated, loaded.value);
  EXPECT_EQ(1u, loaded.stamp.count());
}

TEST(AtomicSeqCountTest, TryOnlyWriterRejectsBusyCounter) {
  seq_count<word, try_only_policy> seq;
  auto const begin = seq.try_write_begin();
  ASSERT_TRUE(begin);
  EXPECT_FALSE(seq.try_write_begin());
  EXPECT_TRUE(seq.load().busy());
  seq.write_end(*begin);
  auto const next = seq.try_write_begin();
  ASSERT_TRUE(next);
  EXPECT_EQ(1u, next->count());
  seq.write_end(*next);
}

TEST(AtomicSeqCountSyncTest, TryOnlyStoreRejectsPausedWriter) {
  constexpr three_halves initial{1, 2, 3};
  constexpr three_halves first{4, 5, 6};
  constexpr three_halves second{7, 8, 9};
  seq_synchronized<three_halves, try_only_twin_policy, pausing_store_atomic>
      sync{initial};
  std::latch entered{1};
  std::latch finish{1};
  std::thread writer([&] {
    pausing_store_atomic<word>::entered = &entered;
    pausing_store_atomic<word>::finish = &finish;
    EXPECT_TRUE(sync.try_store(first, 2));
  });

  entered.wait();
  EXPECT_FALSE(sync.try_store(second, 3));
  auto const during = sync.try_load();
  EXPECT_TRUE(during);
  if (during) {
    EXPECT_EQ(initial, during->value);
    EXPECT_EQ(0u, during->stamp.count());
  }
  finish.count_down();
  writer.join();

  auto const after = sync.load();
  EXPECT_EQ(first, after.value);
  EXPECT_EQ(2u, after.stamp.count());
  EXPECT_TRUE(sync.try_store(second, 3));
  auto const last = sync.load();
  EXPECT_EQ(second, last.value);
  EXPECT_EQ(5u, last.stamp.count());
}

TEST(AtomicSeqCountSyncTest, TimedStoreAndLoadTryBeforeWaiting) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy policy{
      .writers = folly::seq_sync_writers::spin,
      .step = folly::seq_count_step::unit};
  seq_synchronized<std::uint64_t, policy> sync{1};
  EXPECT_TRUE(sync.try_store_for(2, 0ns));
  auto const relative = sync.try_load_for(0ns);
  ASSERT_TRUE(relative);
  EXPECT_EQ(2u, relative->value);
  EXPECT_EQ(1u, relative->stamp.count());

  wait_clock::samples = 0;
  auto const expired = wait_clock::time_point{};
  EXPECT_TRUE(sync.try_store_until(3, expired));
  auto const absolute = sync.try_load_until(expired);
  ASSERT_TRUE(absolute);
  EXPECT_EQ(3u, absolute->value);
  EXPECT_EQ(2u, absolute->stamp.count());
  EXPECT_EQ(0u, wait_clock::samples);
}

TEST(AtomicSeqCountSyncTest, ParkedSoloTimeoutsDoNotPublish) {
  using namespace std::chrono_literals;
  constexpr folly::seq_count_policy policy{
      .writers = folly::seq_sync_writers::block,
      .step = folly::seq_count_step::arbitrary};
  seq_synchronized<std::uint64_t, policy> sync{1};
  auto const options = folly::WaitOptions{}.spin_max(0ns);
  std::latch entered{1};
  std::latch finish{1};
  std::thread writer([&] {
    sync.update(
        [&](std::uint64_t& value) noexcept {
          value = 2;
          entered.count_down();
          finish.wait();
        },
        2,
        options);
  });
  entered.wait();
  EXPECT_FALSE(sync.try_store(3));
  EXPECT_FALSE(sync.try_store_for(3, 0ns, 1, options));
  EXPECT_FALSE(sync.try_load_for(0ns, options));
  EXPECT_FALSE(sync.try_store_for(3, 1ms, 1, options));
  EXPECT_FALSE(sync.try_load_for(1ms, options));
  EXPECT_EQ(0u, sync.stamp().count());
  finish.count_down();
  writer.join();
  auto const after = sync.load(options);
  EXPECT_EQ(2u, after.value);
  EXPECT_EQ(2u, after.stamp.count());
}

namespace {

template <folly::seq_sync_writers Writers>
void check_twin_updates() {
  constexpr folly::seq_count_policy policy{
      .writers = Writers,
      .storage = folly::seq_value_storage::twin,
      .step = folly::seq_count_step::arbitrary};
  constexpr std::uint64_t updates = 1024;
  constexpr std::uint64_t expected_count = 4 * updates;
  seq_synchronized<uniform, policy> sync;
  auto const writer = [&] {
    for (std::uint64_t i = 0; i < updates; ++i) {
      sync.update(
          [](uniform& value) noexcept {
            value = uniform::of(value.field[0] + 2);
          },
          2);
    }
  };
  std::thread first(writer);
  std::thread second(writer);
  for (std::uint64_t count = 0; count != expected_count;) {
    auto const snapshot = sync.load();
    count = snapshot.stamp.count();
    EXPECT_TRUE(snapshot.value.all(count));
  }
  first.join();
  second.join();
  EXPECT_EQ(expected_count, sync.load().stamp.count());
}

} // namespace

TEST(AtomicSeqCountSyncTest, SpinTwinSerializesUpdates) {
  check_twin_updates<folly::seq_sync_writers::spin>();
}

TEST(AtomicSeqCountSyncTest, ParkedTwinSerializesUpdates) {
  check_twin_updates<folly::seq_sync_writers::block>();
}

TEST(AtomicSeqCountSyncTest, SignalPolicyReadsTheCompletedTwinSlot) {
  constexpr folly::seq_count_policy policy{
      .mm = folly::seq_sync_mm::signal,
      .storage = folly::seq_value_storage::twin,
      .step = folly::seq_count_step::unit};
  seq_synchronized<three_halves, policy> sync{{1, 2, 3}};
  sync.update([&](three_halves& value) noexcept {
    auto const during = sync.load();
    EXPECT_EQ((three_halves{1, 2, 3}), during.value);
    EXPECT_EQ(0u, during.stamp.count());
    value = {4, 5, 6};
  });
  auto const after = sync.load();
  EXPECT_EQ((three_halves{4, 5, 6}), after.value);
  EXPECT_EQ(1u, after.stamp.count());
}

TEST(AtomicSeqCountSyncTest, SignalSoloReadIsOneAttempt) {
  constexpr folly::seq_count_policy policy{
      .mm = folly::seq_sync_mm::signal,
      .step = folly::seq_count_step::arbitrary};
  seq_synchronized<std::uint64_t, policy> sync{3};
  sync.update(
      [&](std::uint64_t& value) noexcept {
        EXPECT_FALSE(sync.try_load());
        value += 2;
      },
      2);
  auto const after = sync.try_load();
  ASSERT_TRUE(after);
  EXPECT_EQ(5u, after->value);
  EXPECT_EQ(2u, after->stamp.count());
}
