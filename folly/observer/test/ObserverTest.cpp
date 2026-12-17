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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <ratio>
#include <stdexcept>
#include <thread>

#include <utility>
#include <folly/Demangle.h>
#include <folly/Singleton.h>
#include <folly/fibers/FiberManager.h>
#include <folly/fibers/FiberManagerMap.h>
#include <folly/observer/CoreCachedObserver.h>
#include <folly/observer/HazptrObserver.h>
#include <folly/observer/Observer.h>
#include <folly/observer/ReadMostlyTLObserver.h>
#include <folly/observer/SimpleObservable.h>
#include <folly/observer/WithJitter.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/AsymmetricThreadFence.h>
#include <folly/synchronization/AtomicUtil.h>
#include <folly/synchronization/Baton.h>

using namespace std::literals;
using ::testing::StartsWith;

namespace {

template <typename T>
struct AltAtomic : std::atomic<T> {
  using std::atomic<T>::atomic;
  using std::atomic<T>::operator=;
};

template <typename F>
struct NamedCreator {
  std::string name;
  F creator;

  NamedCreator(std::string nameP, F&& creatorP)
      : name(std::move(nameP)), creator(std::forward<F>(creatorP)) {}

  const std::string& getName() const { return name; }

  auto operator()() const { return creator(); }
};

// A clock that reads the steady clock but takes kLag to return the reading, so
// the time it reports is already kLag old when the caller gets it.
struct LaggingClock {
  using duration = std::chrono::steady_clock::duration;
  using rep = duration::rep;
  using period = duration::period;
  using time_point = std::chrono::time_point<LaggingClock>;
  static constexpr auto kLag = 3s;

  static time_point now() {
    const time_point now{std::chrono::steady_clock::now().time_since_epoch()};
    // The delay is what this clock models; nothing waits on another thread.
    // NOLINTNEXTLINE(facebook-hte-BadCall-sleep_for)
    std::this_thread::sleep_for(kLag);
    return now;
  }
};
} // namespace

template <>
struct folly::atomic_thread_fence_traits<AltAtomic>
    : folly::atomic_thread_fence_traits<std::atomic> {};

template <>
struct folly::asymmetric_thread_fence_traits<AltAtomic>
    : folly::asymmetric_thread_fence_traits<std::atomic> {};

namespace folly {
namespace observer {

TEST(Observer, Observable) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();
  auto snapshot1 = observer.getSnapshot();

  EXPECT_EQ(42, **observer);

  folly::Baton<> baton;
  auto waitingObserver = makeObserver([observer, &baton]() {
    *observer;
    baton.post();
    return folly::Unit();
  });
  baton.reset();

  observable.setValue(24);

  EXPECT_TRUE(baton.try_wait_for(std::chrono::seconds{1}));

  EXPECT_EQ(24, **observer);
  const auto snapshot2 = observer.getSnapshot();
  EXPECT_GT(snapshot2.getTimeCreated(), snapshot1.getTimeCreated());
}

TEST(Observer, MakeObserver) {
  SimpleObservable<int> observable(42);

  auto observer = makeObserver([child = observable.getObserver()]() {
    return **child + 1;
  });

  EXPECT_EQ(43, **observer);

  folly::Baton<> baton;
  auto waitingObserver = makeObserver([observer, &baton]() {
    *observer;
    baton.post();
    return folly::Unit();
  });
  baton.reset();

  observable.setValue(24);

  EXPECT_TRUE(baton.try_wait_for(std::chrono::seconds{1}));

  EXPECT_EQ(25, **observer);
}

TEST(Observer, MakeObserverDiamond) {
  SimpleObservable<int> observable(42);

  auto observer1 = makeObserver([child = observable.getObserver()]() {
    return **child + 1;
  });

  auto observer2 = makeObserver([child = observable.getObserver()]() {
    return std::make_shared<int>(**child + 2);
  });

  auto observer = makeObserver([observer1, observer2]() {
    return (**observer1) * (**observer2);
  });

  EXPECT_EQ(43 * 44, *observer.getSnapshot());

  folly::Baton<> baton;
  auto waitingObserver = makeObserver([observer, &baton]() {
    *observer;
    baton.post();
    return folly::Unit();
  });
  baton.reset();

  observable.setValue(24);

  EXPECT_TRUE(baton.try_wait_for(std::chrono::seconds{1}));

  EXPECT_EQ(25 * 26, **observer);
}

TEST(Observer, CreateException) {
  struct ExpectedException {};
  EXPECT_THROW(
      auto observer = makeObserver([]() -> std::shared_ptr<int> {
        throw ExpectedException();
      }),
      ExpectedException);

  EXPECT_THROW(
      auto observer = makeObserver([]() -> std::shared_ptr<int> {
        return nullptr;
      }),
      std::logic_error);
}

TEST(Observer, NullValue) {
  SimpleObservable<int> observable(41);
  auto oddObserver = makeObserver([innerObserver = observable.getObserver()]() {
    auto value = **innerObserver;

    if (value % 2 != 0) {
      return value * 2;
    }

    throw std::logic_error("I prefer odd numbers");
  });

  folly::Baton<> baton;
  auto waitingObserver = makeObserver([oddObserver, &baton]() {
    *oddObserver;
    baton.post();
    return folly::Unit();
  });

  baton.reset();
  EXPECT_EQ(82, **oddObserver);

  observable.setValue(2);

  // Waiting observer shouldn't be updated
  EXPECT_FALSE(baton.try_wait_for(std::chrono::seconds{1}));
  baton.reset();

  EXPECT_EQ(82, **oddObserver);

  observable.setValue(23);

  EXPECT_TRUE(baton.try_wait_for(std::chrono::seconds{1}));

  EXPECT_EQ(46, **oddObserver);
}

TEST(Observer, Cycle) {
  if (!folly::kIsDebug) {
    // Cycle detection is only available in debug builds
    return;
  }

  EXPECT_DEATH(
      [] {
        SimpleObservable<bool> observable(false);
        folly::Optional<Observer<int>> observerB;

        auto observerA =
            makeObserver([observer = observable.getObserver(), &observerB]() {
              if (**observer) {
                return ***observerB;
              }
              return 42;
            });

        observerB = makeObserver([observerA]() { return **observerA; });

        EXPECT_EQ(42, **observerA);
        EXPECT_EQ(42, ***observerB);

        observable.setValue(true);
        folly::observer_detail::ObserverManager::waitForAllUpdates();
      }(),
      "Observer cycle detected.");
}

TEST(Observer, Stress) {
  SimpleObservable<int> observable(0);

  auto values = std::make_shared<folly::Synchronized<std::vector<int>>>();

  auto observer = makeObserver([child = observable.getObserver(), values]() {
    auto value = **child * 10;
    values->withWLock([&](std::vector<int>& vals) { vals.push_back(value); });
    return value;
  });

  EXPECT_EQ(0, **observer);
  values->withRLock([](const std::vector<int>& vals) {
    EXPECT_EQ(1, vals.size());
    EXPECT_EQ(0, vals.back());
  });

  constexpr size_t numIters = 10000;

  for (size_t i = 1; i <= numIters; ++i) {
    observable.setValue(i);
  }

  while (**observer != numIters * 10) {
    std::this_thread::yield();
  }

  values->withRLock([numIters = numIters](const std::vector<int>& vals) {
    EXPECT_EQ(numIters * 10, vals.back());
    EXPECT_LT(vals.size(), numIters / 2);

    EXPECT_EQ(0, vals[0]);
    EXPECT_EQ(numIters * 10, vals.back());

    for (auto value : vals) {
      EXPECT_EQ(0, value % 10);
    }

    for (size_t i = 0; i < vals.size() - 1; ++i) {
      EXPECT_LE(vals[i], vals[i + 1]);
    }
  });
}

TEST(Observer, StressMultipleUpdates) {
  SimpleObservable<int> observable1(0);
  SimpleObservable<int> observable2(0);

  auto observer = makeObserver(
      [o1 = observable1.getObserver(), o2 = observable2.getObserver()]() {
        return (**o1) * (**o2);
      });

  EXPECT_EQ(0, **observer);

  constexpr size_t numIters = 10000;

  for (size_t i = 1; i <= numIters; ++i) {
    observable1.setValue(i);
    observable2.setValue(i);
    folly::observer_detail::ObserverManager::waitForAllUpdates();
    EXPECT_EQ(i * i, **observer);
  }
}

TEST(Observer, TLObserver) {
  auto createTLObserver = [](int value) {
    return folly::observer::makeTLObserver([=] { return value; });
  };

  auto k =
      std::make_unique<folly::observer::TLObserver<int>>(createTLObserver(42));
  EXPECT_EQ(42, ***k);
  k = std::make_unique<folly::observer::TLObserver<int>>(createTLObserver(41));
  EXPECT_EQ(41, ***k);
  k = std::make_unique<folly::observer::TLObserver<int>>( // copy-ctor
      static_cast<folly::observer::TLObserver<int> const&>(
          createTLObserver(40)));
  EXPECT_EQ(40, ***k);
}

TEST(ReadMostlyTLObserver, ReadMostlyTLObserver) {
  auto createReadMostlyTLObserver = [](int value) {
    return folly::observer::makeReadMostlyTLObserver([=] { return value; });
  };

  auto k = std::make_unique<folly::observer::ReadMostlyTLObserver<int>>(
      createReadMostlyTLObserver(42));
  EXPECT_EQ(42, *k->getShared());
  k = std::make_unique<folly::observer::ReadMostlyTLObserver<int>>(
      createReadMostlyTLObserver(41));
  EXPECT_EQ(41, *k->getShared());
}

TEST(ReadMostlyTLObserver, Update) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();

