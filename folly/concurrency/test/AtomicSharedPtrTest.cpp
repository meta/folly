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

#include <folly/concurrency/AtomicSharedPtr.h>

#include <array>
#include <atomic>
#include <barrier>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#include <folly/Portability.h>
#include <folly/Traits.h>
#include <folly/concurrency/test/AtomicSharedPtrCounted.h>
#include <folly/portability/Config.h>
#include <folly/portability/GFlags.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/detail/AtomicUtils.h>
#include <folly/synchronization/testing/DeterministicSchedule.h>

using namespace folly;
using namespace folly::test;
using namespace std;
static int c_count{0};
static int d_count{0};

using DSched = DeterministicSchedule;

DEFINE_int64(seed, 0, "Seed for random number generators");
DEFINE_int32(num_threads, 32, "Number of threads");

struct foo {
  foo() { c_count++; }
  ~foo() { d_count++; }
};

TEST(AtomicSharedPtr, operators) {
  atomic_shared_ptr<int> fooptr;
#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED
  std::atomic<std::array<std::uint64_t, 2>> probe{};
  EXPECT_EQ(fooptr.is_lock_free(), probe.is_lock_free());
#else
  EXPECT_FALSE(fooptr.is_lock_free());
#endif
  auto i = new int(5);
  std::shared_ptr<int> s(i);
  fooptr.store(s);
  shared_ptr<int> bar(fooptr);
  EXPECT_TRUE(fooptr.compare_exchange_strong(s, nullptr));
  s.reset();
  bar.reset();
}

TEST(AtomicSharedPtr, exchange) {
  atomic_shared_ptr<int> fooptr;
  auto a = make_shared<int>(1);
  fooptr.store(std::move(a));
  auto b = fooptr.exchange(make_shared<int>());
  EXPECT_EQ(*b, 1);
}

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED
namespace {
template <typename T>
class mutex_atomic {
 public:
  bool is_lock_free() const noexcept { return false; }

  T load(std::memory_order) const {
    std::lock_guard lock(mutex_);
    return value_;
  }
  void store(T value, std::memory_order = std::memory_order_seq_cst) {
    std::lock_guard lock(mutex_);
    value_ = value;
  }
  T exchange(T value, std::memory_order) {
    std::lock_guard lock(mutex_);
    const auto old = value_;
    value_ = value;
    return old;
  }
  bool compare_exchange_weak(
      T& expected, T desired, std::memory_order, std::memory_order) {
    std::lock_guard lock(mutex_);
    if (std::memcmp(&value_, &expected, sizeof(T)) != 0) {
      expected = value_;
      return false;
    }
    value_ = desired;
    return true;
  }
  bool compare_exchange_weak(T& expected, T desired, std::memory_order order) {
    return compare_exchange_weak(
        expected, desired, order, folly::memory_order_load(order));
  }

 private:
  mutable std::mutex mutex_;
  T value_{};
};
} // namespace

TEST(AtomicSharedPtr, IsLockFreeWithMutexAtomic) {
  atomic_shared_ptr<int, mutex_atomic> ptr(std::make_shared<int>(7));
  EXPECT_FALSE(ptr.is_lock_free());
  EXPECT_EQ(*ptr.load(), 7);
  ptr.store(std::make_shared<int>(11));
  auto old = ptr.exchange({});
  EXPECT_EQ(*old, 11);
  EXPECT_EQ(ptr.load().get(), nullptr);
}
#endif

TEST(AtomicSharedPtr, PointerBlockVarieties) {
  // Allocation and deleter choices preserve shared-pointer CAS identity.
  atomic_shared_ptr<int> asp;
  auto check = [&](std::shared_ptr<int> s, int expect, bool direct) {
    asp.store(s);
    auto loaded = asp.load();
    EXPECT_EQ(loaded.get(), s.get());
    EXPECT_EQ(*loaded, expect);
    auto desired = std::make_shared<int>(expect + 1);
    if (direct) {
      EXPECT_TRUE(asp.compare_exchange_strong(s, desired));
    } else {
      asp.store(desired);
    }
    EXPECT_EQ(asp.load().get(), desired.get());
  };
  // NOLINTNEXTLINE(facebook-hte-SharedPtrFromNew)
  check(std::shared_ptr<int>(new int(1)), 1, true);
  check(std::shared_ptr<int>(new int(2), std::default_delete<int>()), 2, true);
  // Stateful deleters retain their original pointer and ownership.
  int tag = 0;
  auto deleter = [&tag](int* p) {
    ++tag;
    delete p;
  };
  check(std::shared_ptr<int>(new int(3), deleter), 3, true);
  EXPECT_EQ(tag, 1);
}

