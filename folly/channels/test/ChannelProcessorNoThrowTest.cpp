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
#include <vector>

#include <folly/ScopeGuard.h>
#include <folly/channels/ChannelProcessor.h>
#include <folly/coro/Error.h>
#include <folly/debugging/exception_tracer/ExceptionTracerLib.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/portability/GMock.h>

#if FOLLY_HAS_EXCEPTION_TRACER

namespace folly {
namespace channels {

using namespace testing;

namespace {

std::atomic<int> numThrows{0};

void onCxaThrow(void*, std::type_info*, void (**)(void*)) noexcept {
  ++numThrows;
}

void onCxaRethrow() noexcept {
  ++numThrows;
}

void onRethrowException(std::exception_ptr) noexcept {
  ++numThrows;
}

// Counts every C++ throw and rethrow while in scope.
class ThrowCounter {
 public:
  ThrowCounter() {
    numThrows = 0;
    exception_tracer::registerCxaThrowCallback(onCxaThrow);
    exception_tracer::registerCxaRethrowCallback(onCxaRethrow);
    exception_tracer::registerRethrowExceptionCallback(onRethrowException);
  }

  ~ThrowCounter() {
    exception_tracer::unregisterRethrowExceptionCallback(onRethrowException);
    exception_tracer::unregisterCxaRethrowCallback(onCxaRethrow);
    exception_tracer::unregisterCxaThrowCallback(onCxaThrow);
  }

  ThrowCounter(const ThrowCounter&) = delete;
  ThrowCounter& operator=(const ThrowCounter&) = delete;

  int count() const { return numThrows.load(); }
};

struct MockCallback {
  MOCK_METHOD(void, onInputValue, (int value));
};

} // namespace

class ChannelProcessorNoThrowFixture : public Test {
 protected:
  ChannelProcessorNoThrowFixture()
      : processor_(createChannelProcessor<std::string>(&executor_)) {}

  folly::ManualExecutor executor_;
  ChannelProcessor<std::string> processor_;
  StrictMock<MockCallback> callback_;
};

TEST_F(
    ChannelProcessorNoThrowFixture,
    ResumableChannel_CoErrorReinitializeException_ReinitializesWithoutThrowing) {
  struct ReceiverInfo {
    size_t index;
  };

  struct State {
    size_t receiverIndex;
  };

  auto receivers = std::vector<Receiver<int>>();
  auto [receiver0, sender0] = Channel<int>::create();
  auto [receiver1, sender1] = Channel<int>::create();
  receivers.push_back(std::move(receiver0));
  receivers.push_back(std::move(receiver1));
  int numInitializeCalls = 0;
  processor_.addResumableChannelWithState(
      "one",
      ReceiverInfo{0},
      [&](ReceiverInfo receiverInfo,
          State& state) -> folly::coro::movable_task<Receiver<int>> {
        numInitializeCalls++;
        state.receiverIndex = receiverInfo.index;
        co_return std::move(receivers[receiverInfo.index]);
      },
      [&](Try<int> value, State& state) -> folly::coro::movable_task<void> {
        if (*value == -1) {
          co_yield folly::coro::co_error(
              ReinitializeException(ReceiverInfo{state.receiverIndex + 1}));
        }
        callback_.onInputValue(*value);
      },
      State());
  executor_.drain();
  EXPECT_EQ(numInitializeCalls, 1);

  EXPECT_CALL(callback_, onInputValue(1));
  EXPECT_CALL(callback_, onInputValue(2));
  EXPECT_CALL(callback_, onInputValue(3));

  ThrowCounter throwCounter;
  sender0.write(1);
  sender0.write(-1);
  sender0.write(999); // Should not be received
  sender1.write(2);
  sender1.write(3);
  executor_.drain();

  EXPECT_EQ(numInitializeCalls, 2);
  EXPECT_EQ(throwCounter.count(), 0);
}

TEST_F(
    ChannelProcessorNoThrowFixture,
    ResumableChannel_InitializeCoErrorOnClosedException_ClosesWithoutThrowing) {
  struct InitializeArg {};
  struct State {};

  bool stillProcessing = true;
  auto guard = folly::makeGuard([&] { stillProcessing = false; });

  ThrowCounter throwCounter;
  processor_.addResumableChannelWithState(
      "one",
      InitializeArg{},
      [guard = std::move(guard)](
          auto, auto&) -> folly::coro::movable_task<Receiver<int>> {
        co_yield folly::coro::co_error(OnClosedException());
      },
      [&](auto, auto&) -> folly::coro::movable_task<void> { co_return; },
      State());
  executor_.drain();

  EXPECT_FALSE(stillProcessing);
  EXPECT_EQ(throwCounter.count(), 0);
}

} // namespace channels
} // namespace folly

#endif // FOLLY_HAS_EXCEPTION_TRACER
