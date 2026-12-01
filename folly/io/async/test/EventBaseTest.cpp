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

#include <chrono>
#include <memory>
#include <vector>

#include <folly/Function.h>
#include <folly/ScopeGuard.h>
#include <folly/init/Init.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/EventBaseLocal.h>
#include <folly/io/async/HHWheelTimer.h>
#include <folly/io/async/test/AsyncSignalHandlerTestLib.h>
#include <folly/io/async/testing/EventBaseTestLib.h>
#include <folly/portability/GTest.h>

namespace folly {
namespace test {

struct DefaultBackendProvider : BackendProviderBase {
  static std::unique_ptr<folly::EventBaseBackendBase> getBackend() {
    return folly::EventBase::getDefaultBackend();
  }
};

INSTANTIATE_TYPED_TEST_SUITE_P(
    EventBaseTest, EventBaseTest, DefaultBackendProvider);
INSTANTIATE_TYPED_TEST_SUITE_P(
    AsyncSignalHandlerTest, AsyncSignalHandlerTest, DefaultBackendProvider);

namespace {

class RecordingLoopCallback : public EventBase::LoopCallback {
 public:
  RecordingLoopCallback(std::vector<int>& log, int id) : log_(log), id_(id) {}

  void runLoopCallback() noexcept override { log_.push_back(id_); }

 private:
  std::vector<int>& log_;
  int id_;
};

// Runs its action when it expires, which is also what a cancelled timeout does
// by default.
class ActionTimeout : public HHWheelTimer::Callback {
 public:
  explicit ActionTimeout(Function<void()> action = [] {})
      : action_(std::move(action)) {}

  void timeoutExpired() noexcept override {
    ran = true;
    action_();
  }

  bool ran{false};

 private:
  Function<void()> action_;
};

class FlagLoopCallback : public EventBase::LoopCallback {
 public:
  void runLoopCallback() noexcept override { ran = true; }

