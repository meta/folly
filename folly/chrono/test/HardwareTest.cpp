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

#include <folly/chrono/Hardware.h>

#include <folly/portability/GTest.h>

TEST(HardwareTest, MeasurementIsOrdered) {
  auto const start = folly::hardware_timestamp_measurement_start();
  auto const stop = folly::hardware_timestamp_measurement_stop();
  EXPECT_LE(start, stop);
}

#if FOLLY_X64
// On x86-64 the measurement functions and hardware_timestamp() all read the
// TSC, so their values interleave. A wrong high half breaks the ordering.
TEST(HardwareTest, MeasurementMatchesHardwareTimestamp) {
  auto const before = folly::hardware_timestamp();
  auto const start = folly::hardware_timestamp_measurement_start();
  auto const stop = folly::hardware_timestamp_measurement_stop();
  auto const after = folly::hardware_timestamp();
  EXPECT_LE(before, start);
  EXPECT_LE(start, stop);
  EXPECT_LE(stop, after);
}
#endif