struct IncompleteType; // Deliberately never defined in this TU.

TEST(AtomicSharedPtr, IncompleteType) {
  atomic_shared_ptr<IncompleteType> asp;
  asp.store(std::shared_ptr<IncompleteType>{});
  EXPECT_EQ(asp.load(), nullptr);
}

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED
TEST(AtomicSharedPtr, BlockDecodingIgnoresT) {
  // Supplied object pointers round-trip independently of T's completeness.
  struct Polymorphic {
    virtual ~Polymorphic() = default;
  };
  using internals = folly::detail::shared_ptr_internals;
  auto check = [](const std::shared_ptr<Polymorphic>& s) {
    auto* base = internals::get_counted_base(s);
    auto complete =
        internals::get_shared_ptr_from_counted_base<Polymorphic>(base, s.get());
    auto incomplete =
        internals::get_shared_ptr_from_counted_base<IncompleteType>(
            base, reinterpret_cast<IncompleteType*>(s.get()));
    EXPECT_EQ(complete.get(), s.get());
    EXPECT_EQ(static_cast<const void*>(incomplete.get()), s.get());
  };
  check(std::make_shared<Polymorphic>());
  // NOLINTNEXTLINE(facebook-hte-SharedPtrFromNew)
  check(std::shared_ptr<Polymorphic>(new Polymorphic()));
}
#endif

TEST(AtomicSharedPtr, OverAlignedMakeShared) {
  // Over-aligned objects retain their original pointer and ownership.
  struct alignas(64) OverAligned {
    int value = 7;
  };
  atomic_shared_ptr<OverAligned> asp;
  auto s = std::make_shared<OverAligned>();
  asp.store(s);
  EXPECT_EQ(asp.load().get(), s.get());
  EXPECT_EQ(asp.load()->value, 7);
  auto desired = std::make_shared<OverAligned>();
  desired->value = 11;
  EXPECT_TRUE(asp.compare_exchange_strong(s, desired));
  EXPECT_EQ(asp.load()->value, 11);
}

TEST(AtomicSharedPtr, AbstractType) {
  struct Base {
    virtual ~Base() = default;
    virtual int f() const = 0;
  };
  struct Derived : Base {
    int f() const override { return 7; }
  };
  // Base pointers retain ownership of their concrete derived objects.
  atomic_shared_ptr<Base> asp;
  auto s = std::shared_ptr<Base>(std::make_shared<Derived>());
  asp.store(s);
  EXPECT_EQ(asp.load()->f(), 7);
  // NOLINTNEXTLINE(facebook-hte-SharedPtrFromNew)
  auto s2 = std::shared_ptr<Base>(new Derived());
  auto prev = asp.exchange(s2);
  EXPECT_EQ(prev->f(), 7);
  EXPECT_EQ(asp.load()->f(), 7);
  EXPECT_TRUE(asp.compare_exchange_strong(s2, s));
  EXPECT_EQ(asp.load().get(), s.get());
}

TEST(AtomicSharedPtr, foo) {
  c_count = 0;
  d_count = 0;
  {
    atomic_shared_ptr<foo> fooptr;
    fooptr.store(make_shared<foo>());
    EXPECT_EQ(1, c_count);
    EXPECT_EQ(0, d_count);
    {
      auto res = fooptr.load();
      EXPECT_EQ(1, c_count);
      EXPECT_EQ(0, d_count);
    }
    EXPECT_EQ(1, c_count);
    EXPECT_EQ(0, d_count);
  }
  EXPECT_EQ(1, c_count);
  EXPECT_EQ(1, d_count);
}

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED

TEST(AtomicSharedPtr, counted) {
  c_count = 0;
  d_count = 0;
  {
    atomic_shared_ptr<foo, std::atomic, counted_ptr_internals<std::atomic>>
        fooptr;
    fooptr.store(make_counted<std::atomic, foo>());
    EXPECT_EQ(1, c_count);
    EXPECT_EQ(0, d_count);
    {
      auto res = fooptr.load();
      EXPECT_EQ(1, c_count);
      EXPECT_EQ(0, d_count);
    }
    EXPECT_EQ(1, c_count);
    EXPECT_EQ(0, d_count);
  }
  EXPECT_EQ(1, c_count);
  EXPECT_EQ(1, d_count);
}

TEST(AtomicSharedPtr, CountedFactoryForwardsArguments) {
  struct Value {
    Value(int& reference, std::unique_ptr<int> owned)
        : reference(&reference), owned(std::move(owned)) {}
    int* reference;
    std::unique_ptr<int> owned;
  };
  int reference = 7;
  auto ptr = counted_ptr_internals<>::make_ptr<Value>(
      reference, std::make_unique<int>(11));
  EXPECT_EQ(ptr->reference, &reference);
  EXPECT_EQ(*ptr->owned, 11);
}

TEST(AtomicSharedPtr, counted2) {
  auto foo = make_counted<std::atomic, bool>();
  atomic_shared_ptr<bool, std::atomic, counted_ptr_internals<std::atomic>>
      fooptr(foo);
  fooptr.store(foo);
  fooptr.load();
}

TEST(AtomicSharedPtr, CountedAliasingLifetime) {
  c_count = 0;
  d_count = 0;
  using Ptr = counted_ptr<int>;
  using AtomicPtr =
      atomic_shared_ptr<int, std::atomic, counted_ptr_internals<>>;
  int value = 7;
  auto owner = make_counted<std::atomic, foo>();
  Ptr alias(owner, &value);
  owner.reset();
  AtomicPtr ptr(std::move(alias));
  // NOLINTNEXTLINE(bugprone-use-after-move)
  EXPECT_EQ(alias.get(), nullptr);
  // NOLINTNEXTLINE(bugprone-use-after-move)
  EXPECT_EQ(alias.use_count(), 0);
  auto loaded = ptr.load();
  EXPECT_EQ(loaded.get(), &value);
  EXPECT_EQ(*loaded, 7);
  ptr.store({});
  EXPECT_EQ(d_count, 0);
  loaded.reset();
  EXPECT_EQ(d_count, 1);

  ptr.store(Ptr(make_counted<std::atomic, foo>(), nullptr));
  loaded = ptr.load();
  EXPECT_EQ(loaded.get(), nullptr);
  EXPECT_GT(loaded.use_count(), 0);
  ptr.store({});
  EXPECT_EQ(d_count, 1);
  loaded.reset();
  EXPECT_EQ(d_count, 2);

  ptr.store(Ptr(Ptr{}, &value));
  loaded = ptr.exchange({});
  EXPECT_EQ(loaded.get(), &value);
  EXPECT_EQ(loaded.use_count(), 0);
  loaded.reset();
  EXPECT_EQ(c_count, 2);
  EXPECT_EQ(d_count, 2);
}

#endif

TEST(AtomicSharedPtr, ConstTest) {
  const auto a(std::make_shared<foo>());
  atomic_shared_ptr<foo> atom;
  atom.store(a);

  atomic_shared_ptr<const foo> catom;
}

// make_shared<T> blocks stored in atomic_shared_ptr<const T> must not be
// treated as aliased: compare_exchange has to match the stored block.
TEST(AtomicSharedPtr, ConstOfMakeSharedCompareExchange) {
  atomic_shared_ptr<const int> atom(std::make_shared<int>(0));
  for (int i = 0; i < 100; ++i) {
    auto expected = atom.load();
    EXPECT_TRUE(atom.compare_exchange_strong(
        expected, std::make_shared<int>(*expected + 1)));
  }
  EXPECT_EQ(*atom.load(), 100);
}

