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
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

#include <folly/CPortability.h>
#include <folly/Chrono.h>
#include <folly/CppAttributes.h>
#include <folly/Portability.h>
#include <folly/Traits.h>
#include <folly/lang/SafeAssert.h>
#include <folly/portability/Asm.h>
#include <folly/synchronization/AsymmetricThreadFence.h>
#include <folly/synchronization/AtomicNotification.h>
#include <folly/synchronization/WaitOptions.h>

namespace folly {

/// seq_sync_writers
///
/// Caller-serialized writers, or synchronized writers that fail immediately,
/// spin/yield, or may park on contention.
enum class seq_sync_writers { single, fail, spin, block };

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

template <typename T, seq_count_policy Policy, template <typename> class Atom>
class seq_synchronized;

/// seq_count
///
/// A sequence counter with an atomic stamp. The caller supplies the atomic
/// payload. Pair successful writer acquisition with write_end(), and
/// read_begin() with read_retry(). A reader can use the payload only if
/// read_retry() returns false. With solo storage, skip the payload if the
/// opening stamp is busy.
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
/// writer critical sections to be ordered by happens before. The other
/// policies serialize writers. With the fail policy, acquire with
/// try_write_begin() and finish with write_end(); waiting and timed writer
/// acquisition are unavailable. The fail policy cannot use
/// asymmetric_thread_favor_reads, which requires a heavyweight writer fence.
/// WaitOptions parameterizes adaptive waiting where available. In block mode,
/// observing publication does not imply write_end() has returned: it may still
/// be notifying waiters.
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
  static constexpr bool writer_may_wait =
      serialize_writers && Policy.writers != seq_sync_writers::fail;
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
  static_assert(
      Policy.writers != seq_sync_writers::fail || !favors_reads,
      "try-only writers cannot use heavyweight writer fences");
  static_assert(!uses_signal_fences || (sizeof(T) <= sizeof(void*) && requires {
    requires Atom<T>::is_always_lock_free;
  }), "signal mode requires register-sized lock-free atomics");

