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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>
#include <thread>
#include <type_traits>

#include <folly/CPortability.h>
#include <folly/Chrono.h>
#include <folly/Traits.h>
#include <folly/lang/SafeAssert.h>
#include <folly/portability/Asm.h>
#include <folly/synchronization/AsymmetricThreadFence.h>
#include <folly/synchronization/AtomicNotification.h>
#include <folly/synchronization/WaitOptions.h>

namespace folly {

/// seq_sync_writers
///
/// Caller-serialized writers, or writers that spin/yield or may park.
enum class seq_sync_writers { single, spin, block };

/// seq_sync_mm
///
/// The ordering protocol for protected atomics. Signal is only for one
/// thread and its interrupting code, not for inter-thread communication.
enum class seq_sync_mm {
  thread,
  asymmetric_thread_favor_reads,
  asymmetric_thread_favor_writes,
  signal,
};

/// seq_value_storage
///
/// One slot, or two slots with writers replacing only the inactive slot.
enum class seq_value_storage { solo, twin };

/// seq_count_step
///
/// One per write, or a caller-specified positive increment.
enum class seq_count_step { unit, arbitrary };

/// seq_count_policy
///
/// Compile-time choices for a sequence counter and its protected data.
struct seq_count_policy {
  seq_sync_writers writers = seq_sync_writers::single;
  seq_sync_mm mm = seq_sync_mm::thread;
  seq_value_storage storage = seq_value_storage::solo;
  seq_count_step step = seq_count_step::unit;
};

/// seq_count_stamp
///
/// A sequence count and its busy bit. Twin storage uses the count's low bit
/// for the slot with unit steps, or a separate slot bit with arbitrary steps.
/// The internal waiters bit is not part of a stamp.
template <typename T, seq_count_policy Policy = {}>
class seq_count_stamp {
  static_assert(
      is_non_bool_unsigned_v<T>,
      "seq_count_stamp requires an unsigned integer type");

  static constexpr bool uses_twin_storage =
      Policy.storage == seq_value_storage::twin;
  static constexpr bool has_separate_slot_bit =
      uses_twin_storage && Policy.step == seq_count_step::arbitrary;
  static constexpr bool writer_may_block =
      Policy.writers == seq_sync_writers::block;

 public:
  using value_type = T;

  static constexpr T busy_mask = 1;
  static constexpr T waiters_mask =
      writer_may_block ? T{1} << (1 + has_separate_slot_bit) : T{0};
  static constexpr unsigned count_shift =
      1 + has_separate_slot_bit + writer_may_block;
  static constexpr T slot_mask =
      uses_twin_storage ? T{1} << (has_separate_slot_bit ? 1 : count_shift) : 0;

  FOLLY_ALWAYS_INLINE constexpr seq_count_stamp() noexcept = default;

  /// busy
  ///
  /// Whether a writer critical section was in progress.
  FOLLY_ALWAYS_INLINE constexpr bool busy() const noexcept {
    return (raw_ & busy_mask) != 0;
  }

  /// count
  ///
  /// The sum of completed writer increments, modulo the stamp's count range.
  FOLLY_ALWAYS_INLINE constexpr value_type count() const noexcept {
    return static_cast<value_type>(raw_ >> count_shift);
  }

  /// count_since
  ///
  /// The modular difference from older.count(). Both stamps must come from
  /// the same counter, with less than one count modulus of increments from
  /// older to this stamp. See seq_count for the rollover precondition.
  FOLLY_ALWAYS_INLINE constexpr value_type count_since(
      seq_count_stamp older) const noexcept {
    constexpr auto low = (T{1} << count_shift) - 1;
    auto const base = static_cast<T>(older.raw_ & ~low);
    return static_cast<T>(static_cast<T>(raw_ - base) >> count_shift);
  }

  /// slot
  ///
  /// The slot holding the value identified by this stamp, even if busy.
  FOLLY_ALWAYS_INLINE constexpr std::size_t slot() const noexcept
    requires(uses_twin_storage)
  {
    return (raw_ & slot_mask) != 0;
  }

  /// next_slot
  ///
  /// The slot the writer must fill before publishing its next stamp.
  FOLLY_ALWAYS_INLINE constexpr std::size_t next_slot() const noexcept
    requires(uses_twin_storage)
  {
    return slot() ^ 1;
  }

  friend FOLLY_ALWAYS_INLINE constexpr bool operator==(
      seq_count_stamp, seq_count_stamp) noexcept = default;

  FOLLY_ALWAYS_INLINE constexpr value_type to_raw() const noexcept {
    return raw_;
  }

