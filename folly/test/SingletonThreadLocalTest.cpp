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

#ifndef _WIN32
#include <dlfcn.h>
#endif

#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include <folly/synchronization/test/Barrier.h>

#include <folly/SingletonThreadLocal.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <folly/io/FsUtil.h>
#include <folly/lang/Keep.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Latch.h>
#include <folly/testing/TestUtil.h>

using namespace folly;

extern "C" FOLLY_KEEP int* check() {
  return &SingletonThreadLocal<int>::get();
}

namespace {
static std::atomic<std::size_t> fooCreatedCount{0};
static std::atomic<std::size_t> fooDeletedCount{0};
struct Foo {
  Foo() { ++fooCreatedCount; }
  ~Foo() { ++fooDeletedCount; }
};
using FooSingletonTL = SingletonThreadLocal<Foo>;
} // namespace

TEST(SingletonThreadLocalTest, TryGet) {
  struct Foo {};
  using FooTL = SingletonThreadLocal<Foo>;
  EXPECT_EQ(nullptr, FooTL::try_get());
  FooTL::get();
  EXPECT_NE(nullptr, FooTL::try_get());
  EXPECT_EQ(&FooTL::get(), FooTL::try_get());
}

TEST(SingletonThreadLocalTest, TryGetDuringThreadExit) {
  struct Tag {};
  using IntTL = SingletonThreadLocal<int, Tag>;
  struct Probe {
    int* expected = nullptr;
    int* checks = nullptr;

    ~Probe() {
      EXPECT_TRUE(threadlocal_detail::StaticMetaBase::dying());
      EXPECT_EQ(expected, IntTL::try_get_during_thread_exit());
      ++*checks;
    }
  };

  ThreadLocal<Probe, Tag> probe;
  int checks = 0;
  std::thread([&] {
    // Allocate the probe's slot first so it runs before the singleton's dtor.
    auto& p = *probe;
    p.checks = &checks;
    p.expected = &IntTL::get();
  }).join();
  std::thread([&] { probe->checks = &checks; }).join();
  EXPECT_EQ(2, checks);
}

