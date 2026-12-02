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

#include <folly/python/GILAwareManualExecutor.h>

#include <optional>

#include <folly/python/ScopedGILRelease.h>
#include <folly/python/Weak.h>

#include <folly/ScopeGuard.h>

#if defined(__APPLE__)
#include <TargetConditionals.h> // @manual
#endif

namespace folly {
namespace python {
namespace {

// Releases the GIL, if this thread holds it, while the executor waits for
// work. Unlocks the caller's lock before re-acquiring the GIL, to avoid
// deadlock if another GIL-owning thread is calling add. No-op where there is
// no interpreter.
class ReleaseGILWhileWaiting {
 public:
#if defined(__APPLE__) && (TARGET_OS_SIMULATOR || TARGET_OS_IPHONE)
  explicit ReleaseGILWhileWaiting(std::unique_lock<std::mutex>&) {}
#else
  explicit ReleaseGILWhileWaiting(std::unique_lock<std::mutex>& lock)
      : lock_(lock) {
    // On 3.11 and older, once a subinterpreter has existed, `ScopedGILRelease`
    // also accepts a thread that has released the GIL, such as one destroying
    // this executor in a Cython `nogil` block. Here waiting while holding the
    // GIL is the lesser risk, so require an attached thread state as well.
    if (attachedThreadState() != nullptr) {
      gilRelease_.emplace();
    }
  }
  ~ReleaseGILWhileWaiting() { lock_.unlock(); }
  ReleaseGILWhileWaiting(const ReleaseGILWhileWaiting&) = delete;
  ReleaseGILWhileWaiting& operator=(const ReleaseGILWhileWaiting&) = delete;
  ReleaseGILWhileWaiting(ReleaseGILWhileWaiting&&) = delete;
  ReleaseGILWhileWaiting& operator=(ReleaseGILWhileWaiting&&) = delete;

 private:
  std::unique_lock<std::mutex>& lock_;
  // Destroyed after the destructor body, so the GIL is re-acquired only once
  // the caller's lock is released.
  std::optional<ScopedGILRelease> gilRelease_;
#endif
};

} // namespace

GILAwareManualExecutor::~GILAwareManualExecutor() {
  while (keepAliveCount_.load(std::memory_order_relaxed)) {
    drive();
  }
  driveImpl();
}

void GILAwareManualExecutor::add(Func callback) {
  std::lock_guard lock(lock_);
  funcs_.emplace(std::move(callback));
  // Under the lock: once it is released, the destructor may observe the final
  // keep-alive release and destroy `cv_`.
  cv_.notify_one();
}

void GILAwareManualExecutor::waitForWaitingDrivers(size_t count) {
  std::unique_lock lock(lock_);
  waitingDriversCv_.wait(lock, [&] { return waitingDrivers_ == count; });
}

void GILAwareManualExecutor::waitBeforeDrive() {
  std::unique_lock lock(lock_);
  if (!funcs_.empty()) {
    return;
  }

  ReleaseGILWhileWaiting gilRelease(lock);
  ++waitingDrivers_;
  waitingDriversCv_.notify_all();
  cv_.wait(lock, [&] { return !funcs_.empty(); });
  --waitingDrivers_;
  waitingDriversCv_.notify_all();
}

void GILAwareManualExecutor::driveImpl() {
  Func func;
  while (true) {
    {
      std::lock_guard lock(lock_);
      if (funcs_.empty()) {
        break;
      }

      func = std::move(funcs_.front());
      funcs_.pop();
    }
    func();
    func = nullptr;
  }
}

} // namespace python
} // namespace folly