  ReadMostlyTLObserver readMostlyObserver(observer);
  EXPECT_EQ(*readMostlyObserver.getShared(), 42);

  observable.setValue(24);

  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(*readMostlyObserver.getShared(), 24);
}

TEST(Observer, SubscribeCallback) {
  static auto mainThreadId = std::this_thread::get_id();
  static std::function<void()> updatesCob;
  static bool slowGet = false;
  static std::atomic<size_t> getCallsStart{0};
  static std::atomic<size_t> getCallsFinish{0};

  struct Observable {
    ~Observable() { EXPECT_EQ(mainThreadId, std::this_thread::get_id()); }
  };
  struct Traits {
    using element_type = int;
    static std::shared_ptr<const int> get(Observable&) {
      ++getCallsStart;
      if (slowGet) {
        /* sleep override */ std::this_thread::sleep_for(
            std::chrono::seconds{2});
      }
      ++getCallsFinish;
      return std::make_shared<const int>(42);
    }

    static void subscribe(Observable&, std::function<void()> cob) {
      updatesCob = std::move(cob);
    }

    static void unsubscribe(Observable&) {}
  };

  std::thread cobThread;
  {
    auto observer =
        folly::observer::ObserverCreator<Observable, Traits>().getObserver();

    EXPECT_TRUE(updatesCob);

    EXPECT_GE(2, getCallsStart);
    EXPECT_GE(2, getCallsFinish);

    updatesCob();

    folly::observer_detail::ObserverManager::waitForAllUpdates();

    EXPECT_EQ(3, getCallsStart);
    EXPECT_EQ(3, getCallsFinish);

    slowGet = true;
    cobThread = std::thread([] { updatesCob(); });
    /* sleep override */ std::this_thread::sleep_for(std::chrono::seconds{1});
    EXPECT_EQ(4, getCallsStart);
    EXPECT_EQ(3, getCallsFinish);

    // Observer is destroyed here
  }

  // Make sure that destroying the observer actually joined the updates callback
  EXPECT_EQ(4, getCallsStart);
  EXPECT_EQ(4, getCallsFinish);
  cobThread.join();
}

TEST(Observer, SetCallback) {
  folly::observer::SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();
  folly::Baton<> baton;
  int callbackValue = 0;
  size_t callbackCallsCount = 0;

  auto callbackHandle =
      observer.addCallback([&](folly::observer::Snapshot<int> snapshot) {
        ++callbackCallsCount;
        callbackValue = *snapshot;
        baton.post();
      });
  baton.wait();
  baton.reset();
  EXPECT_EQ(42, callbackValue);
  EXPECT_EQ(1, callbackCallsCount);

  observable.setValue(43);
  baton.wait();
  baton.reset();
  EXPECT_EQ(43, callbackValue);
  EXPECT_EQ(2, callbackCallsCount);

  callbackHandle.cancel();

  observable.setValue(44);
  EXPECT_FALSE(baton.try_wait_for(std::chrono::milliseconds{100}));
  EXPECT_EQ(43, callbackValue);
  EXPECT_EQ(2, callbackCallsCount);
}

TEST(Observer, CallbackCalledOncePerSnapshot) {
  SimpleObservable<folly::Unit> observable(folly::unit);
  auto observer = observable.getObserver();

  int value = 1;
  SimpleObservable<int> intObservable(value);
  auto squareObserver = makeObserver([o = intObservable.getObserver()] {
    return **o * **o;
  });

  folly::Baton baton;
  size_t callbackCallsCount = 0;
  auto callbackHandle = observer.addCallback([&](auto) {
    // The main point of this test is that the callback depends on
    // `squareObserver`. A refresh of `squareObserver` should not trigger the
    // callback, since the callback is associated only with `observer`.
    //
    // Note that we do not guarantee that **squareObserver necessarily reflects
    // the latest update.
    EXPECT_GE(value * value, **squareObserver);

    ++callbackCallsCount;
    baton.post();
  });

  baton.wait();
  baton.reset();
  EXPECT_EQ(1, callbackCallsCount);

  // Check that any second updates to squareObserver don't trigger the callback
  // again
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(1, callbackCallsCount);

  value = 2;
  intObservable.setValue(value);
  observable.setValue(folly::Unit{});

  baton.wait();
  baton.reset();
  EXPECT_EQ(2, callbackCallsCount);

  value = 3;
  // Updating intObservable should not trigger the callback
  intObservable.setValue(value);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(9, **squareObserver);
  EXPECT_EQ(2, callbackCallsCount);
}

TEST(Observer, CallbackMemoryLeak) {
  folly::observer::SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();
  auto callbackHandle = observer.addCallback([](auto) {});
  // should not leak
  callbackHandle = observer.addCallback([](auto) {});
}

int makeObserverRecursion(int n) {
  if (n == 0) {
    return 0;
  }
  return **makeObserver([=] { return makeObserverRecursion(n - 1) + 1; });
}

TEST(Observer, NestedMakeObserver) {
  EXPECT_EQ(32, makeObserverRecursion(32));
}

TEST(Observer, WaitForAllUpdates) {
  folly::observer::SimpleObservable<int> observable{42};

  auto observer = makeObserver([o = observable.getObserver()] {
    std::this_thread::sleep_for(std::chrono::milliseconds{100});

    return **o;
  });

  EXPECT_EQ(42, **observer);

  observable.setValue(43);
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(43, **observer);

  folly::observer_detail::ObserverManager::waitForAllUpdates();
}