// Aliased shared pointers preserve their pointer and ownership in CAS.
TEST(AtomicSharedPtr, AliasedCompareExchange) {
  auto owner = std::make_shared<std::pair<int, int>>(0, 0);
  atomic_shared_ptr<int> atom(std::shared_ptr<int>(owner, &owner->second));
  for (int i = 0; i < 100; ++i) {
    auto expected = atom.load();
    auto next = std::make_shared<std::pair<int, int>>(0, *expected + 1);
    EXPECT_TRUE(atom.compare_exchange_strong(
        expected, std::shared_ptr<int>(next, &next->second)));
  }
  EXPECT_EQ(*atom.load(), 100);
}

TEST(AtomicSharedPtr, AliasingConstructorTest) {
  c_count = 0;
  d_count = 0;
  auto a = std::make_shared<foo>();
  auto b = new foo;
  auto alias = std::shared_ptr<foo>(a, b);

  atomic_shared_ptr<foo> asp;
  asp.store(alias);
  a.reset();
  alias.reset();
  auto res1 = asp.load();
  auto res2 = asp.exchange(nullptr);
  EXPECT_EQ(b, res1.get());
  EXPECT_EQ(b, res2.get());
  EXPECT_EQ(2, c_count);
  EXPECT_EQ(0, d_count);
  res1.reset();
  res2.reset();
  EXPECT_EQ(2, c_count);
  EXPECT_EQ(1, d_count);
  delete b;
  EXPECT_EQ(2, c_count);
  EXPECT_EQ(2, d_count);
}

TEST(AtomicSharedPtr, AliasingWithNoControlBlockConstructorTest) {
  long value = 0;
  atomic_shared_ptr<long> ptr{shared_ptr<long>{shared_ptr<long>{}, &value}};
  EXPECT_EQ(ptr.load().get(), &value);
}

TEST(AtomicSharedPtr, AliasingWithNullptrConstructorTest) {
  c_count = 0;
  d_count = 0;
  atomic_shared_ptr<foo> ptr{shared_ptr<foo>{std::make_shared<foo>(), nullptr}};
  EXPECT_EQ(ptr.load().get(), nullptr);
  // Verify that atomic_shared_ptr is holding the underlying object.
  EXPECT_EQ(d_count, 0);
  ptr.store({});
  EXPECT_EQ(d_count, 1);
}

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED

TEST(AtomicSharedPtr, MaxPtrs) {
  shared_ptr<long> p(new long);
  constexpr size_t max_atomic_shared_ptrs = 262144;
  auto ptrs =
      std::make_unique<atomic_shared_ptr<long>[]>(max_atomic_shared_ptrs);
  for (size_t i = 0; i < max_atomic_shared_ptrs - 1; i++) {
    ptrs[i].store(p);
  }
  atomic_shared_ptr<long> fail;
  EXPECT_DEATH(fail.store(p), "");
}

TEST(AtomicSharedPtr, DeterministicTest) {
  DSched sched(DSched::uniform(FLAGS_seed));

  auto foo = make_counted<DeterministicAtomic, bool>();
  atomic_shared_ptr<
      bool,
      DeterministicAtomic,
      counted_ptr_internals<DeterministicAtomic>>
      fooptr(foo);
  std::vector<std::thread> threads(FLAGS_num_threads);
  for (int tid = 0; tid < FLAGS_num_threads; ++tid) {
    threads[tid] = DSched::thread([&]() {
      for (int i = 0; i < 1000; i++) {
        auto l = fooptr.load();
        EXPECT_TRUE(l.get() != nullptr);
        fooptr.compare_exchange_strong(l, l);
        fooptr.store(make_counted<DeterministicAtomic, bool>());
        EXPECT_FALSE(fooptr.compare_exchange_strong(
            l, make_counted<DeterministicAtomic, bool>()));
      }
    });
  }
  for (auto& t : threads) {
    DSched::join(t);
  }
}

#endif

