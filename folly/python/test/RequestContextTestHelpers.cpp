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

#include <folly/python/test/RequestContextTestHelpers.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <folly/io/async/Request.h>

namespace folly::python::test {
namespace {

// Changes the RequestContext from C++ and returns how many context
// variables that left set in the attached interpreter's current context.
Py_ssize_t setContextAndCountVariables() {
  folly::RequestContext::setContext(std::make_shared<folly::RequestContext>());
  PyObject* context = PyContext_CopyCurrent();
  Py_ssize_t set = context == nullptr ? -1 : PyObject_Length(context);
  Py_XDECREF(context);
  return set;
}

// While installed, records the raw blocks CPython allocates and can keep
// one block when it is freed, handing it to the next allocation of its
// size, as an allocator that reuses freed memory may. Whether the system
// allocator does so depends on what else it has freed.
class RawBlockRecycler {
 public:
  RawBlockRecycler() {
    PyMem_GetAllocator(PYMEM_DOMAIN_RAW, &base_);
    PyMemAllocatorEx hook{
        this, &hookMalloc, &hookCalloc, &hookRealloc, &hookFree};
    PyMem_SetAllocator(PYMEM_DOMAIN_RAW, &hook);
  }
  ~RawBlockRecycler() {
    PyMem_SetAllocator(PYMEM_DOMAIN_RAW, &base_);
    if (kept_ != nullptr) {
      base_.free(base_.ctx, kept_);
    }
  }

  // Keeps the recorded block holding `address` once it is freed, and stops
  // recording. Returns false if no recorded block holds it.
  bool keepBlockHolding(const void* address) {
    std::lock_guard<std::mutex> guard(mutex_);
    recording_ = false;
    auto* byte = static_cast<const char*>(address);
    for (const auto& [block, size] : sizes_) {
      if (byte >= static_cast<char*>(block) &&
          byte < static_cast<char*>(block) + size) {
        keep_ = block;
        keepSize_ = size;
      }
    }
    sizes_.clear();
    return keep_ != nullptr;
  }

 private:
  static RawBlockRecycler* self(void* ctx) {
    return static_cast<RawBlockRecycler*>(ctx);
  }
  static void* hookMalloc(void* ctx, size_t size) {
    return self(ctx)->allocate(size, false);
  }
  static void* hookCalloc(void* ctx, size_t count, size_t size) {
    return self(ctx)->allocate(count * size, true);
  }
  static void* hookRealloc(void* ctx, void* block, size_t size) {
    auto* recycler = self(ctx);
    std::lock_guard<std::mutex> guard(recycler->mutex_);
    recycler->sizes_.erase(block);
    void* moved = recycler->base_.realloc(recycler->base_.ctx, block, size);
    if (recycler->recording_ && moved != nullptr) {
      recycler->sizes_[moved] = size;
    }
    return moved;
  }
  static void hookFree(void* ctx, void* block) {
    auto* recycler = self(ctx);
    std::lock_guard<std::mutex> guard(recycler->mutex_);
    if (block != nullptr && block == recycler->keep_) {
      recycler->kept_ = block;
      recycler->keep_ = nullptr;
      return;
    }
    recycler->sizes_.erase(block);
    recycler->base_.free(recycler->base_.ctx, block);
  }
  void* allocate(size_t size, bool zero) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (kept_ != nullptr && size == keepSize_) {
      void* block = std::exchange(kept_, nullptr);
      if (zero) {
        std::memset(block, 0, size);
      }
      return block;
    }
    void* block =
        zero ? base_.calloc(base_.ctx, 1, size) : base_.malloc(base_.ctx, size);
    if (recording_ && block != nullptr) {
      sizes_[block] = size;
    }
    return block;
  }

  PyMemAllocatorEx base_{};
  std::mutex mutex_;
  std::unordered_map<void*, size_t> sizes_;
  bool recording_{true};
  void* keep_{nullptr};
  size_t keepSize_{0};
  void* kept_{nullptr};
};

} // namespace

Py_ssize_t setContextInSubinterpreter() {
  PyThreadState* main = PyThreadState_Get();
  PyInterpreterConfig config = _PyInterpreterConfig_INIT;
  PyThreadState* sub = nullptr;
  if (PyStatus_Exception(Py_NewInterpreterFromConfig(&sub, &config))) {
    return -1;
  }
  Py_ssize_t set = setContextAndCountVariables();
  Py_EndInterpreter(sub);
  PyThreadState_Swap(main);
  return set;
}

int setContextInInterpreterReusingOwnerAddress(
    const char* importOwner, Py_ssize_t* ownerSet, Py_ssize_t* laterSet) {
  PyThreadState* main = PyThreadState_Get();
  RawBlockRecycler recycler;
  PyThreadState* owner = Py_NewInterpreter();
  if (owner == nullptr) {
    PyThreadState_Swap(main);
    return -1;
  }
  bool imported = PyRun_SimpleString(importOwner) == 0;
  if (imported) {
    *ownerSet = setContextAndCountVariables();
  }
  PyInterpreterState* ownerInterpreter = PyThreadState_GetInterpreter(owner);
  bool kept = recycler.keepBlockHolding(ownerInterpreter);
  Py_EndInterpreter(owner);
  PyThreadState_Swap(main);
  if (!imported || !kept) {
    return -1;
  }
  PyThreadState* later = Py_NewInterpreter();
  if (later == nullptr) {
    PyThreadState_Swap(main);
    return -1;
  }
  bool reused = PyThreadState_GetInterpreter(later) == ownerInterpreter;
  if (reused) {
    *laterSet = setContextAndCountVariables();
  }
  Py_EndInterpreter(later);
  PyThreadState_Swap(main);
  return reused ? 1 : 0;
}

} // namespace folly::python::test