TEST(Observer, TimedDrainExpiresWhileNextQueueWaitsForVersionLock) {
  using folly::observer_detail::ObserverManager;
  using Clock = std::chrono::steady_clock;

  struct RefreshGate {
    folly::Baton<> entered;
    folly::Baton<> release;
  };
  const auto gate = std::make_shared<RefreshGate>();
  SimpleObservable<int> observable{0};
  auto observer = makeObserver([o = observable.getObserver(), gate] {
    const auto value = **o;
    if (value == 1) {
      gate->entered.post();
      gate->release.try_wait_for(60s);
    }
    return value;
  });

  // The refresh holds a version reader lock, so the NextQueue blocks on the
  // version lock before it can report that it is empty.
  observable.setValue(1);
  ASSERT_TRUE(gate->entered.try_wait_for(10s));

  constexpr auto kTimeout = 100ms;
  constexpr auto kSchedulingSlack = 2s;
  // The system clock can be adjusted during a wait, so a system clock deadline
  // is checked with this tolerance.
  constexpr auto kSystemClockTolerance = kTimeout / 2;
  using SystemHours =
      std::chrono::time_point<std::chrono::system_clock, std::chrono::hours>;
  using SteadyMillis =
      std::chrono::time_point<Clock, std::chrono::milliseconds>;
  std::vector<bool> drained;
  std::vector<Clock::duration> elapsed;
  Clock::time_point untilDeadline;
  Clock::time_point untilReturned;
  std::chrono::system_clock::time_point systemDeadline;
  std::chrono::system_clock::time_point systemReturned;
  SteadyMillis millisDeadline;
  Clock::time_point millisReturned;
  folly::Baton<> waitsReturned;
  std::thread waiter([&] {
    const auto timedWait = [&](auto wait) {
      const auto start = Clock::now();
      drained.push_back(wait());
      elapsed.push_back(Clock::now() - start);
    };
    timedWait([&] {
      return ObserverManager::tryWaitForAllUpdatesFor(kTimeout);
    });
    untilDeadline = Clock::now() + kTimeout;
    timedWait([&] {
      return ObserverManager::tryWaitForAllUpdatesUntil(untilDeadline);
    });
    untilReturned = Clock::now();
    timedWait([] { return ObserverManager::tryWaitForAllUpdatesFor(0ms); });
    timedWait([] {
      return ObserverManager::tryWaitForAllUpdatesUntil(Clock::now() - 1s);
    });
    timedWait([] { return ObserverManager::tryWaitForAllUpdatesFor(-1s); });
    timedWait([] {
      return ObserverManager::tryWaitForAllUpdatesFor(
          std::chrono::hours::min());
    });
    systemDeadline = std::chrono::system_clock::now() + kTimeout;
    timedWait([&] {
      return ObserverManager::tryWaitForAllUpdatesUntil(systemDeadline);
    });
    systemReturned = std::chrono::system_clock::now();
    timedWait([] {
      return ObserverManager::tryWaitForAllUpdatesUntil(SystemHours::min());
    });
    millisDeadline =
        std::chrono::ceil<std::chrono::milliseconds>(Clock::now() + kTimeout);
    timedWait([&] {
      return ObserverManager::tryWaitForAllUpdatesUntil(millisDeadline);
    });
    millisReturned = Clock::now();
    waitsReturned.post();
  });

  // Release the refresh only after checking whether the waits returned, so a
  // wait that overruns its deadline fails the test instead of hanging it. The
  // window covers every wait's budget plus slack.
  const bool returnedWhileRefreshHeld = waitsReturned.try_wait_for(30s);
  gate->release.post();
  waiter.join();

  EXPECT_TRUE(returnedWhileRefreshHeld);
  EXPECT_EQ(std::vector<bool>(9, false), drained);
  ASSERT_EQ(9, elapsed.size());
  EXPECT_GE(elapsed[0], kTimeout);
  EXPECT_LT(elapsed[0], kTimeout + kSchedulingSlack);
  EXPECT_GE(untilReturned, untilDeadline);
  EXPECT_LT(elapsed[1], kTimeout + kSchedulingSlack);
  EXPECT_LT(elapsed[2], kSchedulingSlack);
  EXPECT_LT(elapsed[3], kSchedulingSlack);
  EXPECT_LT(elapsed[4], kSchedulingSlack);
  EXPECT_LT(elapsed[5], kSchedulingSlack);
  EXPECT_GE(systemReturned, systemDeadline - kSystemClockTolerance);
  EXPECT_LT(elapsed[6], kTimeout + kSchedulingSlack);
  EXPECT_LT(elapsed[7], kSchedulingSlack);
  EXPECT_GE(millisReturned, millisDeadline);
  EXPECT_LT(elapsed[8], kTimeout + 1ms + kSchedulingSlack);

  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesFor(10s));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesUntil(
          std::chrono::system_clock::now() + 10s));
  EXPECT_EQ(1, **observer);
}

