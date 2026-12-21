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

#include <memory>
#include <folly/concurrency/DeadlockDetector.h>
#include <folly/executors/IOThreadPoolDeadlockDetectorObserver.h>

namespace folly {

IOThreadPoolDeadlockDetectorObserver::IOThreadPoolDeadlockDetectorObserver(
    DeadlockDetectorFactory* deadlockDetectorFactory, const std::string& name)
    : name_(name), deadlockDetectorFactory_(deadlockDetectorFactory) {}

void IOThreadPoolDeadlockDetectorObserver::registerEventBase(
    EventBase& evb) noexcept {
  if (!deadlockDetectorFactory_) {
    return;
  }

  auto registration = std::make_shared<SynchronizedDetectorRegistration>();
  registrations_.wlock()->insert_or_assign(&evb, registration);
  evb.runInEventBaseThread(
      [registration,
       deadlockDetectorFactory = deadlockDetectorFactory_,
       name = name_,
       &evb] {
        auto state = registration->wlock();
        if (!state->active) {
          return;
        }

        auto tid = folly::getOSThreadID();
        auto detectorName = name + ":" + folly::to<std::string>(tid);
        state->detector = deadlockDetectorFactory->create(&evb, detectorName);
      });
}

void IOThreadPoolDeadlockDetectorObserver::unregisterEventBase(
    EventBase& evb) noexcept {
  if (!deadlockDetectorFactory_) {
    return;
  }

  std::shared_ptr<SynchronizedDetectorRegistration> registration;
  {
    auto registrations = registrations_.wlock();
    auto it = registrations->find(&evb);
    if (it == registrations->end()) {
      return;
    }
    registration = std::move(it->second);
    registrations->erase(it);
  }

  std::unique_ptr<DeadlockDetector> detector;
  {
    auto state = registration->wlock();
    state->active = false;
    detector = std::move(state->detector);
  }
}

/* static */ std::unique_ptr<IOThreadPoolDeadlockDetectorObserver>
IOThreadPoolDeadlockDetectorObserver::create(const std::string& name) {
  auto* deadlockDetectorFactory = DeadlockDetectorFactory::instance();
  return std::make_unique<IOThreadPoolDeadlockDetectorObserver>(
      deadlockDetectorFactory, name);
}

} // namespace folly
