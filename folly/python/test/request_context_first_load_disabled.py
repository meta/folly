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

import importlib
import os
import sys
from unittest import TestCase

import folly.python.test.request_context_helper as helper


class RequestContextFirstLoadDisabledTest(TestCase):
    """Keep one test method: cold-import checks modify process-global state."""

    def test_disabled_first_load_does_not_seed_context(self) -> None:
        os.environ["DISABLE_FOLLY_PYTHON_REQUEST_CONTEXT"] = "1"
        helper.setContext()
        if "folly.request_context" in sys.modules:
            self.fail("request-context module was not cold")
        context = importlib.import_module("folly.request_context")
        context.ensure()
        self.assertTrue(context.save())
        self.assertFalse(context.get_from_contextvar())
        helper.clearContext()
