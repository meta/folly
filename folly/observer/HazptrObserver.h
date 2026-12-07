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

#include <atomic>
#include <cstdint>
#include <memory>

#include <folly/CppAttributes.h>
#include <folly/Synchronized.h>
#include <folly/observer/Observer.h>
#include <folly/observer/detail/ObserverManager.h>
#include <folly/synchronization/Hazptr.h>

namespace folly {
namespace observer {

/**
 * HazptrObserver implements a read-optimized Observer which caches an
 * Observer's snapshot and protects access to it using hazptrs. The cached
 * snapshot is kept up to date using a callback which fires when the original
 * observer changes. This implementation incurs an additional allocation
 * on updates making it less suitable for write-heavy workloads.
 *
 * There are 2 main APIs:
 * 1) getSnapshot: Returns a Snapshot containing a const pointer to T and guards
 *    access to it using folly::hazptr_holder. The pointer is only safe to use
 *    while the returned Snapshot object is alive.
 * 2) getLocalSnapshot: Same as getSnapshot but backed by folly::hazptr_local.
 *    This API is ~3ns faster than getSnapshot but is unsafe for the current
 *    thread to construct any other hazptr holder type objects (hazptr_holder,
 *    hazptr_array and other hazptr_local) while the returned snapshot exists.
 *
 * See folly/synchronization/Hazptr.h for more details on hazptrs.
 */
template <typename T, template <typename> class Atom = std::atomic>
class HazptrObserver {
  struct LocalHolder {
    explicit LocalHolder(uintptr_t taggedDomain)
        : isDefaultDomain_((taggedDomain & uintptr_t{1}) != 0) {
      if (isDefaultDomain_) {
        new (&local_) hazptr_local<1, Atom>();
      } else {
        // Bottom bit is 0 for non-default domains, so taggedDomain is already
        // the raw hazptr_domain<Atom>* with no unmasking needed.
        new (&holder_) hazptr_holder<Atom>(folly::make_hazard_pointer(
            *reinterpret_cast<hazptr_domain<Atom>*>(taggedDomain)));
      }
    }
    LocalHolder(const LocalHolder&) = delete;
    LocalHolder& operator=(const LocalHolder&) = delete;
    LocalHolder(LocalHolder&&) = delete;
    LocalHolder& operator=(LocalHolder&&) = delete;
    ~LocalHolder() {
      if (isDefaultDomain_) {
        local_.~hazptr_local<1, Atom>();
      } else {
        holder_.~hazptr_holder<Atom>();
      }
    }

    hazptr_holder<Atom>& get() {
      return isDefaultDomain_ ? local_[0] : holder_;
    }

   private:
    bool isDefaultDomain_;
    union {
      hazptr_local<1, Atom> local_;
      hazptr_holder<Atom> holder_;
    };
  };

  template <typename Holder>
  struct HazptrSnapshot {
    template <typename State>
    explicit HazptrSnapshot(
        const Atom<State*>& state, hazptr_domain<Atom>& domain)
        : holder_(folly::make_hazard_pointer(domain)) {
      ptr_ = get(holder_).protect(state)->snapshot_.get();
    }

    template <typename State>
    explicit HazptrSnapshot(const Atom<State*>& state, uintptr_t taggedDomain)
        : holder_(taggedDomain) {
      ptr_ = get(holder_).protect(state)->snapshot_.get();
    }

    const T& operator*() const [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
      return *get();
    }
    const T* operator->() const [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
      return get();
    }
    const T* get() const [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] { return ptr_; }

   private:
    static hazptr_holder<Atom>& get(hazptr_holder<Atom>& holder) {
      return holder;
    }
    static hazptr_holder<Atom>& get(LocalHolder& holder) {
      return holder.get();
    }

    Holder holder_;
    const T* ptr_;
  };

 public:
  using DefaultSnapshot = HazptrSnapshot<hazptr_holder<Atom>>;
  using LocalSnapshot = HazptrSnapshot<LocalHolder>;