  FOLLY_ALWAYS_INLINE static constexpr seq_count_stamp from_raw(
      value_type raw) noexcept {
    return seq_count_stamp{static_cast<T>(raw & ~waiters_mask)};
  }

 private:
  FOLLY_ALWAYS_INLINE constexpr explicit seq_count_stamp(
      value_type raw) noexcept
      : raw_{raw} {}

  value_type raw_{};
};

namespace detail {

inline constexpr WaitOptions seq_wait_options_default{};

} // namespace detail

/// seq_count
///
/// A sequence counter with an atomic stamp. The caller supplies the atomic
/// payload. Pair write_begin() with write_end(), and read_begin() with
/// read_retry(). A reader can use the payload only if read_retry() returns
/// false. With solo storage, skip the payload if the opening stamp is busy.
/// With twin storage, read slot() even if busy, and writers must completely
/// replace next_slot().
///
/// Initialize the payload before sharing the counter; the counter does not
/// protect pointee lifetimes. Use atomic accesses with data_store_order and
/// data_load_order, or stronger. Thread mode also permits relaxed accesses
/// bracketed by a release fence after write_begin() and an acquire fence
/// before read_retry(). Signal accesses must be signal-safe and lock-free.
///
/// Except in signal mode, the single-writer policy requires consecutive
/// writer critical sections to be ordered by happens before. Spin and block
/// policies serialize writers. WaitOptions parameterizes adaptive waiting.
/// In block mode, observing publication does not imply write_end() has
/// returned: it may still be notifying waiters.
///
/// Timed operations try once before consulting the clock. A relative timeout
/// bounds the wait after that attempt; a nonpositive timeout does not retry.
/// Each subsequent attempt checks the deadline first.
///
/// In thread mode, the release in write_end() synchronizes with the acquire
/// in read_begin() when the acquire reads from that release sequence. With
/// twin storage, the next writer's opening release can likewise synchronize
/// with read_begin(), republishing the still-active slot. A waiters RMW can
/// extend either release sequence. The published payload stores strongly
/// happen before the protected loads. Conversely, reading a later payload
/// store orders that writer's busy stamp before confirmation by write-read
/// coherence; it does not order the reader before the writer. The edges are
/// per [intro.races], [atomics.order] and [atomics.fences].
/// In unit-step twin mode the confirmation may see the next completed stamp:
/// that writer fills the other slot, so it cannot overwrite the observed one.
/// Asymmetric modes use matched asymmetric fences for this overlap check;
/// they retain release/acquire publication on the stamp.
///
/// Signal mode uses signal fences for both edges, requires lock-free atomics,
/// and never waits. It is only for one thread and its interrupting handlers.
/// A handler must not write to a counter while a writer critical section on
/// that counter is suspended, whether the suspended writer is in ordinary
/// thread execution or in another handler.
///
/// Unit steps (the default) advance the count by one per completed write.
/// Arbitrary steps must be positive and fit in the count field. The count
/// modulus is one greater than the maximum representable count. For every
/// policy, the counter uses modular arithmetic and never saturates.
///
/// Rollover is permitted only if the caller guarantees that each reader
/// attempt spans strictly less than one count modulus of total increments,
/// measured from the publication observed by read_begin() through the end of
/// the attempt. This includes increments missed by a stale opening load.
/// The same bound applies between stamps compared by count_since(). If the
/// caller cannot guarantee these bounds, it must prevent count overflow,
/// typically by choosing a type (often 64 bits) with enough count bits for
/// the sum of all increments over the counter's lifetime.
///
/// Continuous publication can invalidate every read attempt. A twin reader
/// that observes a paused writer's busy stamp can validate a read of the last
/// completed slot while that writer remains paused.
template <
    typename T,
    seq_count_policy Policy = {},
    template <typename> class Atom = std::atomic>
class seq_count {
  using stamp = seq_count_stamp<T, Policy>;
  static constexpr bool serialize_writers =
      Policy.writers != seq_sync_writers::single;
  static constexpr bool writer_may_block =
      Policy.writers == seq_sync_writers::block;
  static constexpr bool uses_twin_storage =
      Policy.storage == seq_value_storage::twin;
  static constexpr bool uses_arbitrary_steps =
      Policy.step == seq_count_step::arbitrary;
  static constexpr bool uses_signal_fences = Policy.mm == seq_sync_mm::signal;
  static constexpr bool favors_reads =
      Policy.mm == seq_sync_mm::asymmetric_thread_favor_reads;
  static constexpr bool favors_writes =
      Policy.mm == seq_sync_mm::asymmetric_thread_favor_writes;
  static constexpr bool reader_can_wait =
      !uses_twin_storage && !uses_signal_fences;
  static constexpr T max_increment = static_cast<T>(~T{}) >> stamp::count_shift;
  static constexpr auto raw_unit_step = std::common_type_t<T, unsigned>{1}
      << stamp::count_shift;
  static constexpr auto relaxed = std::memory_order_relaxed;
  using clock = std::chrono::steady_clock;

