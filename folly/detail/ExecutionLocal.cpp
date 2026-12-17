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

#include <folly/detail/ExecutionLocal.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#include <folly/Indestructible.h>

namespace folly::detail {
namespace {

struct execution_local_registry {
  std::mutex mutex;
  std::unordered_map<std::string, execution_local_id> ids;
};

struct thread_execution_locals {
  execution_local_binding* root_head;
  execution_local_state* active;
};

constinit thread_local thread_execution_locals locals{nullptr, nullptr};

} // namespace

execution_local_id execution_local_key_id_slow(
    std::atomic<execution_local_id>& cached, char const* name) noexcept {
  static Indestructible<execution_local_registry> registry;
  std::lock_guard lock(registry->mutex);
  // IDs start at one; zero is the cache's uninitialized value.
  auto const id =
      registry->ids.try_emplace(std::string{name}, registry->ids.size() + 1)
          .first->second;
  // Racing cache misses register the same name and publish the same ID.
  cached.store(id, std::memory_order_relaxed);
  return id;
}

execution_local_state*& execution_local_state_slot() noexcept {
  return locals.active;
}

execution_local_binding*& execution_local_current_head() noexcept {
  return locals.active ? locals.active->head_ : locals.root_head;
}

} // namespace folly::detail