  explicit HazptrObserver(
      Observer<T> observer,
      hazptr_domain<Atom>& domain = default_hazptr_domain<Atom>())
      : taggedDomain_{tagDomain(domain)},
        observer_(observer),
        updateObserver_(
            makeObserver([o = std::move(observer), alive = alive_, this]() {
              auto snapshot = o.getSnapshot();
              auto alivePtr = alive->rlock();
              if (!*alivePtr) {
                return folly::unit; // This instance has already been destroyed
              }
              auto oldState = state_.exchange(
                  new State(snapshot), std::memory_order_acq_rel);
              auto& dom = this->domain();
              // Release the alive lock before retiring the old state to avoid a
              // potential deadlock due to inline hazptr reclamation
              alivePtr.unlock();
              // At this point, this instance may have already been destroyed
              if (oldState != nullptr) {
                oldState->retire(dom);
              }
              return folly::unit;
            })) {}

  // updateObserver_ captures this, so we cannot move it, hence only the copy
  // constructor is defined (moves will fall back to copy).
  HazptrObserver(const HazptrObserver& r)
      : HazptrObserver(r.observer_, r.domain()) {}
  HazptrObserver& operator=(const HazptrObserver& r) {
    if (&r != this) {
      this->~HazptrObserver();
      new (this) HazptrObserver(r);
    }
    return *this;
  }

  ~HazptrObserver() {
    *alive_->wlock() = false;
    auto* state = state_.load(std::memory_order_acquire);
    if (state) {
      state->retire(domain());
    }
  }

  DefaultSnapshot getSnapshot() const {
    if (observer_detail::ObserverManager::inManagerThread()) [[unlikely]] {
      // Wait for updates
      updateObserver_.getSnapshot();
    }
    return DefaultSnapshot(state_, domain());
  }

  LocalSnapshot getLocalSnapshot() const {
    if (observer_detail::ObserverManager::inManagerThread()) [[unlikely]] {
      // Wait for updates
      updateObserver_.getSnapshot();
    }
    return LocalSnapshot(state_, taggedDomain_);
  }

  /**
   * Invoke a function with the current observed value. The snapshot is held
   * alive for the duration of the call, preventing read-after-free when
   * accessing members of the observed object.
   *
   * The return type is decayed to prevent accidentally returning a reference
   * into the snapshot's data, which would dangle after the snapshot is
   * destroyed.
   *
   * See Observer::with() for semantics.
   */
  template <typename F>
  std::decay_t<std::invoke_result_t<F, const T&>> with(F&& f) const
      noexcept(noexcept(static_cast<F&&>(f)(std::declval<const T&>()))) {
    auto snapshot = getSnapshot();
    return static_cast<F&&>(f)(*snapshot);
  }

  const Observer<T>& getUnderlyingObserver() const
      [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return observer_;
  }

 private:
  struct State : public hazptr_obj_base<State, Atom> {
    explicit State(Snapshot<T> snapshot) : snapshot_(std::move(snapshot)) {}

    Snapshot<T> snapshot_;
  };

  static uintptr_t tagDomain(hazptr_domain<Atom>& domain) {
    static_assert(alignof(hazptr_domain<Atom>) >= 2);
    const auto addr = reinterpret_cast<uintptr_t>(&domain);
    return &domain == &default_hazptr_domain<Atom>()
        ? (addr | uintptr_t{1})
        : addr;
  }

  hazptr_domain<Atom>& domain() const {
    return *reinterpret_cast<hazptr_domain<Atom>*>(
        taggedDomain_ & ~uintptr_t{1});
  }

  Atom<State*> state_{nullptr};
  std::shared_ptr<Synchronized<bool>> alive_{
      std::make_shared<Synchronized<bool>>(true)};
  // Pointer to hazptr_domain<Atom> with bottom bit set iff it is
  // default_hazptr_domain<Atom>().
  uintptr_t taggedDomain_;
  Observer<T> observer_;
  Observer<folly::Unit> updateObserver_;
};

/**
 * Same as makeObserver(...), but creates HazptrObserver.
 */
template <typename T>
HazptrObserver<T> makeHazptrObserver(Observer<T> observer) {
  return HazptrObserver<T>(std::move(observer));
}

template <typename F>
auto makeHazptrObserver(F&& creator) {
  return makeHazptrObserver(makeObserver(std::forward<F>(creator)));
}

} // namespace observer
} // namespace folly
