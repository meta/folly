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
#include <stdexcept>

#include <folly/MPMCQueue.h>
#include <folly/executors/task_queue/BlockingQueue.h>
#include <folly/lang/Exception.h>
#include <folly/portability/SysTypes.h>
#include <folly/synchronization/LifoSem.h>

namespace folly {

template <
    class T,
    QueueBehaviorIfFull kBehavior = QueueBehaviorIfFull::THROW,
    class Semaphore = folly::LifoSem>
class LifoSemMPMCQueue : public BlockingQueue<T> {
 public:
  // Note: The queue pre-allocates all memory for max_capacity
  explicit LifoSemMPMCQueue(
      size_t max_capacity,
      const typename Semaphore::Options& semaphoreOptions = {})
      : sem_(semaphoreOptions), queue_(max_capacity) {}

  BlockingQueueAddResult add(T&& item) override {
    switch (kBehavior) { // static
      case QueueBehaviorIfFull::THROW:
        if (!queue_.writeIfNotFull(std::move(item))) {
          throw QueueFullException("LifoSemMPMCQueue full, can't add item");
        }
        break;
      case QueueBehaviorIfFull::BLOCK:
        queue_.blockingWrite(std::move(item));
        break;
    }
    return sem_.post();
  }

  T take() override {
    sem_.wait();
    T item;
    while (!queue_.readIfNotEmpty(item)) {
    }
    return item;
  }

  folly::Optional<T> try_take_for(std::chrono::milliseconds time) override {
    if (!sem_.try_wait_for(time)) {
      return folly::none;
    }
    T item;
    while (!queue_.readIfNotEmpty(item)) {
    }
    return item;
  }

  size_t capacity() { return queue_.capacity(); }

  size_t size() override { return sem_.valueGuess(); }

  size_t capacityAtPriority(uint8_t index) override {
    checkIndex(index);
    return queue_.capacity();
  }

  folly::Optional<size_t> sizeGuessAtPriority(uint8_t index) override {
    checkIndex(index);
    // sizeGuess() can be briefly negative while a read is in flight.
    return static_cast<size_t>(std::max<ssize_t>(queue_.sizeGuess(), 0));
  }

 private:
  static void checkIndex(uint8_t index) {
    if (index != 0) {
      throw_exception<std::out_of_range>("LifoSemMPMCQueue has one queue");
    }
  }

  Semaphore sem_;
  folly::MPMCQueue<T> queue_;
};

} // namespace folly