  static_assert(
      !uses_signal_fences || !serialize_writers,
      "signal mode cannot serialize writers");
  static_assert(!uses_signal_fences || (sizeof(T) <= sizeof(void*) && requires {
    requires Atom<T>::is_always_lock_free;
  }), "signal mode requires register-sized lock-free atomics");

 public:
  using value_type = T;
  using stamp_type = stamp;
  static constexpr seq_count_policy policy = Policy;
  static constexpr auto data_store_order =
      Policy.mm == seq_sync_mm::thread ? std::memory_order_release : relaxed;
  static constexpr auto data_load_order =
      Policy.mm == seq_sync_mm::thread ? std::memory_order_acquire : relaxed;

  FOLLY_ALWAYS_INLINE static constexpr WaitOptions wait_options() noexcept {
    return detail::seq_wait_options_default;
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE stamp_type write_begin() noexcept
    requires(!serialize_writers)
  {
    auto const raw = seq_.load(relaxed);
    FOLLY_SAFE_DCHECK((raw & stamp::busy_mask) == 0, "concurrent writers");
    if constexpr (uses_signal_fences && uses_twin_storage) {
      std::atomic_signal_fence(std::memory_order_release);
    }
    constexpr auto order = uses_twin_storage && !uses_signal_fences
        ? std::memory_order_release
        : relaxed;
    seq_.store(static_cast<T>(raw + stamp::busy_mask), order);
    write_open_fence();
    return stamp::from_raw(raw);
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE stamp_type write_begin(
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(serialize_writers)
  {
    return *wait(opt, write_attempt{this});
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_write_begin() noexcept
    requires(serialize_writers)
  {
    auto raw = seq_.load(relaxed);
    constexpr auto order = uses_twin_storage
        ? std::memory_order_acq_rel
        : std::memory_order_acquire;
    if ((raw & stamp::busy_mask) != 0 ||
        !seq_.compare_exchange_strong(
            raw, static_cast<T>(raw | stamp::busy_mask), order, relaxed)) {
      return std::nullopt;
    }
    write_open_fence();
    return stamp::from_raw(raw);
  }

  template <chrono::detail::integral_wait_duration Timeout>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_write_begin_for(
      Timeout timeout,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(serialize_writers)
  {
    return wait_for(timeout, opt, write_attempt{this});
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_write_begin_until(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(serialize_writers)
  {
    return wait_until(deadline, opt, write_attempt{this});
  }

  /// n must be positive and fit in the count field; checked in debug builds.
  FOLLY_ALWAYS_INLINE void write_end(
      stamp_type begin, value_type n = 1) noexcept
    requires(uses_arbitrary_steps)
  {
    FOLLY_SAFE_DCHECK(n != 0 && n <= max_increment, "increment out of range");
    publish(begin, n);
  }

  FOLLY_ALWAYS_INLINE void write_end(stamp_type begin) noexcept
    requires(!uses_arbitrary_steps)
  {
    publish(begin, 1);
  }

  FOLLY_ALWAYS_INLINE stamp_type read_begin() const noexcept {
    constexpr auto order =
        uses_signal_fences ? relaxed : std::memory_order_acquire;
    auto const raw = seq_.load(order);
    if constexpr (uses_signal_fences) {
      std::atomic_signal_fence(std::memory_order_acquire);
    }
    return stamp::from_raw(raw);
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE bool read_retry(
      stamp_type begin) const noexcept {
    if constexpr (!uses_twin_storage) {
      if (begin.busy()) {
        return true;
      }
    }
    read_close_fence();
    auto const end = load().to_raw();
    if constexpr (uses_twin_storage && !uses_arbitrary_steps) {
      auto const distance =
          static_cast<T>(end - (begin.to_raw() & ~stamp::busy_mask));
      return distance > raw_unit_step;
    } else if constexpr (uses_twin_storage) {
      return ((end ^ begin.to_raw()) & ~stamp::busy_mask) != 0;
    } else {
      return end != begin.to_raw();
    }
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE stamp_type read_begin_wait(
      WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait)
  {
    return *wait(opt, read_begin_attempt{this});
  }

  template <chrono::detail::integral_wait_duration Timeout>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_read_begin_for(
      Timeout timeout,
      WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait)
  {
    return wait_for(timeout, opt, read_begin_attempt{this});
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_read_begin_until(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait)
  {
    return wait_until(deadline, opt, read_begin_attempt{this});
  }

  /// load
  ///
  /// A relaxed stamp observation, not a reader critical section.
  FOLLY_ALWAYS_INLINE stamp_type load() const noexcept {
    return stamp::from_raw(seq_.load(relaxed));
  }

 private:
  FOLLY_ALWAYS_INLINE static void write_open_fence() noexcept {
    if constexpr (uses_signal_fences) {
      std::atomic_signal_fence(std::memory_order_release);
    } else if constexpr (favors_reads) {
      asymmetric_thread_fence_traits<Atom>::heavy(std::memory_order_release);
    } else if constexpr (favors_writes) {
      asymmetric_thread_fence_traits<Atom>::light(std::memory_order_release);
    }
  }

  FOLLY_ALWAYS_INLINE static void read_close_fence() noexcept {
    if constexpr (uses_signal_fences) {
      std::atomic_signal_fence(std::memory_order_acquire);
    } else if constexpr (favors_reads) {
      asymmetric_thread_fence_traits<Atom>::light(std::memory_order_acquire);
    } else if constexpr (favors_writes) {
      asymmetric_thread_fence_traits<Atom>::heavy(std::memory_order_acquire);
    }
  }

  FOLLY_ALWAYS_INLINE void publish(stamp_type begin, T n) noexcept {
    auto const raw = begin.to_raw();
    FOLLY_SAFE_DCHECK(
        load().to_raw() == (raw | stamp::busy_mask), "mismatched write_end");
    auto end = static_cast<T>(raw + n * raw_unit_step);
    if constexpr (uses_twin_storage && uses_arbitrary_steps) {
      end ^= stamp::slot_mask;
    }
    if constexpr (writer_may_block) {
      auto const old = seq_.exchange(end, std::memory_order_release);
      if ((old & stamp::waiters_mask) != 0) {
        notify_waiters();
      }
    } else if constexpr (uses_signal_fences) {
      std::atomic_signal_fence(std::memory_order_release);
      seq_.store(end, relaxed);
    } else {
      seq_.store(end, std::memory_order_release);
    }
  }

  FOLLY_NOINLINE void notify_waiters() noexcept
    requires(writer_may_block)
  {
    folly::atomic_notify_all(&seq_);
  }

  struct write_attempt {
    seq_count* self;
    FOLLY_ALWAYS_INLINE std::optional<stamp_type> operator()() const noexcept {
      return self->try_write_begin();
    }
  };

  struct read_begin_attempt {
    seq_count const* self;
    FOLLY_ALWAYS_INLINE std::optional<stamp_type> operator()() const noexcept {
      return self->try_read_begin();
    }
  };

  struct no_deadline {};

  template <typename Deadline>
  bool park_if_busy(Deadline deadline) const {
    auto raw = seq_.load(relaxed);
    if ((raw & stamp::busy_mask) == 0) {
      return false;
    }
    constexpr bool timed = !std::is_same_v<Deadline, no_deadline>;
    std::optional<clock::time_point> park_until;
    if constexpr (timed) {
      park_until = next_park_deadline(deadline);
      if (!park_until) {
        return false;
      }
    }
    auto const marked = static_cast<T>(raw | stamp::waiters_mask);
    if (raw != marked && !seq_.compare_exchange_strong(raw, marked, relaxed)) {
      return true;
    }
    if constexpr (timed) {
      folly::atomic_wait_until(&seq_, marked, *park_until);
    } else {
      folly::atomic_wait(&seq_, marked);
    }
    return true;
  }

  // budget is nonnegative
  static clock::time_point advance_clock(
      clock::time_point start, clock::duration budget) noexcept {
    auto const max = clock::time_point::max();
    return start > max - budget ? max : start + budget;
  }

  template <typename Clock, typename Duration>
  static std::optional<clock::time_point> next_park_deadline(
      std::chrono::time_point<Clock, Duration> deadline) noexcept {
    using namespace std::chrono_literals;
    auto const start = clock::now();
    // Keep the park finite and recheck the caller's clock between slices.
    auto const cutoff = std::min(
        advance_clock(start, std::chrono::ceil<clock::duration>(1s)),
        clock::time_point::max() - clock::duration{1});
    if (cutoff <= start) {
      return std::nullopt;
    }
    if constexpr (std::is_same_v<decltype(deadline), clock::time_point>) {
      return start < deadline
          ? std::optional{std::min(deadline, cutoff)}
          : std::nullopt;
    } else {
      auto const result = chrono::normalize_wait_until<clock>(deadline, cutoff);
      switch (result.status) {
        case chrono::wait_deadline_status::expired:
          return std::nullopt;
        case chrono::wait_deadline_status::finite:
          return result.deadline;
        case chrono::wait_deadline_status::at_or_above_cutoff:
          return cutoff;
      }
      return std::nullopt;
    }
  }

  template <typename Clock, typename Duration>
  static bool before_deadline(
      std::chrono::time_point<Clock, Duration> deadline,
      std::optional<clock::time_point> steady_now = std::nullopt) noexcept {
    if constexpr (std::is_same_v<decltype(deadline), clock::time_point>) {
      return (steady_now ? *steady_now : clock::now()) < deadline;
    } else if constexpr (
        std::is_same_v<decltype(deadline), typename Clock::time_point>) {
      return Clock::now() < deadline;
    } else {
      // Compare exactly without projecting the remaining time.
      constexpr auto cutoff = clock::time_point::min();
      auto const result = chrono::normalize_wait_until<clock>(deadline, cutoff);
      return result.status != chrono::wait_deadline_status::expired;
    }
  }

  FOLLY_ALWAYS_INLINE std::optional<stamp_type> try_read_begin() const noexcept
    requires(reader_can_wait)
  {
    auto const begin = read_begin();
    return begin.busy() ? std::nullopt : std::optional{begin};
  }

  template <chrono::detail::integral_wait_duration Timeout, typename Attempt>
  FOLLY_ALWAYS_INLINE auto wait_for(
      Timeout timeout, WaitOptions const& opt, Attempt attempt) const noexcept {
    if (auto result = attempt(); result || timeout <= Timeout::zero())
        [[likely]] {
      return result;
    }
    return wait_for_slow(timeout, opt, attempt);
  }

  template <chrono::detail::integral_wait_duration Timeout, typename Attempt>
  FOLLY_NOINLINE auto wait_for_slow(
      Timeout timeout, WaitOptions const& opt, Attempt attempt) const noexcept {
    auto const deadline = chrono::saturating_deadline_after<clock::duration>(
        clock::now(), timeout, chrono::wait_rounding::ceil);
    return wait_slow(deadline, opt, attempt);
  }

  template <typename Clock, typename Duration, typename Attempt>
  FOLLY_ALWAYS_INLINE auto wait_until(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt,
      Attempt attempt) const noexcept {
    if (auto result = attempt()) [[likely]] {
      return result;
    }
    return wait_slow(deadline, opt, attempt);
  }

  template <typename Attempt>
  FOLLY_ALWAYS_INLINE auto wait(
      WaitOptions const& opt, Attempt attempt) const noexcept {
    if (auto result = attempt()) [[likely]] {
      return result;
    }
    return wait_slow(no_deadline{}, opt, attempt);
  }

  // Pass the deadline and attempt by value; inspect options only here.
  // Only no_deadline is untimed; every time point, including max(), is finite.
  template <typename Deadline, typename Attempt>
  FOLLY_NOINLINE auto wait_slow(
      Deadline deadline,
      WaitOptions const& opt,
      Attempt attempt) const noexcept {
    using result_type = decltype(attempt());
    constexpr bool timed = !std::is_same_v<Deadline, no_deadline>;
    auto const spin_budget = chrono::saturating_duration_cast<clock::duration>(
        opt.spin_max(), chrono::wait_rounding::ceil);
    if (spin_budget > clock::duration::zero()) {
      auto now = clock::now();
      auto const end = advance_clock(now, spin_budget);
      for (; now < end; now = clock::now()) {
        if constexpr (timed) {
          if (!before_deadline(deadline, now)) {
            return result_type{};
          }
        }
        if (auto result = attempt()) {
          return result;
        }
        asm_volatile_pause();
      }
    }
    for (;;) {
      if constexpr (timed) {
        if (!before_deadline(deadline)) {
          return result_type{};
        }
      }
      if (auto result = attempt()) {
        return result;
      }
      if constexpr (writer_may_block) {
        if (park_if_busy(deadline)) {
          continue;
        }
      }
      std::this_thread::yield();
    }
  }

  mutable Atom<value_type> seq_{0};
};

} // namespace folly
