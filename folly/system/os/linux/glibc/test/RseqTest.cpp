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

#include <folly/system/os/linux/glibc/rseq.h>

#include <thread>

#include <folly/portability/GTest.h>
#include <folly/portability/Sched.h>

TEST(LinuxGlibcRseq, Getcpu) {
  const auto first = folly::linux_glibc_rseq_getcpu();
  const auto available = folly::linux_glibc_rseq_available();
  EXPECT_EQ(available, folly::linux_glibc_rseq_offset() != -1);
  if constexpr (!folly::linux_glibc_rseq_maybe_available) {
    EXPECT_FALSE(available);
  }
  if (!available) {
    EXPECT_EQ(-1, first);
    EXPECT_EQ(-1, folly::linux_glibc_rseq_getcpu());
    return;
  }
  EXPECT_GE(first, 0);

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ
  std::thread([] {
    const int expected = sched_getcpu();
    ASSERT_GE(expected, 0);
    ASSERT_LT(expected, CPU_SETSIZE);
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(expected, &mask);
    ASSERT_EQ(0, sched_setaffinity(0, sizeof(mask), &mask));
    EXPECT_EQ(expected, folly::linux_glibc_rseq_getcpu());
  }).join();
#endif
}
