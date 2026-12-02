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

#include <folly/io/async/IoUringBackend.h>
#include <folly/portability/GTest.h>

#if FOLLY_HAS_LIBURING

namespace folly::test {

class IoUringTest : public ::testing::Test {
 protected:
  void SetUp() final override {
    if (!IoUringBackend::isAvailable()) {
      GTEST_SKIP() << "IoUringBackend not available";
    }
    SetUpImpl();
  }

  // Override for fixture setup that requires an available backend.
  virtual void SetUpImpl() {}
};

} // namespace folly::test

#endif
