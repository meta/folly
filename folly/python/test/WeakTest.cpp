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

#include <gtest/gtest.h>
#include <folly/python/ScopedGILRelease.h>
#include <folly/python/Weak.h>

TEST(WeakPython, isLinked) {
  if (folly::python::isLinked()) {
    EXPECT_TRUE(Py_GetVersion != nullptr);
    auto version = Py_GetVersion();
    EXPECT_NE(version, nullptr);
  } else {
    EXPECT_TRUE(Py_GetVersion == nullptr);
  }
}

TEST(WeakPython, isFinalizing) {
  // This should always be false, since we never finalize an interperter
  // And never SEGFAULT
  EXPECT_EQ(false, folly::python::isLinked() && Py_IsFinalizing());
}

TEST(WeakPython, noThreadStateWithoutInterpreter) {
  // Linked or not, no interpreter runs here, so nothing is attached or
  // released, and an unlinked Python's weak symbols are never called.
  EXPECT_EQ(folly::python::attachedThreadState(), nullptr);
  folly::python::ScopedGILRelease release;
}

TEST(WeakPython, notAttachedToAnyInterpreterWithoutInterpreter) {
  // No interpreter runs here, so no thread is attached to one, and an
  // unlinked Python's weak symbols are never called.
  EXPECT_FALSE(folly::python::isAttachedToInterpreter(0));
}