TEST(Observer, TimedDrainRoundsUnusualDurationsUpToClockTicks) {
  using folly::observer_detail::ObserverManager;
  using Clock = std::chrono::steady_clock;
  // 4'000'000'001 / 6'000'000'000'000'000'000 seconds per tick.
  using OddPeriod = std::ratio<4'000'000'001, 6'000'000'000'000'000'000>;
  constexpr auto kSchedulingSlack = 2s;

  struct RefreshGate {
    folly::Baton<> entered;
    folly::Baton<> release;
  };
  const auto gate = std::make_shared<RefreshGate>();
  SimpleObservable<int> observable{0};
  auto observer = makeObserver([o = observable.getObserver(), gate] {
    const auto value = **o;
    if (value == 1) {
      gate->entered.post();
      gate->release.try_wait_for(60s);
    }
    return value;
  });
  observable.setValue(1);
  ASSERT_TRUE(gate->entered.try_wait_for(10s));

  std::vector<bool> drained;
  std::vector<Clock::duration> elapsed;
  folly::Baton<> waitsReturned;
  std::thread waiter([&] {
    const auto timedWait = [&](auto timeout) {
      const auto start = Clock::now();
      drained.push_back(ObserverManager::tryWaitForAllUpdatesFor(timeout));
      elapsed.push_back(Clock::now() - start);
    };
    timedWait(std::chrono::duration<int32_t, std::nano>::max());
    timedWait(std::chrono::duration<uint64_t, OddPeriod>{5'000'000'000});
    timedWait(std::chrono::duration<int64_t, OddPeriod>{3'000'000'000});
    timedWait(std::chrono::duration<float, std::nano>{0.5f});
    timedWait(
        std::chrono::duration<long double, std::atto>{
            std::numeric_limits<long double>::denorm_min()});
    waitsReturned.post();
  });

  // Release the refresh only after checking whether the waits returned, so a
  // wait that overruns its deadline fails the test instead of hanging it.
  const bool returnedWhileRefreshHeld = waitsReturned.try_wait_for(30s);
  gate->release.post();
  waiter.join();

  // Each timeout rounded up to whole nanoseconds: int32 max, 3.3333333341 s,
  // 2.0000000005 s, and at least one tick for the two sub-tick timeouts.
  const std::vector<Clock::duration> expected = {
      2'147'483'647ns, 3'333'333'335ns, 2'000'000'001ns, 1ns, 1ns};
  EXPECT_TRUE(returnedWhileRefreshHeld);
  EXPECT_EQ(std::vector<bool>(expected.size(), false), drained);
  ASSERT_EQ(expected.size(), elapsed.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_GE(elapsed[i], expected[i]);
    EXPECT_LT(elapsed[i], expected[i] + kSchedulingSlack);
  }

  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesFor(10s));
  EXPECT_EQ(1, **observer);
}

TEST(Observer, TimedDrainSharesOneDeadlineAcrossDrainAndVersionLock) {
  using folly::observer_detail::ObserverManager;
  using Clock = std::chrono::steady_clock;
  constexpr auto kSchedulingSlack = 2s;
  // The drain is held for longer than kSchedulingSlack, so a wait that gave
  // each phase its own budget (at least kDrainDelay + kTimeout) fails the upper
  // bound below by a clear margin.
  constexpr auto kDrainDelay = kSchedulingSlack + 1s;
  constexpr auto kTimeout = 2 * kDrainDelay;

  struct Gates {
    folly::Baton<> nextQueueBlocked;
    folly::Baton<> releaseNextQueue;
    folly::Baton<> refreshEntered;
    folly::Baton<> releaseRefresh;
  };
  const auto gates = std::make_shared<Gates>();
  SimpleObservable<int> observable{0};
  auto observer = makeObserver([o = observable.getObserver(), gates] {
    const auto value = **o;
    if (value == 1) {
      gates->refreshEntered.post();
      gates->releaseRefresh.try_wait_for(30s);
    }
    return value;
  });

  // Pause the NextQueue while it collects a batch, so the drain phase of the
  // wait below cannot finish until the queue is released.
  ObserverManager::scheduleRefreshNewVersion(
      [gates]() -> observer_detail::Core::Ptr {
        gates->nextQueueBlocked.post();
        gates->releaseNextQueue.try_wait_for(30s);
        return nullptr;
      });
  ASSERT_TRUE(gates->nextQueueBlocked.try_wait_for(10s));

  std::promise<Clock::time_point> startedPromise;
  auto started = startedPromise.get_future();
  std::promise<void> returnedPromise;
  auto returned = returnedPromise.get_future();
  bool drained = true;
  Clock::duration elapsed{};
  std::thread waiter([&] {
    const auto start = Clock::now();
    startedPromise.set_value(start);
    drained = ObserverManager::tryWaitForAllUpdatesFor(kTimeout);
    elapsed = Clock::now() - start;
    returnedPromise.set_value();
  });

  // This update joins the paused batch. Once the batch runs, its refresh holds
  // a version reader lock while the wait moves on to the version lock. The
  // pause is measured from the waiter's own start, so the drain uses up
  // kDrainDelay of its budget even if the waiter thread starts late.
  observable.setValue(1);
  const auto waiterStart = started.get();
  const auto statusDuringDrain = returned.wait_until(waiterStart + kDrainDelay);
  const auto drainReleasedAfter = Clock::now() - waiterStart;
  gates->releaseNextQueue.post();
  const bool refreshEntered = gates->refreshEntered.try_wait_for(10s);
  const auto statusAfterDrain = returned.wait_for(10s);
  gates->releaseRefresh.post();
  waiter.join();

  EXPECT_EQ(std::future_status::timeout, statusDuringDrain);
  EXPECT_GE(drainReleasedAfter, kDrainDelay);
  EXPECT_TRUE(refreshEntered);
  EXPECT_EQ(std::future_status::ready, statusAfterDrain);
  EXPECT_FALSE(drained);
  EXPECT_GE(elapsed, kTimeout);
  EXPECT_LT(elapsed, kTimeout + kSchedulingSlack);

  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesFor(10s));
  EXPECT_EQ(1, **observer);
}

TEST(Observer, TimedDrainDoesNotExtendDeadlineWhenClockReadIsSlow) {
  using folly::observer_detail::ObserverManager;
  using Clock = std::chrono::steady_clock;
  constexpr auto kSchedulingSlack = 2s;
  // Reading LaggingClock takes longer than kSchedulingSlack. A wait that
  // measured the remaining time at that read but started counting it down only
  // afterwards would last about kTimeout + kLag and fail the upper bound.
  constexpr auto kTimeout = LaggingClock::kLag;

  struct RefreshGate {
    folly::Baton<> entered;
    folly::Baton<> release;
  };
  const auto gate = std::make_shared<RefreshGate>();
  SimpleObservable<int> observable{0};
  auto observer = makeObserver([o = observable.getObserver(), gate] {
    const auto value = **o;
    if (value == 1) {
      gate->entered.post();
      gate->release.try_wait_for(60s);
    }
    return value;
  });
  observable.setValue(1);
  ASSERT_TRUE(gate->entered.try_wait_for(10s));

  bool drained = true;
  Clock::duration elapsed{};
  folly::Baton<> returned;
  std::thread waiter([&] {
    const auto start = Clock::now();
    drained = ObserverManager::tryWaitForAllUpdatesUntil(
        LaggingClock::time_point{(start + kTimeout).time_since_epoch()});
    elapsed = Clock::now() - start;
    returned.post();
  });

  // Release the refresh only after checking whether the wait returned, so a
  // wait that overruns its deadline fails the test instead of hanging it.
  const bool returnedWhileRefreshHeld = returned.try_wait_for(30s);
  gate->release.post();
  waiter.join();

  EXPECT_TRUE(returnedWhileRefreshHeld);
  EXPECT_FALSE(drained);
  EXPECT_GE(elapsed, kTimeout);
  EXPECT_LT(elapsed, kTimeout + kSchedulingSlack);

  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesFor(10s));
  EXPECT_EQ(1, **observer);
}

TEST(Observer, TryWaitForAllUpdatesForTreatsHugeTimeoutsAsUnbounded) {
  using folly::observer_detail::ObserverManager;
  using FloatSeconds = std::chrono::duration<float>;
  using SteadyClock = std::chrono::steady_clock;
  using HalfSteadyTick = std::chrono::duration<
      uint64_t,
      std::ratio_multiply<SteadyClock::period, std::ratio<1, 2>>>;
  using HalfTickDeadline = std::chrono::time_point<SteadyClock, HalfSteadyTick>;
  // Scaling this period to nanoseconds overflows an intmax_t ratio.
  using LargePeriod = std::ratio<std::numeric_limits<int64_t>::max()>;
  using LargeTicks = std::chrono::duration<int64_t, LargePeriod>;
  using SystemDeadline =
      std::chrono::time_point<std::chrono::system_clock, LargeTicks>;
  SimpleObservable<int> observable{0};
  auto observer = makeObserver([o = observable.getObserver()] { return **o; });

  observable.setValue(1);
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesFor(
          std::chrono::nanoseconds::max()));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesFor(std::chrono::hours::max()));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesFor(
          FloatSeconds{std::numeric_limits<float>::max()}));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesFor(
          FloatSeconds{std::numeric_limits<float>::infinity()}));
  EXPECT_FALSE(
      ObserverManager::tryWaitForAllUpdatesFor(
          FloatSeconds{std::numeric_limits<float>::quiet_NaN()}));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesUntil(
          SteadyClock::time_point::max()));
  // Half a tick below max still rounds up to the untimed sentinel.
  const auto maxTicks = static_cast<uint64_t>(
      SteadyClock::time_point::max().time_since_epoch().count());
  const HalfTickDeadline roundsToMax{HalfSteadyTick{2 * maxTicks - 1}};
  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesUntil(roundsToMax));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesUntil(
          std::chrono::time_point<
              std::chrono::system_clock,
              std::chrono::hours>::max()));
  EXPECT_TRUE(ObserverManager::tryWaitForAllUpdatesFor(LargeTicks{1}));
  EXPECT_TRUE(
      ObserverManager::tryWaitForAllUpdatesUntil(SystemDeadline::max()));
  EXPECT_FALSE(
      ObserverManager::tryWaitForAllUpdatesUntil(SystemDeadline::min()));
  EXPECT_EQ(1, **observer);
}

TEST(Observer, IgnoreUpdates) {
  int callbackCalled = 0;
  folly::observer::SimpleObservable<int> observable(42);
  auto observer = folly::observer::makeObserver(
      [even = std::make_shared<bool>(true),
       odd = std::make_shared<bool>(false),
       observer = observable.getObserver()] {
        if (**observer % 2 == 0) {
          return even;
        }
        return odd;
      });
  auto callbackHandle = observer.addCallback([&](auto) { ++callbackCalled; });
  EXPECT_EQ(1, callbackCalled);

  observable.setValue(43);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(2, callbackCalled);

  observable.setValue(45);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(2, callbackCalled);

  observable.setValue(46);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(3, callbackCalled);
}

TEST(Observer, GetSnapshotOnManagerThread) {
  auto observer42 = folly::observer::makeObserver([] { return 42; });

  folly::observer::SimpleObservable<int> observable(1);

  folly::Baton<> startBaton;
  folly::Baton<> finishBaton;
  folly::Baton<> destructorBaton;

  {
    finishBaton.post();
    auto slowObserver = folly::observer::makeObserver(
        [guard = folly::makeGuard([observer42, &destructorBaton]() {
           // We expect this to be called on a ObserverManager thread, but
           // outside of processing an observer updates.
           observer42.getSnapshot();
           destructorBaton.post();
         }),
         observer = observable.getObserver(),
         &startBaton,
         &finishBaton] {
          startBaton.post();
          finishBaton.wait();
          finishBaton.reset();
          return **observer;
        });

    EXPECT_EQ(1, **slowObserver);

    startBaton.reset();
    finishBaton.post();
    observable.setValue(2);
    folly::observer_detail::ObserverManager::waitForAllUpdates();
    EXPECT_EQ(2, **slowObserver);

    startBaton.reset();
    observable.setValue(3);
    startBaton.wait();
  }
  finishBaton.post();
  destructorBaton.wait();
}

TEST(Observer, Shutdown) {
  folly::SingletonVault::singleton()->destroyInstances();
  auto observer = folly::observer::makeObserver([] { return 42; });
  EXPECT_EQ(42, **observer);
}