TEST(AtomicSharedPtr, StressTest) {
  constexpr size_t kExternalOffset = 0x2000;

  atomic_shared_ptr<bool> ptr;
  std::atomic<size_t> num_loads = 0;
  std::atomic<size_t> num_stores = 0;

  // DeterministicSchedule is too slow for the number of iterations required
  // here, and we need a test that exercises the native atomics.
  std::vector<std::thread> threads;
  for (int tid = 0; tid < FLAGS_num_threads; ++tid) {
    threads.emplace_back([&] {
      shared_ptr<bool> v;
      for (size_t i = 0; i < 16 * kExternalOffset; ++i) {
        // Each time we've gone through a few local -> global batches, replace
        // the pointer to contend with other load()s. This also does the first
        // initialization, and a few threads may see nullptr for a while.
        if (num_loads++ % (kExternalOffset * 2) == 0) {
          auto newv = std::make_shared<bool>();
          // Alternate between store and CAS.
          if (num_stores++ % 2 == 0) {
            ptr.store(std::move(newv), std::memory_order_acq_rel);
          } else {
            v = ptr.load(std::memory_order_relaxed);
            ptr.compare_exchange_strong(
                v,
                std::move(newv),
                std::memory_order_acq_rel,
                std::memory_order_relaxed);
          }
        }
        // Increments the local count and decrements the external one,
        // eventually forcing a batch transfer.
        v = ptr.load(std::memory_order_acquire);
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
}

TEST(AtomicSharedPtr, ArrayStoredPointer) {
  const auto check =
      []<typename T>(
          std::shared_ptr<T> owner, const std::shared_ptr<T>& desired) {
        atomic_shared_ptr<T> ptr(owner);
        auto loaded = ptr.load();
        EXPECT_EQ(loaded.get(), owner.get());
        EXPECT_EQ(loaded[0], 7);
        EXPECT_EQ(loaded[1], 11);
        EXPECT_FALSE(loaded.owner_before(owner));
        EXPECT_FALSE(owner.owner_before(loaded));
        EXPECT_TRUE(ptr.compare_exchange_strong(loaded, desired));
        EXPECT_EQ(ptr.load().get(), desired.get());
        auto exchanged = ptr.exchange({});
        EXPECT_EQ(exchanged.get(), desired.get());
        EXPECT_FALSE(exchanged.owner_before(desired));
        EXPECT_FALSE(desired.owner_before(exchanged));
        EXPECT_EQ(ptr.load().get(), nullptr);
        EXPECT_EQ(ptr.load().use_count(), 0);
        loaded.reset();
        EXPECT_EQ(owner.use_count(), 1);
      };
  check(
      std::shared_ptr<int[]>(new int[2]{7, 11}), // NOLINT
      std::shared_ptr<int[]>(new int[2]{})); // NOLINT
  check(
      std::shared_ptr<int[2]>(new int[2]{7, 11}), // NOLINT
      std::shared_ptr<int[2]>(new int[2]{})); // NOLINT
  check(
      std::shared_ptr<const int[]>(new int[2]{7, 11}), // NOLINT
      std::shared_ptr<const int[]>(new int[2]{})); // NOLINT
}

TEST(AtomicSharedPtr, SameOwnerDifferentPointerCompareExchange) {
  auto owner = std::make_shared<std::pair<int, int>>(7, 11);
  auto first = std::shared_ptr<int>(owner, &owner->first);
  auto second = std::shared_ptr<int>(owner, &owner->second);
  atomic_shared_ptr<int> ptr(first);
  auto expected = second;
  auto desired = std::make_shared<int>(13);
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, desired));
  EXPECT_EQ(expected.get(), first.get());
  EXPECT_FALSE(expected.owner_before(first));
  EXPECT_FALSE(first.owner_before(expected));
  EXPECT_EQ(ptr.load().get(), first.get());
}

TEST(AtomicSharedPtr, SamePointerDifferentOwnerCompareExchange) {
  int value = 7;
  auto first = std::shared_ptr<int>(&value, [](int*) {});
  auto second = std::shared_ptr<int>(&value, [](int*) {});
  atomic_shared_ptr<int> ptr(second);
  auto expected = first;
  auto desired = std::make_shared<int>(13);
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, desired));
  EXPECT_EQ(expected.get(), &value);
  EXPECT_FALSE(expected.owner_before(second));
  EXPECT_FALSE(second.owner_before(expected));
  EXPECT_EQ(ptr.load().get(), &value);
  expected = first;
  EXPECT_FALSE(ptr.compare_exchange_weak(expected, desired));
  EXPECT_FALSE(expected.owner_before(second));
  EXPECT_FALSE(second.owner_before(expected));
}