TEST(SingletonThreadLocalTest, OneSingletonPerThread) {
  static constexpr std::size_t targetThreadCount{64};
  folly::Latch allSingletonsCreated(targetThreadCount);
  Synchronized<std::unordered_set<Foo*>> fooAddresses{};
  std::vector<std::thread> threads{};
  auto threadFunction = [&fooAddresses, &allSingletonsCreated] {
    fooAddresses.wlock()->emplace(&FooSingletonTL::get());
    // Prevent SingletonThreadLocal's internal cache from re-using
    // objects across threads by
    // keeping each thread alive until all the threads have a
    // SingletonThreadLocal.
    allSingletonsCreated.arrive_and_wait();
  };
  {
    for (std::size_t threadCount{0}; threadCount < targetThreadCount;
         ++threadCount) {
      threads.emplace_back(threadFunction);
    }
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(threads.size(), fooAddresses.rlock()->size());
  EXPECT_EQ(threads.size(), fooCreatedCount);
  EXPECT_EQ(threads.size(), fooDeletedCount);
}

TEST(SingletonThreadLocalTest, DefaultMake) {
  struct Foo {
    int a = 4;
    Foo() = default;
    Foo(Foo&&) = delete;
    Foo& operator=(Foo&&) = delete;
  };
  struct Tag {};
  auto& single = SingletonThreadLocal<Foo, Tag>::get();
  EXPECT_EQ(4, single.a);
}

TEST(SingletonThreadLocalTest, SameTypeMake) {
  struct Foo {
    int a, b;
    Foo(int a_, int b_) : a(a_), b(b_) {}
    Foo(Foo&&) = default;
    Foo& operator=(Foo&&) = default;
  };
  struct Tag {};
  struct Make {
    Foo operator()() const { return Foo(3, 4); }
  };
  auto& single = SingletonThreadLocal<Foo, Tag, Make>::get();
  EXPECT_EQ(4, single.b);
}

TEST(SingletonThreadLocalTest, ReferenceConvertibleTypeMake) {
  struct Foo {
    int b = 3;
  };
  struct A {
    int a = 2;
  };
  struct C {
    int c = 4;
  };
  struct Bar : A, Foo, C {};
  struct Tag {};
  using Make = detail::DefaultMake<Bar>;
  auto& foo = SingletonThreadLocal<Foo, Tag, Make>::get();
  EXPECT_EQ(3, foo.b);
  auto& bar = static_cast<Bar&>(foo);
  EXPECT_EQ(2, bar.a);
}

TEST(SingletonThreadLocalTest, AccessAfterFastPathDestruction) {
  static std::atomic<int> counter{};
  struct Foo {
    int i = 3;
  };
  struct Bar {
    ~Bar() { counter += SingletonThreadLocal<Foo>::get().i; }
  };
  auto th = std::thread([] {
    SingletonThreadLocal<Bar>::get();
    counter += SingletonThreadLocal<Foo>::get().i;
  });
  th.join();
  EXPECT_EQ(6, counter);
}

TEST(ThreadLocal, DependencyTest) {
  using Data = folly::ThreadLocalPtr<int>;

  struct mytag {};

  using SingletonInt = SingletonThreadLocal<int>;
  struct barstruct {
    ~barstruct() {
      SingletonInt::get()++;
      Data data;
      data.reset(new int(0));
    }
  };
  using BarSingleton = SingletonThreadLocal<barstruct, mytag>;

  std::thread([&]() {
    Data data;
    data.reset(new int(0));
    SingletonInt::get();
    BarSingleton::get();
  }).join();
}

TEST(SingletonThreadLocalTest, Reused) {
  for (auto i = 0u; i < 2u; ++i) {
    FOLLY_DECLARE_REUSED(data, std::string);
    if (i == 0u) {
      data = "hello";
    }
    EXPECT_EQ(i == 0u ? "hello" : "", data);
  }
}

TEST(SingletonThreadLocalTest, ReusedWithPrivateClear) {
  struct Data {
    static int use() {
      FOLLY_DECLARE_REUSED(data, Data);
      return ++data.value;
    }

   private:
    void clear() { value = 0; }

    int value = 0;
  };
  EXPECT_EQ(1, Data::use());
  EXPECT_EQ(1, Data::use());
}

TEST(SingletonThreadLocalTest, ReusedInConstexprFunction) {
  struct Data {
    int value = 0;
    void clear() { value = 0; }
  };
  constexpr auto use = [](bool reuse) {
    if (!reuse) {
      return 0;
    }
    FOLLY_DECLARE_REUSED(data, Data);
    return ++data.value;
  };
  static_assert(use(false) == 0);
  EXPECT_EQ(1, use(true));
}

#if !defined(NDEBUG) || defined(FOLLY_SANITIZE)
TEST(SingletonThreadLocalDeathTest, ReusedReentrancy) {
  auto use = [](auto& self, bool reenter) -> void {
    FOLLY_DECLARE_REUSED(data, std::string);
    if (reenter) {
      self(self, false);
    }
  };
  EXPECT_DEATH(use(use, true), "reentrant FOLLY_DECLARE_REUSED: data");
}

TEST(SingletonThreadLocalDeathTest, ReusedReentrancyDuringConstruction) {
  static void (*on_construct)() = nullptr;
  struct Data {
    Data() {
      if (auto* callback = std::exchange(on_construct, nullptr)) {
        callback();
      }
    }
    void clear() {}
  };
  auto use = [] { FOLLY_DECLARE_REUSED(data, Data); };
  EXPECT_DEATH(
      {
        on_construct = use;
        use();
      },
      "reentrant FOLLY_DECLARE_REUSED: data");
}

TEST(SingletonThreadLocalDeathTest, ReusedReentrancyDuringClear) {
  struct Data {
    void (*on_clear)() = nullptr;
    void clear() {
      if (auto* callback = std::exchange(on_clear, nullptr)) {
        callback();
      }
    }
  };
  static constexpr auto use = [](void (*callback)()) {
    FOLLY_DECLARE_REUSED(data, Data);
    data.on_clear = callback;
  };
  EXPECT_DEATH(
      use([] { use(nullptr); }), "reentrant FOLLY_DECLARE_REUSED: data");
}
#endif

TEST(SingletonThreadLocalTest, ReusedOnAnotherThread) {
  auto use = [](auto& self, bool outer) -> void {
    FOLLY_DECLARE_REUSED(data, std::string);
    EXPECT_TRUE(data.empty());
    data = outer ? "outer" : "inner";
    if (outer) {
      std::thread([&] { self(self, false); }).join();
      EXPECT_EQ("outer", data);
    }
  };
  use(use, true);
}

TEST(SingletonThreadLocalTest, ReusedAfterThrowingConstructor) {
  static thread_local bool fail = true;
  struct Data {
    Data() {
      if (std::exchange(fail, false)) {
        throw std::runtime_error("construction failed");
      }
    }
    void clear() {}
  };
  auto use = [] { FOLLY_DECLARE_REUSED(data, Data); };
  std::thread([&] {
    EXPECT_THROW(use(), std::runtime_error);
    EXPECT_NO_THROW(use());
  }).join();
}

TEST(SingletonThreadLocalTest, ReusedTuple) {
  auto use = [](bool fail) {
    FOLLY_DECLARE_REUSED(scratch, std::tuple<std::vector<int>, std::string>);
    auto& [numbers, text] = scratch;
    EXPECT_TRUE(numbers.empty());
    EXPECT_TRUE(text.empty());
    numbers.push_back(42);
    text = "hello";
    if (fail) {
      throw std::runtime_error("use failed");
    }
    return &scratch;
  };
  auto const* first = use(false);
  EXPECT_THROW(use(true), std::runtime_error);
  EXPECT_EQ(first, use(false));
}

TEST(SingletonThreadLocalTest, ReusedTupleClearOrder) {
  struct Data {
    int* order = nullptr;
    int digit = 0;
    void clear() noexcept { *order = *order * 10 + digit; }
  };
  int order = 0;
  {
    FOLLY_DECLARE_REUSED(scratch, std::tuple<Data, Data, Data>);
    auto& [first, second, third] = scratch;
    first = {&order, 1};
    second = {&order, 2};
    third = {&order, 3};
  }
  EXPECT_EQ(321, order);
}

TEST(SingletonThreadLocalTest, ReusedTupleWithPrivateClear) {
  struct Data {
    static int use() {
      FOLLY_DECLARE_REUSED(scratch, std::tuple<Data>);
      return ++std::get<0>(scratch).value;
    }

   private:
    void clear() { value = 0; }

    int value = 0;
  };
  EXPECT_EQ(1, Data::use());
  EXPECT_EQ(1, Data::use());
}

TEST(SingletonThreadLocalTest, AccessAllThreads) {
  struct Tag {};
  struct Obj {
    size_t value;
  };
  using STL = SingletonThreadLocal<Obj, Tag>;
  constexpr size_t n_threads = 4;
  folly::test::Barrier barrier{n_threads + 1};
  std::vector<std::thread> threads{n_threads};

  // setup
  std::atomic<size_t> count{0};
  for (auto& thread : threads) {
    thread = std::thread([&] {
      STL::get().value = ++count;
      barrier.wait();
      barrier.wait();
    });
  }
  barrier.wait();
  EXPECT_EQ(n_threads, count) << "sanity";

  // expectations
  size_t sum = 0;
  for (auto& obj : STL::accessAllThreads()) { // explicitly auto
    sum += obj.value;
  }
  EXPECT_EQ((n_threads * (n_threads + 1) / 2), sum);

  // cleanup
  barrier.wait();
  for (auto& thread : threads) {
    thread.join();
  }
}

#ifndef _WIN32
TEST(SingletonThreadLocalDeathTest, Overload) {
  auto const lib = folly::test::find_resource(
      "folly/test/singleton_thread_local_overload.so");

  auto message = stripLeftMargin(R"MESSAGE(
    Overloaded unique instance over <int, DeathTag, ...> with differing trailing arguments:
      folly::SingletonThreadLocal<int, DeathTag, folly::detail::DefaultMake<int>, TLTag1>
      folly::SingletonThreadLocal<int, DeathTag, folly::detail::DefaultMake<int>, TLTag2>
  )MESSAGE");
  EXPECT_DEATH(dlopen(lib.string().c_str(), RTLD_LAZY), message) << dlerror();
}
#endif