TEST(Observer, MakeValueObserver) {
  struct ValueStruct {
    ValueStruct(int value, int id) : value_(value), id_(id) {}
    bool operator==(const ValueStruct& other) const {
      return value_ == other.value_;
    }

    const int value_;
    const int id_;
  };

  SimpleObservable<ValueStruct> observable(ValueStruct(1, 1));

  std::vector<int> observedIds;
  std::vector<int> observedValues;
  std::vector<int> observedValues2;

  auto ch1 = observable.getObserver().addCallback([&](auto snapshot) {
    observedIds.push_back(snapshot->id_);
  });
  auto ch2 =
      makeValueObserver(observable.getObserver())
          .addCallback([&](auto snapshot) {
            observedValues.push_back(snapshot->value_);
          });
  auto ch3 = makeValueObserver([observer = observable.getObserver()] {
               return **observer;
             }).addCallback([&](auto snapshot) {
    observedValues2.push_back(snapshot->value_);
  });
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  observable.setValue(ValueStruct(1, 2));
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  observable.setValue(ValueStruct(2, 3));
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  observable.setValue(ValueStruct(2, 4));
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  observable.setValue(ValueStruct(3, 5));
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(observedIds, std::vector<int>({1, 2, 3, 4, 5}));
  EXPECT_EQ(observedValues, std::vector<int>({1, 2, 3}));
  EXPECT_EQ(observedValues2, std::vector<int>({1, 2, 3}));

  size_t creatorCalls = 0;
  auto o = makeValueObserver([&] {
    ++creatorCalls;
    return 42;
  });
  EXPECT_EQ(42, **o);
  EXPECT_EQ(1, creatorCalls);
}

TEST(Observer, MakeStaticObserver) {
  auto explicitStringObserver = makeStaticObserver<std::string>("hello");
  EXPECT_EQ(**explicitStringObserver, "hello");

  auto implicitIntObserver = makeStaticObserver(5);
  EXPECT_EQ(**implicitIntObserver, 5);

  auto explicitSharedPtrObserver =
      makeStaticObserver<std::shared_ptr<int>>(std::make_shared<int>(5));
  EXPECT_EQ(***explicitSharedPtrObserver, 5);

  auto explicitSharedPtrToConstObserver =
      makeStaticObserver<std::shared_ptr<const int>>(
          std::make_shared<const int>(5));
  EXPECT_EQ(***explicitSharedPtrToConstObserver, 5);

  auto implicitSharedPtrObserver = makeStaticObserver(std::make_shared<int>(5));
  EXPECT_EQ(**implicitSharedPtrObserver, 5);

  auto implicitSharedPtrToConstObserver =
      makeStaticObserver(std::make_shared<const int>(5));
  EXPECT_EQ(**implicitSharedPtrToConstObserver, 5);
}

TEST(Observer, AtomicObserver) {
  SimpleObservable<int> observable{42};
  SimpleObservable<int> observable2{12};

  AtomicObserver<int> observer{observable.getObserver()};
  AtomicObserver<int> observerCopy{observer};

  EXPECT_EQ(*observer, 42);
  EXPECT_EQ(*observerCopy, 42);
  observable.setValue(24);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(*observer, 24);
  EXPECT_EQ(*observerCopy, 24);

  observer = observable2.getObserver();
  EXPECT_EQ(*observer, 12);
  EXPECT_EQ(*observerCopy, 24);
  observable2.setValue(15);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(*observer, 15);
  EXPECT_EQ(*observerCopy, 24);

  observerCopy = observer;
  EXPECT_EQ(*observerCopy, 15);

  auto dependentObserver = makeAtomicObserver([o = observer] {
    return *o + 1;
  });
  EXPECT_EQ(*dependentObserver, 16);
  observable2.setValue(20);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(*dependentObserver, 21);
}

TEST(Observer, ReadMostlyAtomicObserver) {
  SimpleObservable<int> observable{42};

  ReadMostlyAtomicObserver<int> observer{observable.getObserver()};

  EXPECT_EQ(*observer, 42);
  observable.setValue(24);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(*observer, 24);

  auto dependentObserver = makeReadMostlyAtomicObserver(
      [o = observer.getUnderlyingObserver()] { return **o + 1; });
  EXPECT_EQ(*dependentObserver, 25);
  observable.setValue(20);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(*dependentObserver, 21);
}

void runHazptrObserverTest(bool useLocalSnapshot) {
  struct IntHolder {
    explicit IntHolder(int val) : val_(val) {}
    IntHolder(const IntHolder&) = delete;
    IntHolder& operator=(const IntHolder&) = delete;
    IntHolder(IntHolder&&) = default;
    IntHolder& operator=(IntHolder&&) = delete;
    int val_;
  };

  auto value = [=](const auto& observer) {
    if (useLocalSnapshot) {
      return observer->getSnapshot()->val_;
    } else {
      return observer->getLocalSnapshot()->val_;
    }
  };

  SimpleObservable<IntHolder> observable{IntHolder{42}};

  auto observer =
      std::make_unique<HazptrObserver<IntHolder>>(observable.getObserver());
  // Verify that copies get updated too.
  auto observerCopy = std::make_unique<HazptrObserver<IntHolder>>(*observer);
  EXPECT_EQ(value(observer), 42);
  EXPECT_EQ(value(observerCopy), 42);

  observable.setValue(IntHolder{24});
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(value(observer), 24);
  EXPECT_EQ(value(observerCopy), 24);

  auto dependentObserver = makeHazptrObserver([o = observable.getObserver()] {
    return IntHolder{o.getSnapshot()->val_ + 1};
  });
  EXPECT_EQ(value(&dependentObserver), 25);

  observable.setValue(IntHolder{20});
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(value(&dependentObserver), 21);

  // And moves as well even if the originals disappear.
  auto observerMove =
      std::make_unique<HazptrObserver<IntHolder>>(std::move(*observer));
  observer.reset();
  observerCopy.reset();
  observable.setValue(IntHolder{26});
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(value(observerMove), 26);
}

TEST(Observer, HazptrObserver) {
  runHazptrObserverTest(/* useLocalSnapshot */ false);
}

TEST(Observer, HazptrObserverLocalSnapshot) {
  runHazptrObserverTest(/* useLocalSnapshot */ true);
}

TEST(Observer, HazptrObserverExplicitDomain) {
  SimpleObservable<int> observable{0};

  folly::hazptr_domain<AltAtomic> domain;

  HazptrObserver obs{observable.getObserver(), domain};
  EXPECT_EQ(0, *obs.getSnapshot());

  observable.setValue(1);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(1, *obs.getSnapshot());
}

TEST(Observer, HazptrObserverExplicitDomainLocalSnapshotProtected) {
  SimpleObservable<std::string> observable{"initial_payload_longer_than_sso"};
  folly::hazptr_domain<> domain;
  HazptrObserver obs{observable.getObserver(), domain};

  // getLocalSnapshot() must protect State in the observer's custom domain
  // (falling back from hazptr_local<1> to a domain-bound hazptr_holder) so
  // domain.cleanup() does not reclaim State while the snapshot is alive.
  {
    auto snap = obs.getLocalSnapshot();
    observable.setValue("updated_payload_longer_than_sso");
    folly::observer_detail::ObserverManager::waitForAllUpdates();
    domain.cleanup();
    EXPECT_EQ(*snap, "initial_payload_longer_than_sso");
  }
  domain.cleanup();
  EXPECT_EQ(*obs.getLocalSnapshot(), "updated_payload_longer_than_sso");
}

