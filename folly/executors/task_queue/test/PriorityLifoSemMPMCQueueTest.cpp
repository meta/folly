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

#include <folly/executors/task_queue/PriorityLifoSemMPMCQueue.h>

#include <stdexcept>
#include <vector>

#include <folly/Range.h>
#include <folly/container/Enumerate.h>
#include <folly/executors/task_queue/LifoSemMPMCQueue.h>
#include <folly/portability/GTest.h>

using namespace folly;

TEST(PriorityLifoSemMPMCQueue, ZeroNumPrioritiesThrows) {
  EXPECT_THROW(
      (PriorityLifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW>(0, 1)),
      std::invalid_argument);
}

TEST(PriorityLifoSemMPMCQueue, EmptyCapacitiesThrows) {
  const std::vector<size_t> capacities;
  EXPECT_THROW(
      (PriorityLifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW>(
          folly::range(capacities))),
      std::invalid_argument);
}

TEST(PriorityLifoSemMPMCQueue, TooManyCapacitiesThrows) {
  const std::vector<size_t> capacities(256, 1);
  EXPECT_THROW(
      (PriorityLifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW>(
          folly::range(capacities))),
      std::invalid_argument);
}

TEST(PriorityLifoSemMPMCQueue, Capacities) {
  const std::vector<size_t> capacities = {1, 2, 3};
  PriorityLifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW> q(
      folly::range(capacities));

  for (auto capacity : folly::enumerate(capacities)) {
    auto pri = static_cast<int8_t>(capacity.index) - 1;
    for (size_t i = 0; i < *capacity; ++i) {
      EXPECT_NO_THROW(q.addWithPriority(0, pri)) << *capacity << " " << i;
    }
    EXPECT_THROW(q.addWithPriority(0, pri), QueueFullException) << *capacity;
  }
}

TEST(PriorityLifoSemMPMCQueue, ReportsEachPriorityQueue) {
  const std::vector<size_t> capacities = {2, 4};
  PriorityLifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW> q(
      folly::range(capacities));
  q.addWithPriority(0, Executor::LO_PRI);
  for (int i = 0; i < 3; ++i) {
    q.addWithPriority(0, Executor::HI_PRI);
  }

  EXPECT_EQ(q.capacityAtPriority(0), 2);
  EXPECT_EQ(q.capacityAtPriority(1), 4);
  EXPECT_EQ(q.sizeGuessAtPriority(0), size_t{1});
  EXPECT_EQ(q.sizeGuessAtPriority(1), size_t{3});

  q.take();
  EXPECT_EQ(q.sizeGuessAtPriority(1), size_t{2});
}

TEST(LifoSemMPMCQueue, ReportsItsQueue) {
  LifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW> q(5);
  q.add(0);
  q.add(0);

  EXPECT_EQ(q.capacityAtPriority(0), 5);
  EXPECT_EQ(q.sizeGuessAtPriority(0), size_t{2});
}

TEST(LifoSemMPMCQueue, RejectsAnIndexPastItsQueue) {
  LifoSemMPMCQueue<int, QueueBehaviorIfFull::THROW> q(5);

  EXPECT_THROW(q.capacityAtPriority(1), std::out_of_range);
  EXPECT_THROW(q.sizeGuessAtPriority(1), std::out_of_range);
}

TEST(BlockingQueue, ReportsNothingByDefault) {
  struct MinimalQueue : BlockingQueue<int> {
    BlockingQueueAddResult add(int&&) override { return {}; }
    int take() override { return 0; }
    folly::Optional<int> try_take_for(std::chrono::milliseconds) override {
      return folly::none;
    }
    size_t size() override { return 0; }
  };
  MinimalQueue q;

  EXPECT_EQ(q.capacityAtPriority(0), 0);
  EXPECT_EQ(q.sizeGuessAtPriority(0), folly::none);
}
