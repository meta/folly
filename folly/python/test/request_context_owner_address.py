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

import sys
from sys import platform
from unittest import TestCase

import folly.python.test.request_context_helper as frc_helper


class RequestContextOwnerAddressTest(TestCase):
    # A context set from another native module is invisible on Windows, where
    # each extension links its own RequestContext state, so this test only
    # exists on other platforms instead of skipping there.
    if not platform.startswith("win"):

        def test_setContext_in_interpreter_reusing_owner_address(self) -> None:
            # The owner must be a subinterpreter, so nothing in this process
            # may import the module before the helper does.
            self.assertNotIn("folly.request_context", sys.modules)
            owner_set, later_set = (
                frc_helper.setContextInInterpreterReusingOwnerAddress()
            )
            self.assertEqual(owner_set, 1)
            self.assertIsNotNone(later_set, "no interpreter got the owner's address")
            self.assertEqual(later_set, 0)