TEST(Observer, HazptrObserverRecursiveReclamation) {
  // in this scenario:
  // * in scope is a domain instance with no executor
  // * the hazptr-observer is itself owned by a hazptr-obj
  // * tha hazptr-obj is retired with deferred reclamation enforced
  // * the hazptr-obj and the hazptr-observer states are owned by the domain
  // * many objects are retired, bringing the domain close to the threshold
  // * one observable update cycle states within the callback
  // * the state cycle will reach the threshold, forcing immediate reclamation
  // * we expect forced reclamation within the callback to succeed
  //
  // regression test for bug:
  // * forced reclamation within the callback would deadlock in the observer-
  //   manager thread

  struct ObserverObj : folly::hazptr_obj_base<ObserverObj> {
    HazptrObserver<int> inner;
    std::atomic<bool>& reclaimed_;
    ObserverObj(
        Observer<int> observer,
        folly::hazptr_domain<>& domain,
        std::atomic<bool>& reclaimed)
        : inner{observer, domain}, reclaimed_{reclaimed} {}
    ~ObserverObj() { reclaimed_ = true; }
  };

  struct EmptyObj : folly::hazptr_obj_base<EmptyObj> {};

  SimpleObservable<int> observable{0};

  std::atomic<bool> reclaimed{false}; // not a baton on purpose!
  folly::hazptr_domain<> domain;

  {
    std::atomic<ObserverObj*> cell{};
    // wire up the hazptr-observer to report its own reclamation to the test
    cell.store(
        new ObserverObj{observable.getObserver(), domain, reclaimed},
        std::memory_order_release);

    // retire the observer while it is protected: this way, retirement cannot be
    // immediate because the observer is still protected, so retirement must be
    // deferred; and since one retirement is deferred, continued retirements of
    // the states objects will also be deferred, until the threshold is reached
    auto hptr = folly::make_hazard_pointer(domain);
    hptr.protect(cell);
    cell.exchange(nullptr, std::memory_order_acquire)->retire(domain);
  }

  // enqueue maximally many retirements - but without forcing reclamation
  auto thresh = folly::detail::hazptr_domain_rcount_threshold();
  auto adjust = 2; // 1 for the retired HazptrObserver, 1 for the next setValue
  for (int i = 0; i < thresh - adjust; ++i) {
    (new EmptyObj())->retire(domain);
  }
  EXPECT_FALSE(reclaimed);

  observable.setValue(1);
  CHECK( // should take less than 1ms on an unloaded machine
      folly::observer_detail::ObserverManager::tryWaitForAllUpdatesFor(1s));

  EXPECT_TRUE(reclaimed); // verify that forced reclamation really did happen
}

TEST(Observer, CoreCachedObserver) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();

  auto ccObserver = std::make_unique<CoreCachedObserver<int>>(
      makeObserver([observer] { return **observer; }));

  EXPECT_EQ(***ccObserver, 42);
  observable.setValue(41);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(***ccObserver, 41);

  // Verify that copies get updated too.
  auto ccObserverCopy = std::make_unique<CoreCachedObserver<int>>(*ccObserver);
  observable.setValue(40);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(***ccObserver, 40);
  EXPECT_EQ(***ccObserverCopy, 40);

  // And moves as well even if the originals disappear.
  auto ccObserverMove =
      std::make_unique<CoreCachedObserver<int>>(std::move(*ccObserverCopy));
  ccObserver.reset();
  ccObserverCopy.reset();
  observable.setValue(39);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(***ccObserverMove, 39);

  auto dependentObserver = makeCoreCachedObserver(
      [underlying = ccObserverMove->getUnderlyingObserver()] {
        return **underlying;
      });
  EXPECT_EQ(**dependentObserver, 39);
  observable.setValue(40);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(**dependentObserver, 40);
}

TEST(Observer, Unwrap) {
  SimpleObservable<bool> selectorObservable{true};
  SimpleObservable<int> trueObservable{1};
  SimpleObservable<int> falseObservable{2};

  auto observer = makeObserver(
      [selectorO = selectorObservable.getObserver(),
       trueO = trueObservable.getObserver(),
       falseO = falseObservable.getObserver()] {
        if (**selectorO) {
          return trueO;
        }
        return falseO;
      });

  EXPECT_EQ(**observer, 1);

  selectorObservable.setValue(false);
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(**observer, 2);

  falseObservable.setValue(3);
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(**observer, 3);

  trueObservable.setValue(4);
  selectorObservable.setValue(true);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(**observer, 4);
}

TEST(Observer, UnwrapSimpleObservable) {
  SimpleObservable<int> a{1};
  SimpleObservable<int> b{2};
  SimpleObservable<Observer<int>> observable{a.getObserver()};
  auto o = observable.getObserver();

  EXPECT_EQ(1, **o);

  a.setValue(3);
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(3, **o);

  observable.setValue(b.getObserver());
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(2, **o);

  b.setValue(4);
  folly::observer_detail::ObserverManager::waitForAllUpdates();

  EXPECT_EQ(4, **o);
}

TEST(Observer, WithJitterMonotoneProgress) {
  SimpleObservable<int> observable(0);
  auto observer = observable.getObserver();
  EXPECT_EQ(0, **observer);

  auto laggingObserver = withJitter(
      std::move(observer),
      std::chrono::milliseconds{100},
      std::chrono::milliseconds{100});
  EXPECT_EQ(0, **laggingObserver);

  // Updates should never propagate out of order. E.g., if update 1 arrives and
  // is delayed by 100 milliseconds, followed immediately by the arrival of
  // update 2 with 1 millisecond delay, then update 1 should never overwrite
  // update 2.
  for (int i = 1, lastSeen = 0; i <= 50; ++i) {
    auto curr = **laggingObserver;
    EXPECT_LE(lastSeen, curr);
    lastSeen = curr;
    observable.setValue(i);
    /* sleep override */ std::this_thread::sleep_for(
        std::chrono::milliseconds{10});
  }

  /* sleep override */ std::this_thread::sleep_for(std::chrono::seconds{2});
  // The latest update is eventually propagated
  EXPECT_EQ(50, **laggingObserver);
}

TEST(Observer, WithJitterActuallyInducesLag) {
  SimpleObservable<int> observable(0);
  auto observer = observable.getObserver();
  EXPECT_EQ(0, **observer);

  auto laggingObserver = withJitter(
      observer, std::chrono::seconds{10}, std::chrono::milliseconds::zero());
  EXPECT_EQ(0, **laggingObserver);

  observable.setValue(42);
  /* sleep override */ std::this_thread::sleep_for(std::chrono::seconds{1});
  EXPECT_EQ(0, **laggingObserver);
}

TEST(Observer, WithJitterNoEarlyRefresh) {
  SimpleObservable<int> observable(0);
  auto base = observable.getObserver();
  auto copy = makeObserver([base] { return **base; });
  auto laggingObserver = withJitter(
      base, std::chrono::seconds{10}, std::chrono::milliseconds::zero());
  auto delta = makeObserver([copy, laggingObserver] {
    return **copy - **laggingObserver;
  });

  EXPECT_EQ(0, **base);
  EXPECT_EQ(0, **copy);
  EXPECT_EQ(0, **laggingObserver);
  EXPECT_EQ(0, **delta);

  observable.setValue(42);
  /* sleep override */ std::this_thread::sleep_for(std::chrono::seconds{1});

  // Updates along the base -> copy -> delta path should not trigger an early
  // refresh of laggingObserver
  EXPECT_EQ(42, **base);
  EXPECT_EQ(42, **copy);
  EXPECT_EQ(0, **laggingObserver);
  EXPECT_EQ(42, **delta);
}

TEST(SimpleObservable, DefaultConstructible) {
  struct Data {
    int i = 42;
  };
  static_assert(std::is_default_constructible<Data>::value);
  static_assert(std::is_default_constructible<SimpleObservable<Data>>::value);

  SimpleObservable<Data> observable;
  EXPECT_EQ((**observable.getObserver()).i, 42);
}

TEST(Observer, MakeObserverUpdatesTracking) {
  SimpleObservable<int> observable(0);
  auto slowObserver = makeObserver([o = observable.getObserver()] {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    return **o;
  });

  auto tlObserver = makeTLObserver(slowObserver);
  auto rmtlObserver = makeReadMostlyTLObserver(slowObserver);
  auto atomicObserver = makeAtomicObserver(slowObserver);
  auto rmatomicObserver = makeReadMostlyAtomicObserver(slowObserver);
  auto hazptrObserver = makeHazptrObserver(slowObserver);
  EXPECT_EQ(0, **tlObserver);
  EXPECT_EQ(0, *(rmtlObserver.getShared()));
  EXPECT_EQ(0, *atomicObserver);
  EXPECT_EQ(0, *rmatomicObserver);
  EXPECT_EQ(0, *(hazptrObserver.getSnapshot()));
  EXPECT_EQ(0, *(hazptrObserver.getLocalSnapshot()));

  auto tlObserverCheck = makeObserver([&]() mutable { return **tlObserver; });

  auto rmtlObserverCheck = makeObserver([&]() mutable {
    return *(rmtlObserver.getShared());
  });

  auto atomicObserverCheck = makeObserver([&]() mutable {
    return *atomicObserver;
  });

  auto rmatomicObserverCheck = makeObserver([&]() mutable {
    return *rmatomicObserver;
  });

  auto hazptrObserverGetSnapshotCheck = makeObserver([&]() mutable {
    return *(hazptrObserver.getSnapshot());
  });

  auto hazptrObserverGetLocalSnapshotCheck = makeObserver([&]() mutable {
    return *(hazptrObserver.getLocalSnapshot());
  });

  for (size_t i = 1; i <= 10; ++i) {
    observable.setValue(i);
    folly::observer_detail::ObserverManager::waitForAllUpdates();
    EXPECT_EQ(i, **tlObserverCheck);
    EXPECT_EQ(i, **rmtlObserverCheck);
    EXPECT_EQ(i, **atomicObserverCheck);
    EXPECT_EQ(i, **rmatomicObserverCheck);
    EXPECT_EQ(i, **hazptrObserverGetSnapshotCheck);
    EXPECT_EQ(i, **hazptrObserverGetLocalSnapshotCheck);
  }
}

