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

#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

#include <folly/PackedSyncPtr.h>
#include <folly/Portability.h>
#include <folly/concurrency/detail/AtomicSharedPtr-detail.h>
#include <folly/memory/SanitizeLeak.h>
#include <folly/synchronization/AtomicUtil.h>
#include <folly/synchronization/detail/Sleeper.h>

#ifndef FOLLY_ENABLE_ATOMIC_128
#define FOLLY_ENABLE_ATOMIC_128 1
#endif

#if (defined(__GLIBCXX__) || FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED_LIBCXX) && \
    FOLLY_HAS_PACKED_SYNC_PTR && FOLLY_ENABLE_ATOMIC_128
#define FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED 1
#else
#define FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED 0
#endif

namespace folly {

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED

/*
 * This is an implementation of the std::atomic_shared_ptr TS
 * http://en.cppreference.com/w/cpp/experimental/atomic_shared_ptr
 * https://isocpp.org/files/papers/N4162.pdf
 *
 * AFAIK, the only other implementation is Anthony Williams from
 * Just::thread library:
 *
 * https://github.com/anthonywilliams/atomic_shared_ptr
 *
 * implementation details:
 *
 * Basically, three things need to be atomically exchanged to make this work:
 * * the local count
 * * the pointer to the control block
 * * the aliased pointer, if any.
 *
 * The backends store the object pointer alongside a packed control-block
 * pointer and local count in one 16-byte atomic. This preserves aliases
 * directly without inspecting control-block types or allocating a wrapper.
 * Reconstruction takes both the control block and the stored object pointer.
 *
 * Batching avoids a separate control-block reference-count update on most
 * owning loads. Each owning load seeds a snapshot, then reserves a local
 * reference with a validating CAS. Keeping enough local-count bits makes
 * these batches worthwhile.
 */

template <
    typename T,
    template <typename> class Atom = std::atomic,
    typename CountedDetail = detail::shared_ptr_internals>
class atomic_shared_ptr {
  using SharedPtr = typename CountedDetail::template CountedPtr<T>;
  using BasePtr = typename CountedDetail::counted_base;
  using ValuePtr = decltype(std::declval<const SharedPtr&>().get());

  struct alignas(16) stored_pointer {
    folly::PackedSyncPtr<BasePtr> counted;
    ValuePtr value;

    void init(
        BasePtr* base = nullptr,
        std::uint16_t count = 0,
        ValuePtr ptr = nullptr) {
      counted.init(base, count);
      value = ptr;
    }
    BasePtr* get() const { return counted.get(); }
    std::uint16_t extra() const { return counted.extra(); }
    void setExtra(std::uint16_t count) { counted.setExtra(count); }

    template <typename Stream>
    friend Stream& operator<<(Stream& out, const stored_pointer& p) {
      return out << p.counted << ' ' << p.value;
    }
  };
  static_assert(sizeof(stored_pointer) == 16);
  using PackedPtr = stored_pointer;
  using AtomicPtr = Atom<PackedPtr>;
  static constexpr bool kNativeLockFreeAtomic =
      std::is_same_v<AtomicPtr, std::atomic<PackedPtr>> &&
      std::atomic<PackedPtr>::is_always_lock_free;
  static constexpr bool kUseArmRelaxedFullWidthSeed =
      kIsArchAArch64Lse2 && kNativeLockFreeAtomic;
  static constexpr bool kSplitLoad = (kIsArchAArch64 || kIsArchAmd64) &&
      !kIsSanitizeThread && !kUseArmRelaxedFullWidthSeed &&
      kNativeLockFreeAtomic;

 public:
  FOLLY_ALWAYS_INLINE atomic_shared_ptr() noexcept { init(); }
  FOLLY_ALWAYS_INLINE explicit atomic_shared_ptr(SharedPtr foo) /* noexcept */
      : atomic_shared_ptr() {
    store(std::move(foo));
  }
  atomic_shared_ptr(const atomic_shared_ptr<T>&) = delete;

