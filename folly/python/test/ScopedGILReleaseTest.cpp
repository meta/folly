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

#include <folly/python/ScopedGILRelease.h>

#include <thread>

#include <Python.h>

#include <folly/portability/GTest.h>

namespace folly::python::test {

class ScopedGILReleaseTest : public testing::Test {
 protected:
  void SetUp() override { gstate_ = PyGILState_Ensure(); }

  void TearDown() override { PyGILState_Release(gstate_); }

 private:
  PyGILState_STATE gstate_{PyGILState_UNLOCKED};
};

TEST_F(ScopedGILReleaseTest, ReleasesGILThisThreadHolds) {
  ASSERT_EQ(attachedThreadState(), PyThreadState_Get());
  {
    ScopedGILRelease release;
    EXPECT_EQ(attachedThreadState(), nullptr);
    bool ran = false;
    std::thread other([&] {
      auto gstate = PyGILState_Ensure();
      ran = true;
      PyGILState_Release(gstate);
    });
    other.join();
    EXPECT_TRUE(ran);
  }
  EXPECT_EQ(attachedThreadState(), PyThreadState_Get());
}

TEST_F(ScopedGILReleaseTest, NoOpOnThreadWithoutThreadState) {
  std::thread noThreadState([] {
    EXPECT_EQ(attachedThreadState(), nullptr);
    ScopedGILRelease release;
  });
  noThreadState.join();
}

TEST_F(ScopedGILReleaseTest, NoOpOnceSubinterpreterExistedAndGILReleased) {
  // Creating a subinterpreter makes `PyGILState_Check` report true on every
  // thread for the rest of the process.
  auto* mainState = PyThreadState_Swap(nullptr);
  auto* subState = Py_NewInterpreter();
  ASSERT_NE(subState, nullptr);
  Py_EndInterpreter(subState);
  PyThreadState_Swap(mainState);

  auto* savedState = PyEval_SaveThread();
  EXPECT_EQ(attachedThreadState(), nullptr);
  {
    ScopedGILRelease release;
  }
  PyEval_RestoreThread(savedState);
}

#if PY_VERSION_HEX >= 0x030c0000 // >= 3.12
TEST_F(ScopedGILReleaseTest, ReleasesOwnGILSubinterpreterLock) {
  // A thread attached to a subinterpreter with its own GIL holds that GIL, not
  // the main interpreter's, and releases it all the same.
  std::thread subinterpreterThread([] {
    PyInterpreterConfig config{};
    config.check_multi_interp_extensions = 1;
    config.gil = PyInterpreterConfig_OWN_GIL;
    PyThreadState* subState = nullptr;
    ASSERT_FALSE(
        PyStatus_Exception(Py_NewInterpreterFromConfig(&subState, &config)));
    ASSERT_EQ(attachedThreadState(), subState);
    {
      ScopedGILRelease release;
      EXPECT_EQ(attachedThreadState(), nullptr);
    }
    EXPECT_EQ(attachedThreadState(), subState);
    Py_EndInterpreter(subState);
  });
  // Creating the subinterpreter may need the main interpreter's GIL.
  auto* savedState = PyEval_SaveThread();
  subinterpreterThread.join();
  PyEval_RestoreThread(savedState);
}
#endif

} // namespace folly::python::test

// Python expects one initialization per process, however the tests are run;
// each test case only takes the GIL.
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  Py_Initialize();
  return RUN_ALL_TESTS();
}
