#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# pyre-unsafe

import unittest
from sys import platform

# pyre-fixme[21]: Could not find name `test_set_executor_cython` in `folly.python.test`.
from folly.python.test import test_set_executor_cython


class TestSetExecutor(unittest.TestCase):
    def test_set_custom_executor(self):
        test_set_executor_cython.test_set_custom_executor(self)

    def test_cannot_override_existing_loop(self):
        test_set_executor_cython.test_cannot_override_existing_loop(self)

    def test_clear_existing_loop(self):
        test_set_executor_cython.test_clear_existing_loop(self)

    # Windows uses ProactorExecutor, which has no drive-before-dealloc setting,
    # so this test only exists on other platforms.
    if not platform.startswith("win"):

        def test_any_caller_can_request_drive_before_dealloc(self):
            for lookups in (
                [(True, False), (True, True)],
                # getExecutor() from a bridge, then a caller that needs the drive.
                [(False, False), (False, True)],
                [(True, True), (True, False)],
            ):
                with self.subTest(lookups=lookups):
                    self.assertEqual(
                        test_set_executor_cython.plain_callback_runs_at_dealloc(
                            self, lookups
                        ),
                        1,
                    )
            with self.subTest("custom executor"):
                test_set_executor_cython.draining_lookups_keep_custom_executor(self)
            with self.subTest("proactor executor"):
                test_set_executor_cython.draining_lookups_keep_proactor_executor(self)