  FOLLY_ALWAYS_INLINE ~atomic_shared_ptr() { store(SharedPtr(nullptr)); }
  FOLLY_ALWAYS_INLINE void operator=(SharedPtr desired) /* noexcept */ {
    store(std::move(desired));
  }
  void operator=(const atomic_shared_ptr<T>&) = delete;

  FOLLY_ALWAYS_INLINE bool is_lock_free() const noexcept {
    // Reports lock freedom of the stored-pointer atomic and selected backend.
    // Even when true, load() can spin at the EXTERNAL_OFFSET local-count limit.
    // TODO: A lock-free external map could avoid this local-count limit.
    return ptr_.is_lock_free();
  }

  FOLLY_ALWAYS_INLINE SharedPtr
  load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
    auto local = takeOwnedBase(order);
    return get_shared_ptr(local, false);
  }

  FOLLY_ALWAYS_INLINE /* implicit */ operator SharedPtr() const {
    return load();
  }

  FOLLY_ALWAYS_INLINE void store(
      SharedPtr n,
      std::memory_order order = std::memory_order_seq_cst) /* noexcept */ {
    auto newptr = get_newptr(std::move(n));
    auto old = ptr_.exchange(newptr, update_order(order));
    release_external(old);
  }

  FOLLY_ALWAYS_INLINE SharedPtr exchange(
      SharedPtr n,
      std::memory_order order = std::memory_order_seq_cst) /* noexcept */ {
    auto newptr = get_newptr(std::move(n));
    auto old = ptr_.exchange(newptr, update_order(order));

    SharedPtr old_ptr;

    if (!is_empty(old)) {
      old_ptr = get_shared_ptr(old);
      release_external(old);
    }

    return old_ptr;
  }

  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      SharedPtr& expected,
      const SharedPtr& n,
      std::memory_order mo = std::memory_order_seq_cst) noexcept {
    return compare_exchange_weak(expected, n, mo, memory_order_load(mo));
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      SharedPtr& expected,
      const SharedPtr& n,
      std::memory_order success,
      std::memory_order failure) /* noexcept */ {
    auto newptr = get_newptr(n);
    PackedPtr oldptr, expectedptr;

    oldptr = takeOwnedBase(success);
    if (!owners_eq(oldptr, expected)) {
      expected = get_shared_ptr(oldptr, false);
      release_external(newptr);
      return false;
    }
    expectedptr = oldptr; // Need oldptr to release if failed
    const auto success_order = update_order(success);
    const auto failure_order = memory_order_load(update_order(failure));
    if (ptr_.compare_exchange_weak(
            expectedptr, newptr, success_order, failure_order)) {
      if (oldptr.get()) {
        release_external(oldptr, -1);
      }
      return true;
    } else {
      if (!is_empty(oldptr)) {
        expected = get_shared_ptr(oldptr, false);
      } else {
        expected = SharedPtr(nullptr);
      }
      release_external(newptr);
      return false;
    }
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      SharedPtr& expected,
      SharedPtr&& desired,
      std::memory_order mo = std::memory_order_seq_cst) noexcept {
    return compare_exchange_weak(expected, desired, mo, memory_order_load(mo));
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      SharedPtr& expected,
      SharedPtr&& desired,
      std::memory_order success,
      std::memory_order failure) /* noexcept */ {
    return compare_exchange_weak(expected, desired, success, failure);
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      SharedPtr& expected,
      const SharedPtr& n,
      std::memory_order mo = std::memory_order_seq_cst) noexcept {
    return compare_exchange_strong(expected, n, mo, memory_order_load(mo));
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      SharedPtr& expected,
      const SharedPtr& n,
      std::memory_order success,
      std::memory_order failure) /* noexcept */ {
    auto local_expected = expected;
    do {
      if (compare_exchange_weak(expected, n, success, failure)) {
        return true;
      }
    } while (values_eq(local_expected, expected));

    return false;
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      SharedPtr& expected,
      SharedPtr&& desired,
      std::memory_order mo = std::memory_order_seq_cst) noexcept {
    return compare_exchange_strong(
        expected, desired, mo, memory_order_load(mo));
  }
  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      SharedPtr& expected,
      SharedPtr&& desired,
      std::memory_order success,
      std::memory_order failure) /* noexcept */ {
    return compare_exchange_strong(expected, desired, success, failure);
  }

 private:
  // Matches packed_sync_pointer.  Must be > max number of local
  // counts.  This is the max number of threads that can access this
  // atomic_shared_ptr at once before we start blocking.
  static constexpr std::uint16_t EXTERNAL_OFFSET{0x2000};
  // Metadata code for a non-null stored pointer with a null control block.
  // For a non-null control block, these bits hold the local count.
  static constexpr std::uint16_t kOwnerless{1};

  FOLLY_ALWAYS_INLINE static std::memory_order update_order(
      std::memory_order order) {
    return order == std::memory_order_seq_cst
        ? order
        : std::memory_order_acq_rel;
  }
  FOLLY_ALWAYS_INLINE static bool is_empty(const PackedPtr& p) {
    // Canonical empty has both words zero. A non-null value without an owner
    // uses kOwnerless, so the counted word alone identifies empty.
    return p.get() == nullptr && p.extra() == 0;
  }
  FOLLY_ALWAYS_INLINE static bool values_eq(
      const SharedPtr& a, const SharedPtr& b) {
    return a.get() == b.get() &&
        CountedDetail::get_counted_base(a) ==
        CountedDetail::get_counted_base(b);
  }

  FOLLY_ALWAYS_INLINE const std::atomic<std::uint64_t>* split_words_unsafe()
      const noexcept {
    static_assert(sizeof(AtomicPtr) == 16 && alignof(AtomicPtr) == 16);
    // Deliberate C++ UB: these atomic<uint64_t> objects do not exist.
    // Full-width validation does not make these reads defined.
    //
    // Native x86 owning loads benefit from avoiding SIMD-to-GPR transfers
    // for CAS, even with AVX2; older x86 loads may themselves use CAS.
    // ARM LSE2 targets use defined relaxed full-width seeds instead, with
    // first-word empty confirmation avoiding a full-width ordered-load barrier.
    // Keep splitting on older ARM targets without cheap untorn loads.
    // Retire splitting when defined loads avoid these costs.
    //
    // Only the zero discriminator is final. Owned snapshots reserve a
    // reference by CAS; ownerless snapshots need a full-width ordered reload.
    return reinterpret_cast<const std::atomic<std::uint64_t>*>(&ptr_);
  }

  FOLLY_ALWAYS_INLINE static PackedPtr load_nonempty_split_seed_unsafe(
      const std::atomic<std::uint64_t>* words, std::uint64_t first) noexcept {
    return std::bit_cast<PackedPtr>(
        std::array{first, words[1].load(std::memory_order_relaxed)});
  }

  FOLLY_ALWAYS_INLINE PackedPtr
  load_ptr(std::memory_order order) const noexcept {
    if constexpr (kUseArmRelaxedFullWidthSeed) {
      if (kIsArchAArch64Lrcpc3 && order != std::memory_order_seq_cst) {
        return ptr_.load(order);
      }
      // Owned seeds acquire through the validating CAS. Null-owner seeds need
      // an ordered observation before returning without CAS.
      const auto seed = ptr_.load(std::memory_order_relaxed);
      if (seed.get()) {
        return seed;
      }
      if constexpr (!kIsSanitizeThread) {
        if (is_empty(seed) && split_words_unsafe()[0].load(order) == 0) {
          return {};
        }
      }
      // Ownerless or a nonempty discriminator observed after the empty seed.
      return ptr_.load(order);
    } else if constexpr (kSplitLoad) {
      const auto* words = split_words_unsafe();
      const auto first = words[0].load(order);
      if (first == 0) {
        return {};
      }
      return load_nonempty_split_seed_unsafe(words, first);
    } else {
      return ptr_.load(order);
    }
  }

  FOLLY_ALWAYS_INLINE static void add_external(BasePtr* res, int64_t c = 0) {
    assert(res);
    CountedDetail::inc_shared_count(res, EXTERNAL_OFFSET + c);
    annotate_object_leaked(res);
  }
  FOLLY_ALWAYS_INLINE static void release_external(
      PackedPtr& res, int64_t c = 0) {
    if (!res.get()) {
      return;
    }
    annotate_object_collected(res.get());
    int64_t count = res.extra() + c;
    int64_t diff = EXTERNAL_OFFSET - count;
    assert(diff >= 0);
    CountedDetail::release_shared(res.get(), diff);
  }

  FOLLY_ALWAYS_INLINE static PackedPtr get_newptr(const SharedPtr& n) {
    return get_newptr_impl<false>(n);
  }
  FOLLY_ALWAYS_INLINE static PackedPtr get_newptr(SharedPtr&& n) {
    return get_newptr_impl<true>(std::move(n));
  }
  template <bool kOwn, class S>
  FOLLY_ALWAYS_INLINE static PackedPtr get_newptr_impl(S&& n) {
    BasePtr* newval = CountedDetail::get_counted_base(n);
    auto* value = n.get();
    if (newval) {
      add_external(newval, kOwn ? -1 : 0);
    }
    if constexpr (kOwn) {
      CountedDetail::release_ptr(n);
    }
    PackedPtr newptr;
    newptr.init(newval, !newval && value ? kOwnerless : 0, value);
    return newptr;
  }

  FOLLY_ALWAYS_INLINE void init() {
    PackedPtr data;
    data.init();
    ptr_.store(data);
  }

  FOLLY_ALWAYS_INLINE bool owners_eq(
      const PackedPtr& p, const SharedPtr& expected) {
    auto* base = CountedDetail::get_counted_base(expected);
    return p.get() == base && p.value == expected.get();
  }

  FOLLY_ALWAYS_INLINE SharedPtr
  get_shared_ptr(const PackedPtr& p, bool inc = true) const {
    return CountedDetail::template get_shared_ptr_from_counted_base<T>(
        p.get(), p.value, inc);
  }

  // Returns the control block, stored object pointer and local count or
  // ownerless discriminator. Owning snapshots reserve a reference; empty and
  // ownerless snapshots do not. Split ownerless seeds need an ordered reload.
  FOLLY_ALWAYS_INLINE PackedPtr
  takeOwnedBase(std::memory_order order) const noexcept {
    const auto acquire = memory_order_load(update_order(order));
    PackedPtr local, newlocal;
    if constexpr (kSplitLoad) {
      const auto* words = split_words_unsafe();
      const auto first = words[0].load(acquire);
      if (first == 0) {
        return {};
      }
      local = load_nonempty_split_seed_unsafe(words, first);
    } else {
      local = load_ptr(acquire);
    }
    while (true) {
      if (!local.get()) {
        if constexpr (kSplitLoad) {
          // The unused PackedSyncPtr lock bit stays clear. With a null
          // owner, the only nonzero counted word is kOwnerless.
          if (std::bit_cast<std::uint64_t>(local.counted) != 0) {
            local = ptr_.load(acquire);
            if (local.get()) {
              continue;
            }
          }
        }
        return local;
      }

      if (local.extra() + 1 > EXTERNAL_OFFSET) {
        // spinlock in the rare case we have more than
        // EXTERNAL_OFFSET threads trying to access at once.
        std::this_thread::yield();
        // Force DeterministicSchedule to choose a different thread
        local = load_ptr(acquire);
        continue;
      }

      newlocal = local;
      newlocal.setExtra(newlocal.extra() + 1);
      assert(newlocal.extra() > 0);
      if (ptr_.compare_exchange_weak(local, newlocal, acquire)) {
        break;
      }
    }

    // Check if we need to push a batch from local -> global
    std::uint16_t batchcount = EXTERNAL_OFFSET / 2;
    if (newlocal.extra() > batchcount) {
      CountedDetail::inc_shared_count(newlocal.get(), batchcount);
      putOwnedBase(newlocal.get(), batchcount, order);
    }

    return newlocal;
  }

  FOLLY_NOINLINE void putOwnedBase(
      BasePtr* p, std::uint16_t count, std::memory_order mo) const noexcept {
    // Only snapshots with the non-null owner p can reach the validating CAS.
    PackedPtr local = load_ptr(std::memory_order_acquire);
    while (true) {
      if (local.get() != p) {
        break;
      }
      auto newlocal = local;
      if (local.extra() > count) {
        newlocal.setExtra(local.extra() - count);
      } else {
        // Otherwise it may be the same pointer, but someone else won
        // the compare_exchange below, local count was already made
        // global.  We decrement the global count directly instead of
        // the local one.
        break;
      }
      if (ptr_.compare_exchange_weak(local, newlocal, update_order(mo))) {
        return;
      }
    }

    CountedDetail::release_shared(p, count);
  }

  mutable AtomicPtr ptr_;
};