TEST(AtomicSharedPtr, OwningNullCompareExchange) {
  auto owner = std::make_shared<int>(7);
  auto owning_null = std::shared_ptr<int>(owner, nullptr);
  atomic_shared_ptr<int> ptr(owning_null);
  std::shared_ptr<int> expected;
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, {}));
  EXPECT_EQ(expected.get(), nullptr);
  EXPECT_FALSE(expected.owner_before(owner));
  EXPECT_FALSE(owner.owner_before(expected));
  EXPECT_TRUE(ptr.compare_exchange_strong(expected, {}));
  EXPECT_EQ(ptr.load().get(), nullptr);
  EXPECT_EQ(ptr.load().use_count(), 0);
  expected = owning_null;
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, {}));
  EXPECT_EQ(expected.use_count(), 0);
  owning_null.reset();
  EXPECT_EQ(owner.use_count(), 1);
}

TEST(AtomicSharedPtr, OwningNullStoreLoadKeepsOwnerAlive) {
  auto owner = std::make_shared<int>(7);
  const std::weak_ptr<int> lifetime(owner);

  atomic_shared_ptr<int> ptr;
  ptr.store(std::shared_ptr<int>(owner, nullptr));
  owner.reset();
  ASSERT_FALSE(lifetime.expired());

  auto loaded = ptr.load();
  EXPECT_EQ(loaded.get(), nullptr);
  EXPECT_FALSE(loaded.owner_before(lifetime));
  EXPECT_FALSE(lifetime.owner_before(loaded));

  ptr.store({});
  EXPECT_FALSE(lifetime.expired());
  loaded.reset();
  EXPECT_TRUE(lifetime.expired());
}

TEST(AtomicSharedPtr, OwnerlessCompareExchangeAndExchange) {
  int value = 7;
  auto ownerless = std::shared_ptr<int>(std::shared_ptr<int>{}, &value);
  atomic_shared_ptr<int> ptr(ownerless);
  std::shared_ptr<int> expected;
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, {}));
  EXPECT_EQ(expected.get(), &value);
  EXPECT_EQ(expected.use_count(), 0);
  auto old = ptr.exchange({});
  EXPECT_EQ(old.get(), &value);
  EXPECT_EQ(old.use_count(), 0);
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, ownerless));
  EXPECT_EQ(expected.get(), nullptr);
  EXPECT_EQ(expected.use_count(), 0);
  EXPECT_TRUE(ptr.compare_exchange_strong(expected, ownerless));
  expected = ownerless;
  EXPECT_TRUE(ptr.compare_exchange_strong(expected, {}));
  expected.reset();
  EXPECT_TRUE(ptr.compare_exchange_strong(expected, {}));
  ptr.store(std::shared_ptr<int>(std::shared_ptr<int>{}, nullptr));
  EXPECT_TRUE(ptr.compare_exchange_strong(expected, {}));
}

TEST(AtomicSharedPtr, DeleterReentersAtomic) {
  // Deleters of values that an operation displaces can use the same atomic.
  int value = 7;
  int deletions = 0;
  atomic_shared_ptr<int> ptr;
  const auto reentrant = [&] {
    return std::shared_ptr<int>(&value, [&](int*) {
      ++deletions;
      EXPECT_NE(ptr.load(), nullptr);
      ptr.store(std::make_shared<int>(deletions));
    });
  };

  ptr.store(reentrant());
  ptr.store(std::make_shared<int>(0));
  EXPECT_EQ(deletions, 1);
  EXPECT_EQ(*ptr.load(), 1);

  auto expected = reentrant();
  EXPECT_FALSE(ptr.compare_exchange_strong(expected, reentrant()));
  EXPECT_EQ(deletions, 3);
  EXPECT_EQ(*ptr.load(), 3);
  EXPECT_EQ(*expected, 1);

  // Leave no reentrant value for the destructor, even if a check above fails.
  ptr.store(nullptr);
}

