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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <thread>
#include <vector>

#include <Python.h>

#include <folly/portability/GTest.h>

#if defined(__linux__)
#include <sys/prctl.h>
#endif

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

TEST_F(
    ScopedGILReleaseTest, IsAttachedToInterpreterMatchesOnlyItsOwnInterpreter) {
  auto* mainState = PyThreadState_Get();
  const auto mainId =
      PyInterpreterState_GetID(PyThreadState_GetInterpreter(mainState));
  EXPECT_TRUE(isAttachedToInterpreter(mainId));

  PyThreadState_Swap(nullptr);
  auto* subState = Py_NewInterpreter();
  ASSERT_NE(subState, nullptr);
  const auto subId =
      PyInterpreterState_GetID(PyThreadState_GetInterpreter(subState));
  EXPECT_TRUE(isAttachedToInterpreter(subId));
  EXPECT_FALSE(isAttachedToInterpreter(mainId));
  Py_EndInterpreter(subState);
  PyThreadState_Swap(mainState);

  auto* savedState = PyEval_SaveThread();
  EXPECT_FALSE(isAttachedToInterpreter(mainId));
  PyEval_RestoreThread(savedState);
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

// The thread is parked only where pthread_exit unwinds (glibc).
#if defined(__GLIBC__)
namespace {

// A thread leaves a `ScopedGILRelease` scope once the interpreter has begun
// finalizing, so it re-takes the GIL then. Stages: 1 the scope is open, 2 the
// thread may leave it, 3 the thread ran on past it. `leaving` shows the
// thread got as far as ending its scope.
std::atomic<int> stage{0};
std::atomic<bool> leaving{false};
bool optionalHolder = false;
bool blockedOnGIL = false;

// Nothing observable says a thread is waiting inside CPython for the GIL, so
// the cases give the other thread time to get there.
void sleepFor(std::chrono::milliseconds duration) {
  // NOLINTNEXTLINE(facebook-hte-BadCall-sleep_for)
  std::this_thread::sleep_for(duration);
}

void waitForStage(int wanted) {
  while (stage.load() < wanted) {
    sleepFor(std::chrono::milliseconds(1));
  }
}

void holdReleasedScope() {
  auto gstate = PyGILState_Ensure();
  if (optionalHolder) {
    std::optional<ScopedGILRelease> release;
    release.emplace();
    stage = 1;
    waitForStage(2);
    leaving = true;
  } else {
    ScopedGILRelease release;
    stage = 1;
    waitForStage(2);
    leaving = true;
  }
  stage = 3;
  PyGILState_Release(gstate);
}

void duringFinalization(void*) {
  if (blockedOnGIL) {
    // Lets the thread already waiting for the GIL take it.
    auto* state = PyEval_SaveThread();
    sleepFor(std::chrono::milliseconds(500));
    PyEval_RestoreThread(state);
  } else {
    stage = 2;
  }
  sleepFor(std::chrono::milliseconds(500));
}

PyModuleDef finalizationProbe = {
    PyModuleDef_HEAD_INIT,
    "finalization_probe",
    nullptr,
    -1,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    duringFinalization};

// Runs in a death-test child: finalizes the interpreter while another thread
// is inside a released scope, and exits 0 only if that thread reached the end
// of its scope and never ran on past it.
[[noreturn]] void finalizeWithScopeOpen(bool optional, bool blocked) {
#if defined(__linux__)
  // A failure here is an abort; keep it from dumping core.
  prctl(PR_SET_DUMPABLE, 0);
#endif
  optionalHolder = optional;
  blockedOnGIL = blocked;
  auto* mainState = PyEval_SaveThread();
  // Detached: with the fix the thread stays parked until the child exits.
  // NOLINTNEXTLINE(facebook-hte-BadCall-detach)
  std::thread(holdReleasedScope).detach();
  waitForStage(1);
  PyEval_RestoreThread(mainState);
  if (blocked) {
    // The thread leaves its scope and blocks on the GIL this thread holds.
    stage = 2;
    sleepFor(std::chrono::milliseconds(200));
  }
  auto* probe = PyModule_Create(&finalizationProbe);
  PyDict_SetItemString(PyImport_GetModuleDict(), "finalization_probe", probe);
  Py_DECREF(probe);
  Py_FinalizeEx();
  std::_Exit(leaving.load() && stage.load() != 3 ? 0 : 1);
}

} // namespace

TEST_F(ScopedGILReleaseTest, ScopeEndingAfterFinalizationBeganParksThread) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  struct Case {
    const char* name;
    bool optional;
    bool blocked;
  };
  std::vector<Case> cases = {
      {"local holder, scope ends after finalization began", false, false},
      {"std::optional holder, scope ends after it began", true, false},
  };
#ifndef Py_GIL_DISABLED
  // Without a GIL there is nothing to block on before finalization begins.
  cases.push_back(
      {"local holder, blocked on the GIL when it began", false, true});
  cases.push_back(
      {"std::optional holder, blocked on the GIL when it began", true, true});
#endif
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    EXPECT_EXIT(
        finalizeWithScopeOpen(c.optional, c.blocked),
        testing::ExitedWithCode(0),
        "");
  }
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
