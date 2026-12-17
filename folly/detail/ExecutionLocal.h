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

#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <utility>

#include <folly/CPortability.h>
#include <folly/lang/Pretty.h>

namespace folly::detail {

using execution_local_id = std::size_t;

FOLLY_EXPORT FOLLY_NOINLINE execution_local_id execution_local_key_id_slow(
    std::atomic<execution_local_id>& cached, char const* name) noexcept;

struct execution_local_binding {
  execution_local_id id;
  void const* instance;
  execution_local_binding* prev;
};

FOLLY_EXPORT execution_local_binding*& execution_local_current_head() noexcept;

/// execution_local_state
///
/// A scheduler owns one initially empty state per execution. Keep the state
/// alive while any of its bindings are live. Do not activate it concurrently
/// or inherit another execution's bindings.
class execution_local_state {
 public:
  constexpr execution_local_state() noexcept = default;
  execution_local_state(execution_local_state const&) = delete;
  execution_local_state(execution_local_state&&) = delete;
  execution_local_state& operator=(execution_local_state const&) = delete;
  execution_local_state& operator=(execution_local_state&&) = delete;
  ~execution_local_state() = default;

  bool empty() const noexcept { return head_ == nullptr; }

 private:
  friend execution_local_binding*& execution_local_current_head() noexcept;

  execution_local_binding* head_{nullptr};
};

FOLLY_EXPORT execution_local_state*& execution_local_state_slot() noexcept;

/// execution_local_activation
///
/// Install a state for the duration of one resume. Construct and destroy the
/// activation on the scheduler stack, on the same thread. Destroy nested
/// activations in reverse construction order.
class execution_local_activation {
 public:
  explicit execution_local_activation(execution_local_state& state) noexcept
      : slot_(execution_local_state_slot()),
        prev_(std::exchange(slot_, &state)) {}

  execution_local_activation(execution_local_activation const&) = delete;
  execution_local_activation(execution_local_activation&&) = delete;
  execution_local_activation& operator=(execution_local_activation const&) =
      delete;
  execution_local_activation& operator=(execution_local_activation&&) = delete;
  ~execution_local_activation() { slot_ = prev_; }

 private:
  execution_local_state*& slot_;
  execution_local_state* prev_;
};

/// execution_local_key
///
/// Name a scoped binding with a named, externally linked Tag whose value_type
/// is the bound type. Tags must have distinct pretty names. DSOs sharing the
/// provider must use the same tag definition and compiler spelling. Resolving
/// a key's ID for the first time may allocate and take a lock. An empty-list
/// find() returns without resolving the ID.
/// Bound values must outlive their bindings. Destroy bindings in reverse order
/// within each execution. Without scheduler activation, bindings are local to
/// the thread.
template <typename Tag>
class execution_local_key {
  using T = typename Tag::value_type;

  static execution_local_id id() noexcept {
    using Cache = std::atomic<execution_local_id>;
    /* library-local */ static constinit Cache cached{0};
    auto const value = cached.load(std::memory_order_relaxed);
    if (value == 0) [[unlikely]] {
      return execution_local_key_id_slow(cached, folly::pretty_name<Tag>());
    }
    return value;
  }

  class binding : public execution_local_binding {
   public:
    binding(execution_local_id key, void const* instance, T& value) noexcept
        : execution_local_binding{key, instance, nullptr},
          head_(execution_local_current_head()),
          value_(std::addressof(value)) {
      prev = std::exchange(head_, this);
    }

    binding(binding const&) = delete;
    binding(binding&&) = delete;
    binding& operator=(binding const&) = delete;
    binding& operator=(binding&&) = delete;
    ~binding() {
      assert(head_ == this);
      head_ = prev;
    }

    T* value() const noexcept { return value_; }

   private:
    execution_local_binding*& head_;
    T* value_;
  };

 public:
  [[nodiscard]] auto bind(void const* instance, T& value) const noexcept {
    return binding(id(), instance, value);
  }

  T* find(void const* instance) const noexcept {
    auto node = execution_local_current_head();
    if (!node) {
      return nullptr;
    }
    auto const key = id();
    for (; node; node = node->prev) {
      if (node->id == key && node->instance == instance) {
        return static_cast<binding*>(node)->value();
      }
    }
    return nullptr;
  }
};

} // namespace folly::detail