#if FOLLY_HAS_ATOMIC_SHARED_PTR_HOOKED

static_assert(sizeof(atomic_shared_ptr<int>) == 16);
static_assert(alignof(atomic_shared_ptr<int>) == 16);

namespace {
std::atomic<unsigned>& atomic_accesses() {
  static std::atomic<unsigned> count{0};
  return count;
}

template <typename T>
class access_counting_atomic : public std::atomic<T> {
  using Base = std::atomic<T>;

 public:
  using Base::Base;
  T load(std::memory_order order) const noexcept {
    ++atomic_accesses();
    return Base::load(order);
  }
  void store(T value, std::memory_order order = std::memory_order_seq_cst) {
    ++atomic_accesses();
    Base::store(value, order);
  }
  T exchange(T value, std::memory_order order) {
    ++atomic_accesses();
    return Base::exchange(value, order);
  }
  bool compare_exchange_weak(
      T& expected,
      T desired,
      std::memory_order success,
      std::memory_order failure) {
    ++atomic_accesses();
    return Base::compare_exchange_weak(expected, desired, success, failure);
  }
  bool compare_exchange_weak(T& expected, T desired, std::memory_order order) {
    const auto failure = folly::detail::default_failure_memory_order(order);
    return compare_exchange_weak(expected, desired, order, failure);
  }
};
} // namespace

TEST(AtomicSharedPtr, InjectedAtomicObservesAllLoads) {
  atomic_shared_ptr<int, access_counting_atomic> ptr;
  atomic_accesses().store(0);
  EXPECT_EQ(ptr.load().get(), nullptr);
  EXPECT_GT(atomic_accesses().load(), 0);
  ptr.store(std::make_shared<int>(7));
  atomic_accesses().store(0);
  EXPECT_EQ(*ptr.load(), 7);
  EXPECT_GT(atomic_accesses().load(), 1);
}

TEST(AtomicSharedPtr, DeterministicSharedPtrAliases) {
  auto check = []<typename Internals>(tag_t<Internals>) {
    DSched sched(DSched::uniform(FLAGS_seed));
    using Ptr = typename Internals::template CountedPtr<int>;
    auto owner = Internals::template make_ptr<std::pair<int, int>>(7, 11);
    int value = 13;
    const std::array values{
        Ptr(owner, &owner->first),
        Ptr(owner, &owner->second),
        Ptr(owner, nullptr),
        Ptr(Ptr{}, &value),
        Ptr{},
    };
    atomic_shared_ptr<int, DeterministicAtomic, Internals> ptr(values[0]);
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (unsigned tid = 0; tid < 4; ++tid) {
      threads.emplace_back(DSched::thread([&, tid] {
        for (unsigned i = 0; i < 100; ++i) {
          auto loaded = ptr.load();
          if (loaded.get()) {
            EXPECT_TRUE(*loaded == 7 || *loaded == 11 || *loaded == 13);
          }
          if (loaded.get() == &value) {
            EXPECT_EQ(loaded.use_count(), 0);
          }
          ptr.compare_exchange_strong(
              loaded, values[(i + tid) % values.size()]);
        }
      }));
    }
    for (auto& thread : threads) {
      DSched::join(thread);
    }
    ptr.store({});
    EXPECT_EQ(owner.use_count(), 4);
  };
  check(tag_t<folly::detail::shared_ptr_internals>{});
  check(tag_t<counted_ptr_internals<DeterministicAtomic>>{});
}

#endif