  template <typename, seq_count_policy, template <typename> class>
  friend class seq_synchronized;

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
    requires(writer_may_wait)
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
    requires(writer_may_wait)
  {
    return wait_for(timeout, opt, write_attempt{this});
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<stamp_type>
  try_write_begin_until(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait)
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

/// seq_spin_only
///
/// Requests a snapshot load that retries without yielding or parking.
struct seq_spin_only_t {
  explicit constexpr seq_spin_only_t(std::in_place_t) noexcept {}
};
inline constexpr seq_spin_only_t seq_spin_only{std::in_place};

/// seq_synchronized
///
/// Owns a trivially copyable value protected by a sequence counter. Readers
/// get validated snapshots, not locked references. Store replaces the value
/// and publishes its count increment. Load returns the value and completed
/// stamp from the same publication. A thread-mode load synchronizes with
/// that publication or an opening release that republishes its twin slot.
/// All policies follow the rollover precondition of seq_count: if the
/// caller cannot bound the increments spanned by every load attempt and stamp
/// comparison to less than one count modulus, it must prevent overflow.
///
/// With the fail policy, try_store() is the only write operation. It uses the
/// same single acquisition attempt as the other synchronized policies.
/// Reader operations are unchanged.
///
/// Timed loads and stores try once before consulting the clock. A relative
/// timeout bounds the wait after that attempt; a nonpositive timeout does not
/// retry.
///
/// Empty values have no payload words. Otherwise, shared payload accesses
/// use aligned register-sized atomic words and T must have unique object
/// representations: copying indeterminate padding into a word and evaluating
/// that word would be invalid. Use explicit initialized fields in place of
/// padding when adapting a payload type.
///
/// Twin readers can use the last completed slot of a paused writer, but can
/// starve under continuous writes. Signal mode is same-thread only; every
/// handler-side operation (including copies, custom atomics, and callback
/// construction, invocation and destruction) must be signal-safe on the
/// target. Keep the object alive until all operations, including notification
/// after publication, return. This does not protect pointee lifetimes.
template <
    typename T,
    seq_count_policy Policy = {},
    template <typename> class Atom = std::atomic>
class seq_synchronized {
  static constexpr bool has_empty_value = std::is_empty_v<T>;

  static_assert(
      std::is_same_v<T, std::remove_cv_t<T>> && !std::is_array_v<T> &&
          std::is_trivially_copyable_v<T> &&
          (has_empty_value || std::has_unique_object_representations_v<T>),
      "seq_synchronized requires a trivially copyable, unqualified "
      "non-array value that is empty or has unique object representations");

  using word = std::uintptr_t;
  using count_type = seq_count<word, Policy, Atom>;
  static constexpr bool serialize_writers = count_type::serialize_writers;
  static constexpr bool writer_may_wait = count_type::writer_may_wait;
  static constexpr bool uses_signal_fences = Policy.mm == seq_sync_mm::signal;
  static constexpr bool uses_twin_storage =
      Policy.storage == seq_value_storage::twin;
  static constexpr bool uses_arbitrary_steps =
      Policy.step == seq_count_step::arbitrary;
  static constexpr bool reader_can_wait =
      !uses_twin_storage && !uses_signal_fences;
  static constexpr auto relaxed = std::memory_order_relaxed;

 public:
  using value_type = T;
  using stamp_type = typename count_type::stamp_type;
  static constexpr seq_count_policy policy = Policy;
  static constexpr std::size_t slot_words =
      has_empty_value ? 0 : (sizeof(T) + sizeof(word) - 1) / sizeof(word);

  /// snapshot
  ///
  /// A value and the completed stamp that published it.
  struct snapshot {
    [[FOLLY_ATTR_NO_UNIQUE_ADDRESS]] value_type value;
    stamp_type stamp;
  };

 private:
  // Word-sized acquire loads and release stores compile to ordinary accesses
  // on x86 and can use dedicated instructions on ARMv8-A. On ARMv7-A, each
  // ordered access needs a barrier. Barrier instructions tend to be expensive,
  // so use relaxed payload accesses and the paired fences documented by
  // seq_count to minimize the number of barriers in each batch.
  static constexpr bool uses_payload_fences = kIsArchArmV7A &&
      !kIsSanitizeThread && Policy.mm == seq_sync_mm::thread &&
      slot_words > 1 && std::is_same_v<Atom<word>, std::atomic<word>>;
  static constexpr auto payload_load_order =
      uses_payload_fences ? relaxed : count_type::data_load_order;
  static constexpr auto payload_store_order =
      uses_payload_fences ? relaxed : count_type::data_store_order;

  struct empty_words {};
  using words_type = std::conditional_t< //
      has_empty_value, empty_words, std::array<word, slot_words>>;
  using atomic_slot = std::array<Atom<word>, slot_words>;
  using atomic_words_type = std::conditional_t<
      has_empty_value,
      empty_words,
      std::array<atomic_slot, uses_twin_storage ? 2 : 1>>;
  static constexpr bool has_trivial_snapshot_move =
      std::is_trivially_move_constructible_v<snapshot>;
  template <typename F>
  static constexpr bool is_nothrow_updater = requires(F& f, value_type& value) {
    { f(value) } noexcept;
  };

  struct raw_snapshot {
    [[FOLLY_ATTR_NO_UNIQUE_ADDRESS]] words_type words;
    stamp_type stamp;
  };

 public:
  FOLLY_ALWAYS_INLINE static constexpr WaitOptions wait_options() noexcept {
    return detail::seq_wait_options_default;
  }

  FOLLY_ALWAYS_INLINE seq_synchronized() noexcept(noexcept(value_type{}))
    requires requires { value_type{}; }
      : seq_synchronized{value_type{}} {}

  FOLLY_ALWAYS_INLINE explicit seq_synchronized(
      value_type const& value) noexcept {
    store_words<relaxed>(0, to_words(value));
  }

  FOLLY_ALWAYS_INLINE void store(value_type const& value, word n = 1) noexcept
    requires(!serialize_writers && uses_arbitrary_steps)
  {
    store_locked(value, seq_.write_begin(), n);
  }

  FOLLY_ALWAYS_INLINE void store(value_type const& value) noexcept
    requires(!serialize_writers && !uses_arbitrary_steps)
  {
    store_locked(value, seq_.write_begin(), 1);
  }

  FOLLY_ALWAYS_INLINE void store(
      value_type const& value,
      word n = 1,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && uses_arbitrary_steps)
  {
    store_locked(value, seq_.write_begin(opt), n);
  }

  FOLLY_ALWAYS_INLINE void store(
      value_type const& value,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && !uses_arbitrary_steps)
  {
    store_locked(value, seq_.write_begin(opt), 1);
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store(
      value_type const& value, word n = 1) noexcept
    requires(serialize_writers && uses_arbitrary_steps)
  {
    return try_store_locked(value, seq_.try_write_begin(), n);
  }

  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store(
      value_type const& value) noexcept
    requires(serialize_writers && !uses_arbitrary_steps)
  {
    return try_store_locked(value, seq_.try_write_begin(), 1);
  }

  template <chrono::detail::integral_wait_duration Timeout>
  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store_for(
      value_type const& value,
      Timeout timeout,
      word n = 1,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && uses_arbitrary_steps)
  {
    return try_store_locked(value, seq_.try_write_begin_for(timeout, opt), n);
  }

  template <chrono::detail::integral_wait_duration Timeout>
  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store_for(
      value_type const& value,
      Timeout timeout,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && !uses_arbitrary_steps)
  {
    return try_store_locked(value, seq_.try_write_begin_for(timeout, opt), 1);
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store_until(
      value_type const& value,
      std::chrono::time_point<Clock, Duration> const& deadline,
      word n = 1,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && uses_arbitrary_steps)
  {
    return try_store_locked(
        value, seq_.try_write_begin_until(deadline, opt), n);
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE bool try_store_until(
      value_type const& value,
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && !uses_arbitrary_steps)
  {
    return try_store_locked(
        value, seq_.try_write_begin_until(deadline, opt), 1);
  }

  /// update
  ///
  /// Mutates a local copy under writer serialization, then publishes it.
  /// The callback must not throw, start another write, or make a load that
  /// waits for this write. In a handler it must itself be signal-safe.
  template <typename F>
  FOLLY_ALWAYS_INLINE void update(F f, word n = 1) noexcept
    requires(
        !serialize_writers && uses_arbitrary_steps && is_nothrow_updater<F>)
  {
    update_locked(f, seq_.write_begin(), n);
  }

  template <typename F>
  FOLLY_ALWAYS_INLINE void update(F f) noexcept
    requires(
        !serialize_writers && !uses_arbitrary_steps && is_nothrow_updater<F>)
  {
    update_locked(f, seq_.write_begin(), 1);
  }

  template <typename F>
  FOLLY_ALWAYS_INLINE void update(
      F f,
      word n = 1,
      WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && uses_arbitrary_steps && is_nothrow_updater<F>)
  {
    update_locked(f, seq_.write_begin(opt), n);
  }

  template <typename F>
  FOLLY_ALWAYS_INLINE void update(
      F f, WaitOptions const& opt = detail::seq_wait_options_default) noexcept
    requires(writer_may_wait && !uses_arbitrary_steps && is_nothrow_updater<F>)
  {
    update_locked(f, seq_.write_begin(opt), 1);
  }

  /// try_load
  ///
  /// One attempt; does not wait for a writer. A heavy asymmetric fence may
  /// still call into the operating system.
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<snapshot> try_load()
      const noexcept
    requires(has_trivial_snapshot_move)
  {
    return materialize_optional(read_attempt());
  }

  /// load
  ///
  /// With twin storage, a stalled writer does not stall concurrent readers:
  /// the last completed value remains readable. Concurrent publications can
  /// still invalidate an individual read attempt, but load() retries
  /// immediately without waiting for a writer to finish. Use try_load() when
  /// only one attempt is needed.
  ///
  /// Twin-storage load() has no fixed retry bound. An occasional retry is
  /// possible, but for retries to persist for any appreciable time, writers
  /// must advance the sequence enough to invalidate every successive read
  /// attempt. That sustained overlap is theoretically possible but
  /// extraordinarily implausible in practice. A writer paused mid-store
  /// cannot cause it: the last completed value remains readable. Callers
  /// should not add retry limits solely to guard against this scenario.
  ///
  /// The exception is a writer publishing back-to-back in a tight loop,
  /// either continuously or in bursts. Reads that overlap those writes can
  /// see long retry chains, even if the average write rate is low. Once the
  /// final publication of a burst is visible, a fresh attempt can validate
  /// against the stable slot. With individual writes spaced about a
  /// microsecond apart, long retry chains are not expected in practice.
  ///
  /// A same-thread handler that interrupts a writer can read the other slot.
  [[nodiscard]] FOLLY_ALWAYS_INLINE snapshot load() const noexcept
    requires(uses_twin_storage)
  {
    return load(seq_spin_only);
  }

  /// load
  ///
  /// Retries immediately until a snapshot validates, without yielding or
  /// parking. A heavy asymmetric fence may still call into the operating
  /// system. For solo storage, the writer must be able to run independently
  /// of the reader. Signal/solo callers must use try_load() instead.
  [[nodiscard]] FOLLY_ALWAYS_INLINE snapshot
  load(seq_spin_only_t) const noexcept
    requires(uses_twin_storage || !uses_signal_fences)
  {
    while (true) {
      if (auto const result = read_attempt()) {
        return materialize(*result);
      }
    }
  }

  /// load
  ///
  /// For solo thread storage, retries with a pause budget, then yields or
  /// parks. Signal/solo callers must use try_load() instead.
  [[nodiscard]] FOLLY_ALWAYS_INLINE snapshot
  load(WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait)
  {
    if (auto const result = read_attempt()) [[likely]] {
      return materialize(*result);
    }
    return load_slow(opt);
  }

  template <chrono::detail::integral_wait_duration Timeout>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<snapshot> try_load_for(
      Timeout timeout,
      WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait && has_trivial_snapshot_move)
  {
    return materialize_optional(
        seq_.wait_for(timeout, opt, load_attempt{this}));
  }

  template <typename Clock, typename Duration>
  [[nodiscard]] FOLLY_ALWAYS_INLINE std::optional<snapshot> try_load_until(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt = detail::seq_wait_options_default) const noexcept
    requires(reader_can_wait && has_trivial_snapshot_move)
  {
    return materialize_optional(wait_load(deadline, opt));
  }

  /// stamp
  ///
  /// A relaxed stamp observation, not a payload snapshot.
  FOLLY_ALWAYS_INLINE stamp_type stamp() const noexcept { return seq_.load(); }

  /// unsynchronized_load
  ///
  /// A relaxed load for the caller-serialized writer, outside any active
  /// writer section. Other contexts must use a validated load.
  FOLLY_ALWAYS_INLINE value_type unsynchronized_load() const noexcept
    requires(!serialize_writers)
  {
    if constexpr (!has_empty_value && uses_twin_storage) {
      return from_words(load_words<relaxed>(seq_.load().slot()));
    }
    return from_words(load_words<relaxed>(0));
  }

 private:
  FOLLY_ALWAYS_INLINE static constexpr std::size_t read_slot(
      stamp_type stamp) noexcept {
    if constexpr (uses_twin_storage) {
      return stamp.slot();
    }
    return 0;
  }

  FOLLY_ALWAYS_INLINE static constexpr std::size_t write_slot(
      stamp_type stamp) noexcept {
    if constexpr (uses_twin_storage) {
      return stamp.next_slot();
    }
    return 0;
  }

  FOLLY_ALWAYS_INLINE void store_locked(
      value_type const& value, stamp_type begin, word n) noexcept {
    if constexpr (uses_payload_fences) {
      std::atomic_thread_fence(std::memory_order_release);
    }
    store_words<payload_store_order>(write_slot(begin), to_words(value));
    if constexpr (uses_arbitrary_steps) {
      seq_.write_end(begin, n);
    } else {
      seq_.write_end(begin);
    }
  }

  FOLLY_ALWAYS_INLINE bool try_store_locked(
      value_type const& value,
      std::optional<stamp_type> begin,
      word n) noexcept {
    if (!begin) {
      return false;
    }
    store_locked(value, *begin, n);
    return true;
  }

  template <typename F>
  FOLLY_ALWAYS_INLINE void update_locked(
      F& f, stamp_type begin, word n) noexcept {
    auto value = from_words(load_words<relaxed>(read_slot(begin)));
    f(value);
    store_locked(value, begin, n);
  }

  struct load_attempt {
    seq_synchronized const* self;
    FOLLY_ALWAYS_INLINE std::optional<raw_snapshot> operator()()
        const noexcept {
      return self->read_attempt();
    }
  };

  FOLLY_NOINLINE snapshot load_slow(WaitOptions const& opt) const noexcept {
    return materialize(*seq_.wait(opt, load_attempt{this}));
  }

  FOLLY_ALWAYS_INLINE std::optional<raw_snapshot> read_attempt()
      const noexcept {
    auto const begin = uses_payload_fences ? seq_.load() : seq_.read_begin();
    if constexpr (!uses_twin_storage) {
      if (begin.busy()) {
        return std::nullopt;
      }
    }
    if constexpr (uses_payload_fences) {
      std::atomic_thread_fence(std::memory_order_acquire);
    }
    auto const words = load_words<payload_load_order>(read_slot(begin));
    if constexpr (uses_payload_fences) {
      std::atomic_thread_fence(std::memory_order_acquire);
    }
    if (seq_.read_retry(begin)) {
      return std::nullopt;
    }
    if constexpr (uses_twin_storage) {
      return raw_snapshot{
          words, stamp_type::from_raw(begin.to_raw() & ~stamp_type::busy_mask)};
    }
    return raw_snapshot{words, begin};
  }

  template <typename Clock, typename Duration>
  FOLLY_ALWAYS_INLINE std::optional<raw_snapshot> wait_load(
      std::chrono::time_point<Clock, Duration> const& deadline,
      WaitOptions const& opt) const noexcept {
    return seq_.wait_until(deadline, opt, load_attempt{this});
  }

  FOLLY_ALWAYS_INLINE static snapshot materialize(
      raw_snapshot const& raw) noexcept {
    return snapshot{from_words(raw.words), raw.stamp};
  }

  FOLLY_ALWAYS_INLINE static std::optional<snapshot> materialize_optional(
      std::optional<raw_snapshot> const& raw) noexcept {
    if (!raw) {
      return std::nullopt;
    }
    return materialize(*raw);
  }

  FOLLY_ALWAYS_INLINE static words_type to_words(
      value_type const& value) noexcept {
    words_type words{};
    if constexpr (!has_empty_value) {
      std::memcpy(words.data(), std::addressof(value), sizeof(value_type));
    }
    return words;
  }

  // A possibly torn copy is never materialized before validation.
  FOLLY_ALWAYS_INLINE static value_type from_words(
      words_type const& words) noexcept {
    std::array<unsigned char, sizeof(value_type)> bytes;
    if constexpr (has_empty_value) {
      // An empty value has no value bits and need not be default constructible.
      bytes = {};
    } else {
      std::memcpy(bytes.data(), words.data(), sizeof(value_type));
    }
    return std::bit_cast<value_type>(bytes);
  }

  // Expand payload copies even when optimizing for size; a loop can force
  // the temporary words onto the stack.
  template <std::memory_order Order, std::size_t... I>
  FOLLY_ALWAYS_INLINE void store_words(
      std::size_t slot,
      words_type const& words,
      std::index_sequence<I...>) noexcept {
    // List initialization keeps stores ordered without a deep fold expression.
    // The last entry keeps the array nonempty for an empty pack.
    [[maybe_unused]] bool const stored[] = {
        (words_[slot][I].store(words[I], Order), false)...,
        false,
    };
  }

  template <std::memory_order Order>
  FOLLY_ALWAYS_INLINE void store_words(
      std::size_t slot, words_type const& words) noexcept {
    if constexpr (!has_empty_value) {
      store_words<Order>(slot, words, std::make_index_sequence<slot_words>{});
    }
  }

  template <std::memory_order Order, std::size_t... I>
  FOLLY_ALWAYS_INLINE words_type
  load_words(std::size_t slot, std::index_sequence<I...>) const noexcept {
    return {words_[slot][I].load(Order)...};
  }

  template <std::memory_order Order>
  FOLLY_ALWAYS_INLINE words_type load_words(std::size_t slot) const noexcept {
    if constexpr (has_empty_value) {
      return {};
    } else {
      return load_words<Order>(slot, std::make_index_sequence<slot_words>{});
    }
  }

  [[FOLLY_ATTR_NO_UNIQUE_ADDRESS]] atomic_words_type words_;
  count_type seq_;
};

} // namespace folly
