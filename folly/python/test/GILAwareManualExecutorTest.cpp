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

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

#include <Python.h>

#include <folly/Executor.h>
#include <folly/portability/GTest.h>
#include <folly/portability/SysSyscall.h>
#include <folly/portability/Unistd.h>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/prctl.h>
#endif

namespace folly::python::test {

class GILAwareManualExecutorTest : public testing::Test {
 protected:
  void SetUp() override { gstate_ = PyGILState_Ensure(); }

  void TearDown() override { PyGILState_Release(gstate_); }

 private:
  PyGILState_STATE gstate_{PyGILState_UNLOCKED};
};

TEST_F(GILAwareManualExecutorTest, DriveReleasesHeldGILWhileWaiting) {
  GILAwareManualExecutor executor;
  bool ran = false;
  std::thread producer([&] {
    // Can only acquire the GIL once `drive` has released it.
    auto gstate = PyGILState_Ensure();
    executor.add([&] { ran = true; });
    PyGILState_Release(gstate);
  });

  executor.drive();
  producer.join();

  EXPECT_TRUE(ran);
}

TEST_F(GILAwareManualExecutorTest, DriveWaitsOnThreadWithoutGIL) {
  GILAwareManualExecutor executor;
  bool ran = false;
  std::thread driver([&] { executor.drive(); });
  executor.waitForWaitingDrivers(1);

  executor.add([&] { ran = true; });
  driver.join();

  EXPECT_TRUE(ran);
}

TEST_F(GILAwareManualExecutorTest, DriveWaitsAfterThisThreadReleasedGIL) {
  GILAwareManualExecutor executor;
  bool ran = false;
  std::thread producer([&] {
    executor.waitForWaitingDrivers(1);
    executor.add([&] { ran = true; });
  });

  // The shape of a Cython `nogil` block: this thread has a thread state but
  // has released the GIL.
  auto* savedState = PyEval_SaveThread();
  executor.drive();
  PyEval_RestoreThread(savedState);
  producer.join();

  EXPECT_TRUE(ran);
}

TEST_F(GILAwareManualExecutorTest, DriveReleasesLockBeforeReacquiringGIL) {
  GILAwareManualExecutor executor;
  int ran = 0;
  std::thread producer([&] {
    auto gstate = PyGILState_Ensure();
    executor.add([&] { ++ran; });
    // The woken driver now waits for the GIL this thread holds; it must not
    // hold the executor's lock while it does.
    executor.waitForWaitingDrivers(0);
    executor.add([&] { ++ran; });
    PyGILState_Release(gstate);
  });

  executor.drive();
  producer.join();

  EXPECT_EQ(ran, 2);
}

// The thread is parked only where pthread_exit unwinds (glibc).
#if defined(__GLIBC__)
namespace {

// A thread waits in `drive()` while the interpreter begins finalizing, then a
// task wakes it, so it re-takes the GIL during finalization.
std::atomic<long> driverThreadId{0};
std::atomic<bool> driveReturned{false};
GILAwareManualExecutor* finalizingExecutor = nullptr;
bool taskBeforeFinalization = false;

void driveUntilTask() {
  driverThreadId = ::syscall(SYS_gettid);
  auto gstate = PyGILState_Ensure();
  finalizingExecutor->drive();
  driveReturned = true;
  PyGILState_Release(gstate);
}

// The driver's /proc syscall file, opened before the child stops being
// dumpable, which makes its /proc files unreadable to a non-root user.
int driverSyscallFile = -1;

// The syscall the driver is blocked in, or -1 while it runs.
long driverSyscall() {
  char line[64] = {};
  if (::pread(driverSyscallFile, line, sizeof(line) - 1, 0) <= 0) {
    return -1;
  }
  char* end = nullptr;
  const long number = std::strtol(line, &end, 10);
  return end == line ? -1 : number;
}

// Whether the driver sits in the park, the wait CPython 3.14 and
// `ScopedGILRelease` both use for a thread CPython will not let run on.
bool driverParked() {
  // The `pause` syscall is x86-only; aarch64 and riscv64 pause() uses ppoll.
#if defined(SYS_pause)
  return driverSyscall() == SYS_pause;
#else
  return driverSyscall() == SYS_ppoll;
#endif
}

// Nothing can wait for another thread to enter a syscall, so this polls the
// driver's syscall file, and `driveReturned` with it, until `done`; no outcome
// depends on how long it takes.
template <typename Done>
void pollDriverUntil(Done done) {
  while (!done()) {
    std::this_thread::yield();
  }
}

// Returns once the driver is parked or has run on; if it aborts instead, so
// does this process.
void waitForDriverOutcome() {
  pollDriverUntil([] { return driverParked() || driveReturned.load(); });
}

void postTaskDuringFinalization(void*) {
  if (taskBeforeFinalization) {
    // Lets the woken driver, already waiting for the GIL, take it.
    auto* state = PyEval_SaveThread();
    waitForDriverOutcome();
    PyEval_RestoreThread(state);
  } else {
    finalizingExecutor->add([] {});
    waitForDriverOutcome();
  }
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
    postTaskDuringFinalization};

// Runs in a death-test child: finalizes the interpreter while another thread
// drives the executor, and exits 0 only if that thread was woken, reached the
// park and never ran on.
[[noreturn]] void finalizeWhileDriving(bool beforeFinalization) {
  taskBeforeFinalization = beforeFinalization;
  // Never destroyed: its driver stays parked until the process exits.
  finalizingExecutor = new GILAwareManualExecutor();
  auto* mainState = PyEval_SaveThread();
  // Detached: with the fix the driver stays parked until the child exits.
  // NOLINTNEXTLINE(facebook-hte-BadCall-detach)
  std::thread(driveUntilTask).detach();
  finalizingExecutor->waitForWaitingDrivers(1);
  char path[64];
  std::snprintf(
      path, sizeof(path), "/proc/self/task/%ld/syscall", driverThreadId.load());
  driverSyscallFile = ::open(path, O_RDONLY);
  // A failure here is an abort; keep it from dumping core.
  prctl(PR_SET_DUMPABLE, 0);
  PyEval_RestoreThread(mainState);
  if (beforeFinalization) {
    // The driver wakes and blocks on the GIL this thread holds.
    finalizingExecutor->add([] {});
    finalizingExecutor->waitForWaitingDrivers(0);
    pollDriverUntil([] { return driverSyscall() == SYS_futex; });
  }
  auto* probe = PyModule_Create(&finalizationProbe);
  PyDict_SetItemString(PyImport_GetModuleDict(), "finalization_probe", probe);
  Py_DECREF(probe);
  Py_FinalizeEx();
  std::_Exit(driverParked() && !driveReturned.load() ? 0 : 1);
}

} // namespace

TEST_F(
    GILAwareManualExecutorTest, DriveEndingAfterFinalizationBeganParksThread) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(finalizeWhileDriving(false), testing::ExitedWithCode(0), "")
      << "task posted after finalization began";
  EXPECT_EXIT(finalizeWhileDriving(true), testing::ExitedWithCode(0), "")
      << "driver blocked on the GIL when finalization began";
}
#endif

TEST_F(
    GILAwareManualExecutorTest,
    DestroyWhileAnotherThreadReleasesLastKeepAlive) {
  auto executor = std::make_unique<GILAwareManualExecutor>();
  std::atomic<bool> released{false};
  std::thread releaser(
      [keepAlive = getKeepAliveToken(*executor), &released]() mutable {
        keepAlive.reset();
        released.store(true, std::memory_order_relaxed);
        released.notify_one();
      });
  // Relaxed on both sides: destruction must be safe without synchronizing
  // with the thread that released the last keep-alive. Acquire/release here
  // would order that release before destruction and hide the race from TSAN.
  released.wait(false, std::memory_order_relaxed);

  executor.reset();
  releaser.join();
}

} // namespace folly::python::test

// Python expects one initialization per process, however the tests are run;
// each test case only takes the GIL.
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  Py_Initialize();
  return RUN_ALL_TESTS();
}