TEST(AtomicSharedPtr, SameOwnerAliasBatchAccounting) {
  auto owner = std::make_shared<std::pair<int, int>>(7, 11);
  const std::array values{
      std::shared_ptr<int>(owner, &owner->first),
      std::shared_ptr<int>(owner, &owner->second),
  };
  {
    atomic_shared_ptr<int> ptr(values[0]);
    std::barrier start(3);
    std::atomic<unsigned> loads{0};
    auto reader = [&] {
      start.arrive_and_wait();
      for (unsigned i = 0; i < 65536; ++i) {
        loads.fetch_add(1, std::memory_order_relaxed);
        auto loaded = ptr.load(std::memory_order_relaxed);
        EXPECT_TRUE(
            loaded.get() == &owner->first || loaded.get() == &owner->second);
        EXPECT_TRUE(*loaded == 7 || *loaded == 11);
      }
    };
    std::thread first(reader);
    std::thread second(reader);
    start.arrive_and_wait();
    for (unsigned i = 1; i < 32; ++i) {
      while (loads.load(std::memory_order_relaxed) < i * 4097) {
        std::this_thread::yield();
      }
      ptr.store(values[i & 1], std::memory_order_relaxed);
    }
    first.join();
    second.join();
    ptr.store({});
  }
  EXPECT_EQ(owner.use_count(), 3);
}

TEST(AtomicSharedPtr, MixedRepresentationStress) {
  int ownerless_value = 13;
  std::atomic<unsigned> alive{0};
  std::atomic<unsigned> done{0};
  std::barrier start(6);
  atomic_shared_ptr<int> ptr;
  std::vector<std::thread> threads;
  auto make_owner = [&] {
    ++alive;
    return std::shared_ptr<std::pair<int, int>>(
        new std::pair<int, int>(7, 11), // NOLINT
        [&](auto* p) {
          delete p;
          --alive;
        });
  };
  for (unsigned writer = 0; writer < 2; ++writer) {
    threads.emplace_back([&, writer] {
      start.arrive_and_wait();
      for (unsigned i = 0; i < 16384; ++i) {
        switch ((i + writer) % 5) {
          case 0:
            ptr.store({});
            break;
          case 1:
            ptr.store(
                std::shared_ptr<int>(std::shared_ptr<int>{}, &ownerless_value));
            break;
          case 2: {
            auto owner = make_owner();
            ptr.store(std::shared_ptr<int>(owner, &owner->first));
            break;
          }
          case 3: {
            auto owner = make_owner();
            ptr.store(std::shared_ptr<int>(owner, &owner->second));
            break;
          }
          case 4:
            ptr.store(std::shared_ptr<int>(make_owner(), nullptr));
            break;
        }
      }
      ++done;
    });
  }
  for (unsigned reader = 0; reader < 4; ++reader) {
    threads.emplace_back([&] {
      start.arrive_and_wait();
      do {
        auto loaded = ptr.load(std::memory_order_relaxed);
        if (loaded.get() == &ownerless_value) {
          EXPECT_EQ(loaded.use_count(), 0);
          EXPECT_EQ(*loaded, 13);
        } else if (loaded.get()) {
          EXPECT_GE(loaded.use_count(), 1);
          EXPECT_TRUE(*loaded == 7 || *loaded == 11);
        }
      } while (done.load() != 2);
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  ptr.store({});
  EXPECT_EQ(alive.load(), 0);
}

TEST(AtomicSharedPtr, EmptyLoadAcquiresPublication) {
  constexpr std::array orders{
      std::memory_order_acquire,
      std::memory_order_seq_cst,
  };
  constexpr unsigned iterations = kIsSanitizeThread ? 32 : 256;
  for (const auto order : orders) {
    for (unsigned i = 0; i < iterations; ++i) {
      atomic_shared_ptr<int> ptr(std::make_shared<int>(7));
      int published = 0;
      std::thread writer([&] {
        published = 42;
        ptr.store({}, std::memory_order_release);
      });
      while (ptr.load(order)) {
        std::this_thread::yield();
      }
      EXPECT_EQ(published, 42);
      writer.join();
    }
  }
}

TEST(AtomicSharedPtr, Leak) {
  static auto& ptr = *new atomic_shared_ptr<int>();
  ptr.store(std::make_shared<int>(3), std::memory_order_relaxed);
  EXPECT_EQ(3, *ptr.load(std::memory_order_relaxed));
}