TEST(Observer, Fibers) {
  folly::EventBase evb;
  auto& fm = folly::fibers::getFiberManager(evb);

  auto f1 = fm.addTaskFuture([] {
    auto o = makeObserver([] {
      folly::futures::sleep(std::chrono::milliseconds{10}).get();
      return 1;
    });
    EXPECT_EQ(1, **o);
  });
  auto f2 = fm.addTaskFuture([] {
    auto o = makeObserver([] {
      folly::futures::sleep(std::chrono::milliseconds{20}).get();
      return 2;
    });
    EXPECT_EQ(2, **o);
  });

  std::move(f1).getVia(&evb);
  std::move(f2).getVia(&evb);
}

std::mutex lockingObservableLock;
std::atomic<size_t> lockingObservableValue{0};
folly::Function<void()> lockingObservableCallback;

TEST(Observer, ObservableLockInversion) {
  struct LockingObservable {
    using element_type = size_t;

    std::shared_ptr<const size_t> get() {
      std::lock_guard lg(lockingObservableLock);
      return std::make_shared<const size_t>(lockingObservableValue.load());
    }

    void subscribe(folly::Function<void()> cb) {
      lockingObservableCallback = std::move(cb);
    }

    void unsubscribe() { lockingObservableCallback = nullptr; }
  };

  auto observer =
      folly::observer::ObserverCreator<LockingObservable>().getObserver();

  EXPECT_EQ(0, **observer);

  constexpr size_t kNumIters = 1000;

  std::thread updater([&] {
    for (size_t i = 1; i <= kNumIters; ++i) {
      lockingObservableValue = i;
      lockingObservableCallback();
    }
  });

  while (true) {
    std::lock_guard lg(lockingObservableLock);
    if (**makeObserver([o = observer] { return **o; }) == kNumIters) {
      break;
    }
  }

  updater.join();
}

folly::Function<void()> throwingObservableCallback;

TEST(Observer, ObservableGetThrow) {
  struct ThrowingObservable {
    using element_type = size_t;

    std::shared_ptr<const size_t> get() {
      if (getCalled_.exchange(true)) {
        throw std::logic_error("Transient error");
      }

      return std::make_shared<const size_t>(42);
    }

    void subscribe(folly::Function<void()> cb) {
      throwingObservableCallback = std::move(cb);
    }

    void unsubscribe() { throwingObservableCallback = nullptr; }

   private:
    std::atomic<bool> getCalled_{false};
  };

  auto observer =
      folly::observer::ObserverCreator<ThrowingObservable>().getObserver();

  EXPECT_EQ(42, **observer);
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(42, **observer);
  throwingObservableCallback();
  folly::observer_detail::ObserverManager::waitForAllUpdates();
  EXPECT_EQ(42, **observer);

  struct ExpectedException {};
  struct AlwaysThrowingObservable {
    using element_type = size_t;

    std::shared_ptr<const size_t> get() { throw ExpectedException(); }

    void subscribe(folly::Function<void()>) {}

    void unsubscribe() {}
  };

  EXPECT_THROW(
      folly::observer::ObserverCreator<AlwaysThrowingObservable>()
          .getObserver(),
      ExpectedException);
}

TEST(Observer, ReenableSingletons) {
  folly::observer::SimpleObservable<size_t> observable(0);
  constexpr size_t kMaxValue = 10000;
  std::mutex forkMutex;
  std::thread publishThread([&] {
    for (size_t i = 1; i <= kMaxValue; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
      {
        std::lock_guard lg(forkMutex);
        observable.setValue(i);
      }
    }
  });
  auto observer = observable.getObserver();
  while (**observer < kMaxValue) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    folly::SingletonVault::singleton()->destroyInstances();
    {
      std::lock_guard lg(forkMutex);
      folly::SingletonVault::singleton()->reenableInstances();
    }
    folly::observer_detail::ObserverManager::vivify();
  }
  publishThread.join();
}

TEST(Observer, ReenableSingletonWithPendingUpdate) {
  folly::observer::SimpleObservable<size_t> observable(0);
  auto observer = observable.getObserver();
  EXPECT_EQ(0, **observer);
  folly::SingletonVault::singleton()->destroyInstances();
  observable.setValue(42);
  folly::SingletonVault::singleton()->reenableInstances();
  std::this_thread::sleep_for(std::chrono::milliseconds{100});
  EXPECT_EQ(42, **observer);
}

TEST(Observer, TestMakeObserverWithTypeInfo) {
  const std::string prefix =
      "folly::observer::Observer_TestMakeObserverWithTypeInfo_Test";
  {
    auto observer = folly::observer::makeObserver([] { return 42; });
    EXPECT_EQ(42, **observer);
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorInvokeResultTypeInfo())
            .toStdString(),
        "int");
  }
  {
    auto observer = folly::observer::makeObserver([] {
      return std::make_shared<int>(42);
    });
    EXPECT_EQ(42, **observer);
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_EQ(
        *observer.getCreatorInvokeResultTypeInfo(),
        typeid(std::shared_ptr<int>));
  }
  {
    auto observer1 = folly::observer::makeObserver([] { return 1; });
    auto observer = folly::observer::makeObserver([observer1] {
      return observer1;
    });
    EXPECT_EQ(1, **observer);
    EXPECT_THAT(
        folly::demangle(*observer1.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_THAT(
        folly::demangle(*observer1.getCreatorInvokeResultTypeInfo())
            .toStdString(),
        "int");
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith("folly::observer::unwrap"));
    EXPECT_EQ(
        *observer.getCreatorInvokeResultTypeInfo(),
        typeid(std::shared_ptr<int const>));
  }
}

TEST(Observer, TestMakeValueObserverWithTypeInfo) {
  const std::string prefix =
      "folly::observer::Observer_TestMakeValueObserverWithTypeInfo_Test";
  {
    auto observer = folly::observer::makeValueObserver([] { return 42; });
    EXPECT_EQ(42, **observer);
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorInvokeResultTypeInfo())
            .toStdString(),
        "int");
  }
  {
    auto observer = folly::observer::makeValueObserver([] {
      return std::make_shared<int>(42);
    });
    EXPECT_EQ(42, **observer);

    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_EQ(
        *observer.getCreatorInvokeResultTypeInfo(),
        typeid(std::shared_ptr<int>));
  }
  {
    auto observer1 = folly::observer::makeValueObserver([] { return 1; });
    auto observer = folly::observer::makeValueObserver([observer1] {
      return observer1;
    });
    EXPECT_EQ(1, **observer);
    EXPECT_THAT(
        folly::demangle(*observer1.getCreatorTypeInfo()).toStdString(),
        StartsWith(prefix));
    EXPECT_THAT(
        folly::demangle(*observer1.getCreatorInvokeResultTypeInfo())
            .toStdString(),
        "int");
    EXPECT_THAT(
        folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
        StartsWith("folly::observer::unwrap"));
    EXPECT_EQ(
        *observer.getCreatorInvokeResultTypeInfo(),
        typeid(std::shared_ptr<int const>));
  }
}

