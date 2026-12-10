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

#include <Python.h>

#include <atomic>
#include <functional>
#include <utility>

#ifdef Py_GIL_DISABLED
#include <latch>
#include <thread>
#include <vector>
#endif

#include <folly/ScopeGuard.h>
#include <folly/portability/GTest.h>
#include <folly/python/import.h>

namespace folly::python::test {
namespace {

class PythonThreadState {
 public:
  PythonThreadState() : state_{PyGILState_Ensure()} {}
  ~PythonThreadState() { PyGILState_Release(state_); }

 private:
  PyGILState_STATE state_;
};

class MockCythonImport {
 public:
  using ImportHandler = std::function<int()>;

  static MockCythonImport& getInstance() {
    static MockCythonImport mock;
    return mock;
  }

  static int import() { return getInstance().call(); }

  void reset() {
    callCount_.store(0);
    resetImportHandler();
  }

  void resetImportHandler() {
    importHandler_ = [] { return 0; };
  }

  void onImport(ImportHandler handler) { importHandler_ = std::move(handler); }

  size_t callCount() const { return callCount_.load(); }

 private:
  int call() {
    ++callCount_;
    return importHandler_();
  }

  std::atomic<size_t> callCount_{0};
  ImportHandler importHandler_{[] { return 0; }};
};

class ImportCacheTest : public testing::Test {
 public:
  void SetUp() override {
    mainThreadState_ = PyEval_SaveThread();
    MockCythonImport::getInstance().reset();
#ifdef Py_GIL_DISABLED
    // With the GIL enabled at run time (for example PYTHON_GIL=1) the racing
    // tests hang rather than fail, so stop here with the reason instead.
    PythonThreadState gil;
    PyObject* const isGilEnabled = PySys_GetObject("_is_gil_enabled");
    ASSERT_NE(nullptr, isGilEnabled);
    PyObject* const enabled = PyObject_CallNoArgs(isGilEnabled);
    ASSERT_NE(nullptr, enabled);
    int const gilEnabled = PyObject_IsTrue(enabled);
    Py_DECREF(enabled);
    ASSERT_EQ(0, gilEnabled) << "the GIL is enabled at run time";
    ASSERT_TRUE(PyGC_IsEnabled())
        << "the racing tests wait on a collection stopping the world";
#endif
  }

  void TearDown() override { PyEval_RestoreThread(mainThreadState_); }

 private:
  PyThreadState* mainThreadState_{nullptr};
};

TEST_F(ImportCacheTest, allowsRecursiveImportFromSameThread) {
  PythonThreadState gil;

  auto& mock = MockCythonImport::getInstance();
  import_cache_nocapture cache{MockCythonImport::import};

  constexpr size_t kRecursiveImports = 3;
  size_t recursiveImportsRemaining = kRecursiveImports;
  mock.onImport([&] {
    if (recursiveImportsRemaining != 0) {
      --recursiveImportsRemaining;
      // Re-enter the same cache while the import function is still active.
      return cache() ? 0 : -1;
    }
    return 0;
  });
  auto resetImportHandler = folly::makeGuard([&] {
    mock.resetImportHandler();
  });

  EXPECT_TRUE(cache());
  EXPECT_EQ(0, recursiveImportsRemaining);
  EXPECT_EQ(kRecursiveImports + 1, mock.callCount());

  EXPECT_TRUE(cache());
  EXPECT_EQ(kRecursiveImports + 1, mock.callCount());
}

#ifdef Py_GIL_DISABLED
constexpr size_t kRacingCallers = 4;

// Calls the cache from several attached threads at once and returns how many
// of the calls succeeded.
size_t callFromRacingThreads(import_cache_nocapture const& cache) {
  std::latch allReady{kRacingCallers};
  std::atomic<size_t> succeeded{0};
  std::vector<std::thread> callers;
  callers.reserve(kRacingCallers);
  for (size_t i = 0; i < kRacingCallers; ++i) {
    callers.emplace_back([&] {
      // Attached, like a real cython import, so waiters exercise the detach in
      // ScopedGILRelease.
      PythonThreadState gil;
      // Nobody calls cache() until every caller is attached and ready.
      allReady.arrive_and_wait();
      if (cache()) {
        ++succeeded;
      }
    });
  }
  for (auto& caller : callers) {
    caller.join();
  }
  return succeeded.load();
}

// Called from inside the import. A collection stops the world, which waits for
// every other attached thread to detach, and while the import runs the other
// callers can detach only by parking in the guard: so on return they all wait.
// It returns without stopping the world if collection is disabled (SetUp
// checks) or another collection is already running, which nothing else here
// starts.
void waitForTheOtherCallersToPark() {
  PyGC_Collect();
}

// Only meaningful without the GIL: with it, the second caller cannot enter the
// import while the first is still inside it.
TEST_F(ImportCacheTest, initializesOnceWhenThreadsRace) {
  auto& mock = MockCythonImport::getInstance();
  import_cache_nocapture cache{MockCythonImport::import};

  mock.onImport([] {
    waitForTheOtherCallersToPark();
    return 0;
  });

  EXPECT_EQ(kRacingCallers, callFromRacingThreads(cache));
  EXPECT_EQ(1, mock.callCount());
}

// A caller that the importer's release does not wake gives up at the guard's
// time limit and imports again without it, which raises the count.
TEST_F(ImportCacheTest, wakesAParkedCallerToRetryAFailedImport) {
  auto& mock = MockCythonImport::getInstance();
  import_cache_nocapture cache{MockCythonImport::import};

  mock.onImport([&mock] {
    if (mock.callCount() == 1) {
      waitForTheOtherCallersToPark();
      return -1;
    }
    return 0;
  });

  EXPECT_EQ(kRacingCallers - 1, callFromRacingThreads(cache));
  EXPECT_EQ(2, mock.callCount());
}

// A recursive call that parked would wait on its own import until the guard's
// time limit.
TEST_F(ImportCacheTest, recursiveImportDoesNotPark) {
  auto& mock = MockCythonImport::getInstance();
  import_cache_nocapture cache{MockCythonImport::import};

  std::latch reentering{1};
  std::atomic<bool> importReturned{false};
  bool reentered = false;
  mock.onImport([&] {
    if (std::exchange(reentered, true)) {
      return 0;
    }
    reentering.count_down();
    return cache() ? 0 : -1;
  });

  std::thread importer([&] {
    PythonThreadState gil;
    EXPECT_TRUE(cache());
    importReturned = true;
  });
  {
    PythonThreadState gil;
    reentering.wait();
    // The collection waits for the importer to detach, which it does only by
    // parking or by returning from the call.
    PyGC_Collect();
    EXPECT_TRUE(importReturned.load());
  }
  importer.join();
}
#endif

} // namespace
} // namespace folly::python::test

// Python expects one initialization per process, however the tests are run;
// each test case only detaches the main thread.
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  Py_Initialize();
  return RUN_ALL_TESTS();
}
