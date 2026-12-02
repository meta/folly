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

#include <folly/synchronization/test/FlatCombiningTestHelpers.h>

#include <latch>
#include <mutex>

#include <folly/portability/GTest.h>
#include <folly/synchronization/FlatCombining.h>

#include <glog/logging.h>

using namespace folly::test;

namespace {

class DrainTestCombiner : public folly::FlatCombining<DrainTestCombiner> {
 public:
  DrainTestCombiner(std::latch& pruning, std::latch& resume_pruning)
      : FlatCombining(true, 2),
        pruning_(pruning),
        resume_pruning_(resume_pruning) {}

  Rec* publish_idle_record() {
    auto* rec = allocRec();
    CHECK(rec);
    rec->clearDisconnected();
    rec->setLast(0);
    pushRec(rec->getIndex());
    return rec;
  }

  void start_pruning() {
    std::lock_guard lock(m_);
    passes_ = kIdleThreshold + 1;
    setPending();
  }

  uint64_t combiningPass() {
    pruning_.count_down();
    resume_pruning_.wait();
    return FlatCombining::combiningPass();
  }

 private:
  std::latch& pruning_;
  std::latch& resume_pruning_;
};

} // namespace

constexpr int LINES = 5;
constexpr int NUM_RECS = 20;
constexpr int WORK = 0;
constexpr int ITERS = 100;

static std::vector<int> nthr = {1, 10, 20};

struct Params {
  bool combining, simple, dedicated, tc, syncop;
};

class FlatCombiningTest : public ::testing::TestWithParam<Params> {};

TEST(FlatCombiningTest, lockHolder) {
  folly::FcSimpleExample<> ex(10);
  {
    std::unique_lock<std::mutex> l;
    ex.holdLock(l);
    CHECK(l.owns_lock());
  }
  {
    std::unique_lock<std::mutex> l;
    ex.holdLock(l, std::defer_lock);
    CHECK(l.try_lock());
  }
  CHECK(ex.tryExclusive());
  ex.releaseExclusive();
}

TEST(FlatCombiningTest, drainAllWhilePruningIdleRecords) {
  std::latch pruning{1};
  std::latch resume_pruning{1};
  DrainTestCombiner fc(pruning, resume_pruning);
  auto* tail = fc.publish_idle_record();
  auto* head = fc.publish_idle_record();

  fc.start_pruning();
  pruning.wait();
  resume_pruning.count_down();
  fc.drainAll();

  std::unique_lock<std::mutex> lock;
  fc.holdLock(lock);
  EXPECT_TRUE(tail->isDisconnected());
  fc.freeRec(head);
  fc.freeRec(tail);
}

TEST_P(FlatCombiningTest, combining) {
  Params p = GetParam();
  for (auto n : nthr) {
    run_test(
        n,
        LINES,
        NUM_RECS,
        WORK,
        ITERS,
        p.combining,
        p.simple,
        p.dedicated,
        p.tc,
        p.syncop,
        true,
        true);
  }
}

TEST_P(FlatCombiningTest, more_threads_than_records) {
  int n = 20;
  int num_recs = 1;

  Params p = GetParam();
  run_test(
      n,
      LINES,
      num_recs,
      WORK,
      ITERS,
      p.combining,
      p.simple,
      p.dedicated,
      p.tc,
      p.syncop,
      true,
      true);
}

constexpr Params params[] = {
    {false, false, false, false, false}, // no combining
    // simple combining
    //  dedicated
    {true, true, true, false, true}, // no-tc sync
    {true, true, true, false, false}, // no-tc async
    {true, true, true, true, true}, // tc sync
    {true, true, true, true, false}, // tc async
    //   no dedicated
    {true, true, false, false, true}, // no-tc sync
    {true, true, false, false, false}, // no-tc async
    {true, true, false, true, true}, // tc sync
    {true, true, false, true, false}, // tc async
    // custom combining
    //  dedicated
    {true, false, true, false, true}, // no-tc sync
    {true, false, true, false, false}, // no-tc async
    {true, false, true, true, true}, // tc sync
    {true, false, true, true, false}, // tc async
    //   no dedicated
    {true, false, false, false, true}, // no-tc sync
    {true, false, false, false, false}, // no-tc async
    {true, false, false, true, true}, // tc sync
    {true, false, false, true, false}, // tc async
};

INSTANTIATE_TEST_SUITE_P(Foo, FlatCombiningTest, ::testing::ValuesIn(params));