#else

/*
 * Lock-based fallback for platforms without the hooked implementation.
 *
 * The std::atomic_* free functions for std::shared_ptr are not used: libc++
 * implements their compare-exchange by comparing only the control block, but
 * compare-exchange must also compare the stored pointer.
 *
 * The value is kept as the two words of a std::shared_ptr<T>, the stored
 * pointer and the control-block pointer, which libc++, libstdc++ and the MSVC
 * STL all lay out in that order and which can be relocated by copying them.
 * The lowest bit of the control-block pointer, which its alignment leaves
 * zero, is the lock, so the object is no larger than a std::shared_ptr<T>.
 *
 * Every operation takes the lock, so operations on one object are totally
 * ordered, which satisfies memory_order_seq_cst. The memory_order arguments
 * are accepted for API compatibility and ignored.
 *
 * Values displaced by an operation are destroyed after the lock is released,
 * so a deleter may use the same atomic_shared_ptr.
 */
template <typename T>
class atomic_shared_ptr {
 private:
  struct Rep {
    std::uintptr_t ptr;
    std::uintptr_t ctrl;
  };
  static_assert(sizeof(std::shared_ptr<T>) == sizeof(Rep));
  static_assert(std::atomic<std::uintptr_t>::is_always_lock_free);

  static constexpr std::uintptr_t kLocked = 1;

