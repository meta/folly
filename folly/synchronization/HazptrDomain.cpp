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

#include <folly/synchronization/HazptrDomain.h>

#include <cstddef>
#include <queue>
#include <type_traits>

#include <glog/logging.h>
#include <folly/ExceptionString.h>
#include <folly/Function.h>
#include <folly/ScopeGuard.h>
#include <folly/lang/Exception.h>

#if FOLLY_HAZPTR_USE_POP_SIGNALS
#include <folly/portability/Asm.h>

#include <cerrno>
#include <cstdint>
#include <mutex>

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#endif

namespace folly::detail {

void hazptr_inline_executor_add(folly::Function<void()> func) {
  using Queue = std::queue<folly::Function<void()>>;
  thread_local Queue* current = nullptr;

  if (current != nullptr) {
    current->push(std::move(func));
    return;
  }

  Queue queue;
  current = &queue;
  auto cleanup = makeGuard([&] { current = nullptr; });
  auto logException = []() noexcept {
    LOG(ERROR) << "HazptrDomain threw unhandled "
               << exceptionStr(current_exception());
  };

  catch_exception(std::exchange(func, {}), logException);

  while (!queue.empty()) {
    catch_exception(std::ref(queue.front()), logException);
    queue.pop();
  }
}

} // namespace folly::detail

#if FOLLY_HAZPTR_USE_POP_SIGNALS

