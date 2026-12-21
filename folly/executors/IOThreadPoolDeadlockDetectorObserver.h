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

#include <folly/Singleton.h>
#include <folly/concurrency/DeadlockDetector.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/executors/ThreadPoolExecutor.h>

namespace folly {

class IOThreadPoolDeadlockDetectorObserver
    : public folly::IOThreadPoolExecutorBase::IOObserver {
 public:
  IOThreadPoolDeadlockDetectorObserver(
      folly::DeadlockDetectorFactory* deadlockDetectorFactory,
      const std::string& name);

  void registerEventBase(EventBase& evb) noexcept override;
  void unregisterEventBase(EventBase& evb) noexcept override;

  static std::unique_ptr<IOThreadPoolDeadlockDetectorObserver> create(
      const std::string& name);

 private:
  struct DetectorRegistration {
    bool active{true};
    std::unique_ptr<folly::DeadlockDetector> detector;
  };
  using SynchronizedDetectorRegistration =
      folly::Synchronized<DetectorRegistration>;

  const std::string name_;
  folly::DeadlockDetectorFactory* deadlockDetectorFactory_;
  folly::Synchronized<std::unordered_map<
      folly::EventBase*,
      std::shared_ptr<SynchronizedDetectorRegistration>>>
      registrations_;
};

} // namespace folly