TEST(Observer, TestSimpleObservableWithTypeInfo) {
  const std::string prefix = "folly::observer::ObserverCreator";
  folly::observer::SimpleObservable<int> observable{42};
  auto observer = observable.getObserver();
  EXPECT_EQ(42, **observer);
  EXPECT_THAT(
      folly::demangle(*observer.getCreatorTypeInfo()).toStdString(),
      StartsWith(prefix));
  EXPECT_EQ(
      *observer.getCreatorInvokeResultTypeInfo(),
      typeid(std::shared_ptr<int const>));
}

TEST(Observer, TestObserverWithNamedCreator) {
  {
    auto observer =
        folly::observer::makeObserver(NamedCreator("foo", [] { return 42; }));
    EXPECT_EQ(42, **observer);
    EXPECT_EQ(observer.getCreatorName(), "foo");
  }
  {
    auto observer = folly::observer::makeValueObserver(NamedCreator("foo", [] {
      return 42;
    }));
    EXPECT_EQ(42, **observer);
    EXPECT_EQ(observer.getCreatorName(), "foo");
  }
}

TEST(Observer, TestObservableGetName) {
  struct Observable {};

  struct Traits {
    using element_type = int;
    static std::shared_ptr<const int> get(Observable&) {
      return std::make_shared<const int>(42);
    }

    static void subscribe(Observable&, std::function<void()>) {}

    static void unsubscribe(Observable&) {}

    static std::string_view getName(Observable&) { return "MyName"; }
  };

  auto observer =
      folly::observer::ObserverCreator<Observable, Traits>().getObserver();
  EXPECT_EQ(**observer, 42);
  EXPECT_EQ(observer.getCreatorName(), "MyName");
}
TEST(Observer, WithBasic) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();

  auto result = observer.with([](const int& val) { return val + 1; });

  EXPECT_EQ(43, result);
}

TEST(Observer, WithStruct) {
  struct Config {
    std::string name;
    int value;
  };

  SimpleObservable<Config> observable(Config{"hello", 10});
  auto observer = observable.getObserver();

  auto name = observer.with([](const Config& cfg) { return cfg.name; });
  EXPECT_EQ("hello", name);

  auto value = observer.with([](const Config& cfg) { return cfg.value; });
  EXPECT_EQ(10, value);
}

TEST(Observer, WithReturnsDecayedType) {
  SimpleObservable<std::string> observable("test");
  auto observer = observable.getObserver();

  auto result = observer.with([](const std::string& s) { return s; });
  static_assert(std::is_same_v<decltype(result), std::string>);
  EXPECT_EQ("test", result);
}

TEST(Observer, WithVoidReturn) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();

  int captured = 0;
  observer.with([&](const int& val) { captured = val; });
  EXPECT_EQ(42, captured);
}

TEST(Observer, WithSeesUpdatedValue) {
  SimpleObservable<int> observable(1);
  auto observer = observable.getObserver();

  EXPECT_EQ(1, observer.with([](const int& v) { return v; }));

  folly::Baton<> baton;
  auto waitingObserver = makeObserver([observer, &baton]() {
    *observer;
    baton.post();
    return folly::Unit();
  });
  baton.reset();

  observable.setValue(2);
  EXPECT_TRUE(baton.try_wait_for(std::chrono::seconds{1}));

  EXPECT_EQ(2, observer.with([](const int& v) { return v; }));
}

TEST(Observer, WithNoexceptPropagation) {
  SimpleObservable<int> observable(42);
  auto observer = observable.getObserver();

  auto nothrowLambda = [](const int& v) noexcept { return v; };
  auto throwLambda = [](const int& v) { return v; };

  static_assert(noexcept(observer.with(nothrowLambda)));
  static_assert(!noexcept(observer.with(throwLambda)));
}

TEST(ReadMostlyTLObserver, With) {
  struct Config {
    std::string name;
    int value;
  };

  SimpleObservable<Config> observable(Config{"hello", 10});
  ReadMostlyTLObserver readMostlyObserver(observable.getObserver());

  // Basic functional behavior: lambda sees the observed value.
  auto name = readMostlyObserver.with([](const Config& cfg) {
    return cfg.name;
  });
  EXPECT_EQ("hello", name);

  auto value = readMostlyObserver.with([](const Config& cfg) {
    return cfg.value;
  });
  EXPECT_EQ(10, value);

  // Return type is decayed (no dangling refs into snapshot data).
  auto byValue = readMostlyObserver.with([](const Config& cfg) {
    return cfg.name;
  });
  static_assert(std::is_same_v<decltype(byValue), std::string>);

  // Void return works.
  int captured = 0;
  readMostlyObserver.with([&](const Config& cfg) { captured = cfg.value; });
  EXPECT_EQ(10, captured);

  // noexcept propagates from the callable.
  auto nothrowLambda = [](const Config&) noexcept { return 0; };
  auto throwLambda = [](const Config&) { return 0; };
  static_assert(noexcept(readMostlyObserver.with(nothrowLambda)));
  static_assert(!noexcept(readMostlyObserver.with(throwLambda)));
}

TEST(Observer, TLObserverWith) {
  struct Config {
    std::string name;
    int value;
  };

  SimpleObservable<Config> observable(Config{"hello", 10});
  TLObserver<Config> tlObserver(observable.getObserver());

  // Basic functional behavior: lambda sees the observed value.
  auto name = tlObserver.with([](const Config& cfg) { return cfg.name; });
  EXPECT_EQ("hello", name);

  // Return type is decayed (no dangling refs into snapshot data).
  auto byValue = tlObserver.with([](const Config& cfg) { return cfg.name; });
  static_assert(std::is_same_v<decltype(byValue), std::string>);

  // Void return works.
  int captured = 0;
  tlObserver.with([&](const Config& cfg) { captured = cfg.value; });
  EXPECT_EQ(10, captured);

  // noexcept propagates from the callable.
  auto nothrowLambda = [](const Config&) noexcept { return 0; };
  auto throwLambda = [](const Config&) { return 0; };
  static_assert(noexcept(tlObserver.with(nothrowLambda)));
  static_assert(!noexcept(tlObserver.with(throwLambda)));
}

TEST(Observer, HazptrObserverWith) {
  struct Config {
    std::string name;
    int value;
  };

  SimpleObservable<Config> observable(Config{"hello", 10});
  HazptrObserver<Config> hazptrObserver(observable.getObserver());

  // Basic functional behavior: lambda sees the observed value.
  auto name = hazptrObserver.with([](const Config& cfg) { return cfg.name; });
  EXPECT_EQ("hello", name);

  // Return type is decayed (no dangling refs into snapshot data).
  auto byValue = hazptrObserver.with([](const Config& cfg) {
    return cfg.name;
  });
  static_assert(std::is_same_v<decltype(byValue), std::string>);

  // Void return works.
  int captured = 0;
  hazptrObserver.with([&](const Config& cfg) { captured = cfg.value; });
  EXPECT_EQ(10, captured);

  // noexcept propagates from the callable.
  auto nothrowLambda = [](const Config&) noexcept { return 0; };
  auto throwLambda = [](const Config&) { return 0; };
  static_assert(noexcept(hazptrObserver.with(nothrowLambda)));
  static_assert(!noexcept(hazptrObserver.with(throwLambda)));
}

TEST(Observer, CoreCachedObserverWith) {
  struct Config {
    std::string name;
    int value;
  };

  SimpleObservable<Config> observable(Config{"hello", 10});
  CoreCachedObserver<Config> ccObserver(observable.getObserver());

  // Basic functional behavior: lambda sees the observed value.
  auto name = ccObserver.with([](const Config& cfg) { return cfg.name; });
  EXPECT_EQ("hello", name);

  // Return type is decayed (no dangling refs into snapshot data).
  auto byValue = ccObserver.with([](const Config& cfg) { return cfg.name; });
  static_assert(std::is_same_v<decltype(byValue), std::string>);

  // Void return works.
  int captured = 0;
  ccObserver.with([&](const Config& cfg) { captured = cfg.value; });
  EXPECT_EQ(10, captured);

  // noexcept propagates from the callable.
  auto nothrowLambda = [](const Config&) noexcept { return 0; };
  auto throwLambda = [](const Config&) { return 0; };
  static_assert(noexcept(ccObserver.with(nothrowLambda)));
  static_assert(!noexcept(ccObserver.with(throwLambda)));
}

} // namespace observer
} // namespace folly