namespace folly {
namespace detail {
namespace {

/// Per-thread ping state. The handler must not lock the registry.
struct HazptrPingRec {
  std::atomic<uint64_t> ping_req{0};
  std::atomic<uint64_t> ack{0};
  pthread_t handle{};
  HazptrPingRec* next{nullptr};
  uint32_t refs{0};
  /// Reclaimer-only, written while holding the registry mutex.
  uint64_t wait_req{0};
  bool signaled{false};
};

/// constinit so this outlives hazptr_tc and the handler runs no TLS ctor.
/// initial-exec: the handler must not call __tls_get_addr.
__attribute__((tls_model("initial-exec"))) constinit thread_local HazptrPingRec
    ping_rec;

__attribute__((tls_model("initial-exec"))) constinit thread_local std::atomic<
    HazptrPingRec*>
    tl_ping_rec{nullptr};

/// initial-exec so the handler does not call __tls_get_addr.
__attribute__((tls_model("initial-exec"))) constinit thread_local std::atomic<
    HazptrPopActive*>
    tl_active_head{nullptr};

/// Relaxed copy. The reader's signal fence orders a finished store.
void hazptr_pop_publish_active() noexcept {
  for (HazptrPopActive* node = tl_active_head.load(std::memory_order_relaxed);
       node != nullptr;
       node = node->next.load(std::memory_order_relaxed)) {
    std::atomic<const void*>* pub = node->pub;
    if (pub == nullptr) {
      continue;
    }
    const void* value = node->priv.load(std::memory_order_relaxed);
    pub->store(value, std::memory_order_relaxed);
  }
}

struct PingRegistry {
  std::mutex mu;
  HazptrPingRec* head{nullptr};
};

PingRegistry& ping_registry() {
  static PingRegistry registry;
  return registry;
}

constexpr int kPingSignal = SIGUSR1;

void ping_handler(int) {
  int saved = errno;
  HazptrPingRec* r = tl_ping_rec.load(std::memory_order_acquire);
  if (r) {
    uint64_t q = r->ping_req.load(std::memory_order_acquire);
    // After the ping_req load, so the copy orders with the fetch_add.
    hazptr_pop_publish_active();
    r->ack.store(q, std::memory_order_release);
  }
  errno = saved;
}

void ping_atfork_prepare() {
  ping_registry().mu.lock();
}

void ping_atfork_parent() {
  ping_registry().mu.unlock();
}

void ping_atfork_child() {
  // Child keeps this thread only. Other threads' TLS is gone.
  auto& reg = ping_registry();
  HazptrPingRec* self = tl_ping_rec.load(std::memory_order_relaxed);
  if (self != nullptr && self->refs > 0) {
    self->next = nullptr;
    self->handle = pthread_self();
    reg.head = self;
  } else {
    reg.head = nullptr;
  }
  reg.mu.unlock();
}

void ensure_ping_installed() {
  static std::once_flag once;
  std::call_once(once, [] {
    struct sigaction sa {};
    sa.sa_handler = ping_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    // sigaction sets errno.
    PCHECK(sigaction(kPingSignal, &sa, nullptr) == 0);
    int rc = pthread_atfork(
        ping_atfork_prepare, ping_atfork_parent, ping_atfork_child);
    // pthread_atfork returns an error number and does not set errno.
    CHECK_EQ(rc, 0) << "hazptr pthread_atfork failed: " << rc;
  });
}

} // namespace

void hazptr_pop_activate(HazptrPopActive* node) {
  if (node->linked) {
    return;
  }
  DCHECK(node->pub != nullptr);
  // One ref per active record, so a thread with no hazptr_tc is still signaled.
  hazptr_ping_register_thread();
  // Signal fence so the handler does not walk a half-linked node.
  node->next.store(
      tl_active_head.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  tl_active_head.store(node, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  node->linked = true;
}

void hazptr_pop_deactivate(HazptrPopActive* node) noexcept {
  if (!node->linked) {
    return;
  }
  // Null priv first so a late handler publishes null. The store below
  // covers a handler that already ran.
  node->priv.store(nullptr, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  if (node->pub != nullptr) {
    node->pub->store(nullptr, std::memory_order_release);
  }
  std::atomic_signal_fence(std::memory_order_seq_cst);

  HazptrPopActive* head = tl_active_head.load(std::memory_order_relaxed);
  if (head == node) {
    tl_active_head.store(
        node->next.load(std::memory_order_relaxed), std::memory_order_relaxed);
  } else {
    for (HazptrPopActive* prev = head; prev != nullptr;) {
      HazptrPopActive* next = prev->next.load(std::memory_order_relaxed);
      if (next == node) {
        prev->next.store(
            node->next.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        break;
      }
      prev = next;
    }
  }
  std::atomic_signal_fence(std::memory_order_seq_cst);
  node->next.store(nullptr, std::memory_order_relaxed);
  node->linked = false;
  hazptr_ping_deregister_thread();
}

void hazptr_ping_register_thread() {
  // Odr-use the record before hazptr_tc's constructor finishes.
  HazptrPingRec& rec = ping_rec;
  auto& reg = ping_registry();
  ensure_ping_installed();
  std::lock_guard<std::mutex> guard(reg.mu);
  if (rec.refs == 0) {
    rec.handle = pthread_self();
    tl_ping_rec.store(&rec, std::memory_order_release);
    rec.next = reg.head;
    reg.head = &rec;
  }
  ++rec.refs;
}

void hazptr_ping_deregister_thread() {
  HazptrPingRec& rec = ping_rec;
  auto& reg = ping_registry();
  std::lock_guard<std::mutex> guard(reg.mu);
  if (rec.refs == 0) {
    return;
  }
  if (--rec.refs > 0) {
    return;
  }
  HazptrPingRec** link = &reg.head;
  while (*link != nullptr) {
    if (*link == &rec) {
      *link = rec.next;
      break;
    }
    link = &(*link)->next;
  }
  rec.next = nullptr;
  // Null before unlock. A handler on this thread must not take the mutex.
  tl_ping_rec.store(nullptr, std::memory_order_release);
}

void hazptr_ping_all_threads() {
  // Do not signal the caller. Publish its slots here; the fence orders
  // those stores with the copy.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  hazptr_pop_publish_active();

  auto& reg = ping_registry();
  std::lock_guard<std::mutex> guard(reg.mu);
  pthread_t self = pthread_self();

  for (HazptrPingRec* rec = reg.head; rec != nullptr; rec = rec->next) {
    rec->signaled = false;
    if (rec->refs == 0 || pthread_equal(rec->handle, self)) {
      continue;
    }
    uint64_t req = rec->ping_req.fetch_add(1, std::memory_order_seq_cst) + 1;
    int rc = pthread_kill(rec->handle, kPingSignal);
    // pthread_kill returns an error number and does not set errno.
    CHECK_EQ(rc, 0) << "hazptr pthread_kill failed: " << rc;
    rec->wait_req = req;
    rec->signaled = true;
  }

  for (HazptrPingRec* rec = reg.head; rec != nullptr; rec = rec->next) {
    if (!rec->signaled) {
      continue;
    }
    for (int spins = 0;
         rec->ack.load(std::memory_order_acquire) < rec->wait_req;
         ++spins) {
      if (spins < 256) {
        asm_volatile_pause();
      } else {
        sched_yield();
      }
    }
  }
}

} // namespace detail
} // namespace folly

#endif // FOLLY_HAZPTR_USE_POP_SIGNALS
