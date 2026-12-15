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

#include <folly/io/async/test/TimeUtil.h>
#include <folly/portability/GTest.h>
#include <folly/testing/TestUtils.h>

/**
 * Check how long a timeout took to fire.
 *
 * This method verifies:
 * - that the timeout did not fire too early (never less than expectedMS)
 * - that the timeout fired within a reasonable period of the expected
 *   duration.  It must fire within the specified tolerance, excluding time
 *   that this process spent waiting to be scheduled.
 *
 * @param start                 A TimePoint object set just before the timeout
 *                              was scheduled.
 * @param end                   A TimePoint object set when the timeout fired.
 * @param expectedMS            The timeout duration, in milliseconds
 * @param tolerance             The tolerance, in milliseconds.
 */
#define T_CHECK_TIMEOUT(start, end, expectedMS, ...)                         \
  if (!::folly::checkTimeout(                                                \
          (start), (end), (expectedMS), false, ##__VA_ARGS__)) {             \
    ADD_FAILURE()                                                            \
        << "Timeout violates constraints, expectedMs = "                     \
        << std::chrono::duration_cast<std::chrono::milliseconds>(expectedMS) \
               .count()                                                      \
        << ", elapsed wall time ms = "                                       \
        << std::chrono::duration_cast<std::chrono::milliseconds>(            \
               (end).getTime() - (start).getTime())                          \
               .count();                                                     \
  }

/**
 * Check that a timeout did not fire early: at least expectedMS after start,
 * less 1ms for rounding.
 *
 * Unlike T_CHECK_TIMEOUT, there is no upper bound, since the time a loaded host
 * takes to run a due callback is unbounded.
 */
#define T_CHECK_NOT_EARLY(start, end, expectedMS)                             \
  do {                                                                        \
    EXPECT_FALSE((end).isUnset());                                            \
    EXPECT_GE(                                                                \
        (end).getTimeStart() - (start).getTimeEnd(),                          \
        std::chrono::nanoseconds(expectedMS) - std::chrono::milliseconds(1)); \
  } while (false)

/**
 * Check that the TimePoint first was set before second. Comparing the end of
 * one with the start of the other holds even when the clock does not advance
 * between them.
 */
#define T_CHECK_BEFORE(first, second) \
  EXPECT_LE((first).getTimeEnd(), (second).getTimeStart())

/**
 * Verify that an event took less than a specified amount of time.
 *
 * This is similar to T_CHECK_TIMEOUT, but does not fail if the event took less
 * than the allowed time.
 */
#define T_CHECK_TIME_LT(start, end, expectedMS, ...)                         \
  if (!::folly::checkTimeout(                                                \
          (start), (end), (expectedMS), true, ##__VA_ARGS__)) {              \
    ADD_FAILURE()                                                            \
        << "Interval violates constraints, expectedMs = "                    \
        << std::chrono::duration_cast<std::chrono::milliseconds>(expectedMS) \
               .count()                                                      \
        << ", elapsed wall time ms = "                                       \
        << std::chrono::duration_cast<std::chrono::milliseconds>(            \
               (end).getTime() - (start).getTime())                          \
               .count();                                                     \
  }