  // Accessed only while the lock is held, or by the constructor and the
  // destructor.
  mutable std::uintptr_t ptr_ = 0;
  // The control-block pointer, with kLocked set while the lock is held.
  mutable std::atomic<std::uintptr_t> ctrl_ = 0;

  // Moves the ownership held by p into the returned Rep and leaves p empty.
  FOLLY_ALWAYS_INLINE static Rep toRep(std::shared_ptr<T>&& p) noexcept {
    Rep rep;
    std::memcpy(&rep, static_cast<const void*>(std::addressof(p)), sizeof(p));
    assert(rep.ptr == reinterpret_cast<std::uintptr_t>(p.get()));
    assert((rep.ctrl & kLocked) == 0);
    ::new (static_cast<void*>(std::addressof(p))) std::shared_ptr<T>();
    return rep;
  }

  // Returns a std::shared_ptr<T> that takes over the ownership held by rep.
  FOLLY_ALWAYS_INLINE static std::shared_ptr<T> fromRep(
      const Rep& rep) noexcept {
    std::shared_ptr<T> p;
    std::memcpy(static_cast<void*>(std::addressof(p)), &rep, sizeof(p));
    return p;
  }

  Rep lock() const noexcept {
    auto ctrl = ctrl_.load(std::memory_order_relaxed);
    detail::Sleeper sleeper;
    while (true) {
      if (ctrl & kLocked) {
        sleeper.wait();
        ctrl = ctrl_.load(std::memory_order_relaxed);
      } else if (ctrl_.compare_exchange_weak(
                     ctrl,
                     ctrl | kLocked,
                     std::memory_order_acquire,
                     std::memory_order_relaxed)) {
        return {ptr_, ctrl};
      }
    }
  }

