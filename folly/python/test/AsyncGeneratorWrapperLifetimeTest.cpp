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
#include <memory>

#include <folly/coro/Baton.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/memory/SanitizeLeak.h>
#include <folly/portability/GTest.h>
#include <folly/python/async_generator.h>

namespace folly {
namespace python {
namespace test {

namespace {

// Records when the generator's frame is destroyed. A sanitizer does not see
// that frame freed under a running task, because it comes from the coroutine
// frame allocator rather than from malloc.
struct Sentinel {
  explicit Sentinel(std::atomic<int>& order, std::atomic<int>& destroyedAt)
      : order_(order), destroyedAt_(destroyedAt) {}
  ~Sentinel() { destroyedAt_ = ++order_; }

  std::atomic<int>& order_;
  std::atomic<int>& destroyedAt_;
};

coro::AsyncGenerator<int> makeGatedGenerator(
    coro::Baton& gate, std::atomic<int>& order, std::atomic<int>& destroyedAt) {
  Sentinel sentinel{order, destroyedAt};
  co_await gate;
  co_yield 1;
  co_yield 2;
}

} // namespace

// The shape every Python caller uses: the task goes to an executor and the
// caller keeps only the task, so dropping the wrapper while a `getNext()` is
// in flight must not take the generator with it.
TEST(AsyncGeneratorWrapperTest, GetNextOutlivesTheWrapper) {
  auto gate = std::make_unique<coro::Baton>();
  std::atomic<int> order{0};
  std::atomic<int> destroyedAt{0};
  auto executor = std::make_unique<ManualExecutor>();
  auto wrapper = std::make_unique<AsyncGeneratorWrapper<int>>(
      makeGatedGenerator(*gate, order, destroyedAt));
  int completedAt = 0;
  int value = 0;
  co_withExecutor(executor.get(), wrapper->getNext())
      .start([&](folly::Try<NextResult<int>>&& result) {
        ASSERT_FALSE(result.hasException());
        ASSERT_TRUE(result.value().has_value());
        value = result.value().value();
        completedAt = ++order;
      });
  executor->drain(); // the task suspends inside the generator

  wrapper.reset();
  if (destroyedAt.load() != 0) {
    // A task suspended in a destroyed frame never releases its keep-alive or
    // leaves the baton's wait list, so destroying either here would hang or
    // assert and hide this failure.
    folly::annotate_object_leaked(executor.release());
    folly::annotate_object_leaked(gate.release());
    FAIL() << "the generator died with the wrapper";
  }

  gate->post();
  executor->drain();

  EXPECT_EQ(value, 1);
  EXPECT_GT(completedAt, 0) << "the task never completed";
  // The generator is destroyed with the task's own frame, so it is not leaked
  // and it outlived every resumption.
  EXPECT_GT(destroyedAt.load(), 0) << "the generator leaked";
  EXPECT_LT(destroyedAt.load(), completedAt);
}

TEST(AsyncGeneratorWrapperTest, GetNextOnADefaultConstructedWrapper) {
  coro::blockingWait([]() -> coro::movable_task<void> {
    AsyncGeneratorWrapper<int> wrapper;
    auto result = co_await wrapper.getNext();
    EXPECT_FALSE(result.has_value());
  }());
}

TEST(AsyncGeneratorWrapperTest, GetNextOnAMovedFromWrapper) {
  coro::blockingWait([]() -> coro::movable_task<void> {
    coro::Baton gate;
    std::atomic<int> order{0};
    std::atomic<int> destroyedAt{0};
    AsyncGeneratorWrapper<int> wrapper{
        makeGatedGenerator(gate, order, destroyedAt)};
    AsyncGeneratorWrapper<int> moved{std::move(wrapper)};
    auto result = co_await wrapper.getNext(); // NOLINT(bugprone-use-after-move)
    EXPECT_FALSE(result.has_value());
  }());
}

} // namespace test
} // namespace python
} // namespace folly