  bool ran{false};
};

constexpr std::chrono::hours kNeverExpires{1};

} // namespace

// Destroying an EventBase cancels its pending timeouts; work a cancelled
// timeout posts is discarded instead of reaching a destroyed queue.
TEST(EventBaseTimerTeardownTest, CancelledTimeoutPostsFunction) {
  bool posted = false;
  bool destroyed = false;
  EventBase* evbPtr = nullptr;
  ActionTimeout timeout([&] {
    evbPtr->runInEventBaseThread(
        [&posted, guard = makeGuard([&destroyed] { destroyed = true; })] {
          posted = true;
        });
  });
  auto evb = std::make_unique<EventBase>();
  evbPtr = evb.get();
  evb->timer().scheduleTimeout(&timeout, kNeverExpires);
  evb.reset();
  EXPECT_TRUE(timeout.ran);
  EXPECT_FALSE(posted);
  EXPECT_TRUE(destroyed);
}

TEST(EventBaseTimerTeardownTest, CancelledTimeoutSchedulesLoopCallback) {
  FlagLoopCallback loopCallback;
  EventBase* evbPtr = nullptr;
  ActionTimeout timeout([&] { evbPtr->runInLoop(&loopCallback); });
  auto evb = std::make_unique<EventBase>();
  evbPtr = evb.get();
  evb->timer().scheduleTimeout(&timeout, kNeverExpires);
  evb.reset();
  EXPECT_TRUE(timeout.ran);
  EXPECT_FALSE(loopCallback.ran);
  EXPECT_FALSE(loopCallback.isLoopCallbackScheduled());
}

// A cancelled timeout can schedule on a new timer; that one is cancelled too,
// still before the queue is gone.
TEST(EventBaseTimerTeardownTest, CancelledTimeoutRecreatesTimer) {
  bool destroyed = false;
  EventBase* evbPtr = nullptr;
  ActionTimeout second([&] {
    evbPtr->runInEventBaseThread(
        [guard = makeGuard([&destroyed] { destroyed = true; })] {});
  });
  ActionTimeout first([&] {
    evbPtr->timer().scheduleTimeout(&second, kNeverExpires);
  });
  auto evb = std::make_unique<EventBase>();
  evbPtr = evb.get();
  evb->timer().scheduleTimeout(&first, kNeverExpires);
  evb.reset();
  EXPECT_TRUE(first.ran);
  EXPECT_TRUE(second.ran);
  EXPECT_TRUE(destroyed);
}

// Work drained during destruction can still schedule on the timer, including
// through a pointer cached from timer() earlier.
TEST(EventBaseTimerTeardownTest, DrainedFunctionSchedulesTimeouts) {
  ActionTimeout viaCachedTimer;
  ActionTimeout viaTimer;
  auto evb = std::make_unique<EventBase>();
  EventBase* evbPtr = evb.get();
  HHWheelTimer* cachedTimer = &evb->timer();
  evb->runInEventBaseThread([&] {
    cachedTimer->scheduleTimeout(&viaCachedTimer, kNeverExpires);
    evbPtr->timer().scheduleTimeout(&viaTimer, kNeverExpires);
  });
  evb.reset();
  EXPECT_TRUE(viaCachedTimer.ran);
  EXPECT_TRUE(viaTimer.ran);
}

// A timeout scheduled while EventBaseLocal values are destroyed is still
// cancelled while the queue exists.
TEST(EventBaseTimerTeardownTest, LocalValueDestructorSchedulesTimeout) {
  struct Scheduler {
    Scheduler(EventBase* evb, ActionTimeout* timeout)
        : evb_(evb), timeout_(timeout) {}
    Scheduler(Scheduler&&) = delete;
    Scheduler& operator=(Scheduler&&) = delete;
    ~Scheduler() { evb_->timer().scheduleTimeout(timeout_, kNeverExpires); }

    EventBase* evb_;
    ActionTimeout* timeout_;
  };
  bool posted = false;
  bool destroyed = false;
  EventBase* evbPtr = nullptr;
  ActionTimeout timeout([&] {
    evbPtr->runInEventBaseThread(
        [&posted, guard = makeGuard([&destroyed] { destroyed = true; })] {
          posted = true;
        });
  });
  EventBaseLocal<Scheduler> local;
  auto evb = std::make_unique<EventBase>();
  evbPtr = evb.get();
  local.emplace(*evb, evb.get(), &timeout);
  evb.reset();
  EXPECT_TRUE(timeout.ran);
  EXPECT_FALSE(posted);
  EXPECT_TRUE(destroyed);
}

// A timeout that reschedules itself every time it is cancelled is cancelled a
// bounded number of times, then left to member destruction as before.
TEST(EventBaseTimerTeardownTest, SelfReschedulingTimeoutIsBounded) {
  struct Rescheduler : HHWheelTimer::Callback {
    void timeoutExpired() noexcept override {
      ++runs;
      evb->timer().scheduleTimeout(this, kNeverExpires);
    }
    EventBase* evb = nullptr;
    int runs = 0;
  };
  // Never destroyed: it stays scheduled on the EventBase's last timer.
  static auto* const leaked = new std::vector<Rescheduler*>();
  auto* rescheduler = leaked->emplace_back(new Rescheduler());
  auto evb = std::make_unique<EventBase>();
  rescheduler->evb = evb.get();
  evb->timer().scheduleTimeout(rescheduler, kNeverExpires);
  evb.reset();
  // Four cancels at the end of the destructor body, then one during member
  // destruction.
  EXPECT_EQ(rescheduler->runs, 5);
}

// Drains a list the way Thrift and mcrouter flush lists do.
TEST(LoopCallbackListTest, Drain) {
  std::vector<int> log;
  RecordingLoopCallback first(log, 1);
  RecordingLoopCallback second(log, 2);
  EventBase::LoopCallbackList list;
  EXPECT_TRUE(list.empty());

  list.push_back(first);
  list.push_back(second);
  EXPECT_FALSE(list.empty());
  EXPECT_EQ(2u, list.size());
  EXPECT_TRUE(first.isLoopCallbackScheduled());

  EventBase::LoopCallbackList moved;
  // A cast instead of std::move keeps lint from flagging the moved-from checks.
  moved = static_cast<EventBase::LoopCallbackList&&>(list);
  EXPECT_TRUE(list.empty());
  auto callbacks = static_cast<EventBase::LoopCallbackList&&>(moved);
  EXPECT_TRUE(moved.empty());
  while (!callbacks.empty()) {
    auto& callback = callbacks.front();
    callbacks.pop_front();
    EXPECT_FALSE(callback.isLoopCallbackScheduled());
    callback.runLoopCallback();
  }
  EXPECT_EQ((std::vector<int>{1, 2}), log);
}

TEST(LoopCallbackListTest, DestroyedCallbackUnlinks) {
  std::vector<int> log;
  RecordingLoopCallback kept(log, 1);
  EventBase::LoopCallbackList list;
  {
    RecordingLoopCallback destroyed(log, 2);
    list.push_back(destroyed);
    list.push_back(kept);
    EXPECT_EQ(2u, list.size());
  }
  EXPECT_EQ(1u, list.size());
  EXPECT_EQ(&kept, &list.front());

  kept.cancelLoopCallback();
  EXPECT_TRUE(list.empty());
  EXPECT_FALSE(kept.isLoopCallbackScheduled());
  EXPECT_TRUE(log.empty());
}

} // namespace test
} // namespace folly