  FOLLY_ALWAYS_INLINE void unlock(const Rep& rep) const noexcept {
    ptr_ = rep.ptr;
    ctrl_.store(rep.ctrl, std::memory_order_release);
  }

 public:
  using value_type = std::shared_ptr<T>;

  FOLLY_ALWAYS_INLINE atomic_shared_ptr() = default;
  FOLLY_ALWAYS_INLINE atomic_shared_ptr(std::nullptr_t) noexcept {}
  FOLLY_ALWAYS_INLINE atomic_shared_ptr(std::shared_ptr<T> desired) noexcept {
    const auto rep = toRep(std::move(desired));
    ptr_ = rep.ptr;
    ctrl_.store(rep.ctrl, std::memory_order_relaxed);
  }

  atomic_shared_ptr(atomic_shared_ptr const&) = delete;
  atomic_shared_ptr(atomic_shared_ptr&&) = delete;

  FOLLY_ALWAYS_INLINE ~atomic_shared_ptr() {
    fromRep({ptr_, ctrl_.load(std::memory_order_relaxed)});
  }

  FOLLY_ALWAYS_INLINE void operator=(std::nullptr_t) noexcept {
    store(nullptr);
  }
  FOLLY_ALWAYS_INLINE void operator=(std::shared_ptr<T> desired) noexcept {
    store(std::move(desired));
  }

