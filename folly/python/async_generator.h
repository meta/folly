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

#include <folly/Portability.h>

#include <memory>

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#if FOLLY_HAS_COROUTINES

namespace folly {
namespace python {

template <typename T>
using NextResult = typename coro::AsyncGenerator<T>::NextResult;

template <typename T>
class AsyncGeneratorWrapper {
 public:
  AsyncGeneratorWrapper() = default;
  explicit AsyncGeneratorWrapper(coro::AsyncGenerator<T>&& gen)
      : gen_(std::make_shared<coro::AsyncGenerator<T>>(std::move(gen))) {}

  ~AsyncGeneratorWrapper() = default;

  AsyncGeneratorWrapper(const AsyncGeneratorWrapper&) = delete;
  AsyncGeneratorWrapper& operator=(const AsyncGeneratorWrapper&) = delete;
  AsyncGeneratorWrapper(AsyncGeneratorWrapper&&) = default;
  AsyncGeneratorWrapper& operator=(AsyncGeneratorWrapper&&) = default;

  coro::movable_task<NextResult<T>> getNext() { return getNext(gen_); }

 private:
  // Callers hand this task to an executor and keep only the task, so it can
  // outlive the wrapper; it owns the generator for as long as it runs.
  static coro::movable_task<NextResult<T>> getNext(
      std::shared_ptr<coro::AsyncGenerator<T>> gen) {
    if (!gen) {
      co_return NextResult<T>{};
    }
    co_return co_await gen->next();
  }

  std::shared_ptr<coro::AsyncGenerator<T>> gen_;
};

} // namespace python
} // namespace folly

#endif