  void operator=(atomic_shared_ptr const&) = delete;
  void operator=(atomic_shared_ptr&&) = delete;

  FOLLY_ALWAYS_INLINE /* implicit */ operator std::shared_ptr<T>()
      const noexcept {
    return load();
  }

  FOLLY_ALWAYS_INLINE bool is_lock_free() const noexcept { return false; }

  FOLLY_ALWAYS_INLINE std::shared_ptr<T> load(
      std::memory_order = std::memory_order_seq_cst) const noexcept {
    auto current = fromRep(lock());
    auto result = current;
    unlock(toRep(std::move(current)));
    return result;
  }

  FOLLY_ALWAYS_INLINE void store(
      std::shared_ptr<T> desired,
      std::memory_order order = std::memory_order_seq_cst) noexcept {
    exchange(std::move(desired), order);
  }

  FOLLY_ALWAYS_INLINE std::shared_ptr<T> exchange(
      std::shared_ptr<T> desired,
      std::memory_order = std::memory_order_seq_cst) noexcept {
    const auto previous = lock();
    unlock(toRep(std::move(desired)));
    return fromRep(previous);
  }

  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      std::shared_ptr<T>& expected,
      std::shared_ptr<T> desired,
      std::memory_order success,
      std::memory_order failure) noexcept {
    return compare_exchange_strong(
        expected, std::move(desired), success, failure);
  }

  FOLLY_ALWAYS_INLINE bool compare_exchange_weak(
      std::shared_ptr<T>& expected,
      std::shared_ptr<T> desired,
      std::memory_order order = std::memory_order_seq_cst) noexcept {
    return compare_exchange_strong(expected, std::move(desired), order);
  }

  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      std::shared_ptr<T>& expected,
      std::shared_ptr<T> desired,
      std::memory_order,
      std::memory_order) noexcept {
    auto current = fromRep(lock());
    if (current.get() == expected.get() && !current.owner_before(expected) &&
        !expected.owner_before(current)) {
      unlock(toRep(std::move(desired)));
      return true;
    }
    auto copy = current;
    unlock(toRep(std::move(current)));
    expected.swap(copy);
    return false;
  }

  FOLLY_ALWAYS_INLINE bool compare_exchange_strong(
      std::shared_ptr<T>& expected,
      std::shared_ptr<T> desired,
      std::memory_order order = std::memory_order_seq_cst) noexcept {
    return compare_exchange_strong(
        expected, std::move(desired), order, memory_order_load(order));
  }
};

static_assert(sizeof(atomic_shared_ptr<int>) == sizeof(std::shared_ptr<int>));

#endif // FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED

template <typename T>
atomic_shared_ptr(std::shared_ptr<T>) -> atomic_shared_ptr<T>;

} // namespace folly
