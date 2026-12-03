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

import asyncio
import importlib
import os
import sys
from contextvars import ContextVar

import folly.python.test.request_context_helper as helper
from later.unittest import TestCase


class RequestContextFirstLoadSyncTest(TestCase):
    """Keep one test method: cold-import checks modify process-global state."""

    def setUp(self) -> None:
        super().setUp()
        with self.assertRaises(RuntimeError):
            asyncio.get_running_loop()
        os.environ.pop("DISABLE_FOLLY_PYTHON_REQUEST_CONTEXT", None)
        self.marker = ContextVar("unrelated_marker", default=0)
        self.marker.set(41)
        self.addCleanup(helper.clearContext)
        helper.setContext()
        if "folly.request_context" in sys.modules:
            self.fail("request-context module was not cold")
        self.context = importlib.import_module("folly.request_context")
        self.captured = self.context.get_from_contextvar()
        self.assertTrue(self.captured)
        self.assertEqual(self.captured, self.context.save())

    async def test_synchronous_first_load_and_restoration(self) -> None:
        context, captured = self.context, self.captured
        for _ in range(25):
            await asyncio.sleep(0)
            self.assertEqual(captured, context.save())
            self.assertEqual(captured, context.get_from_contextvar())
        for _ in range(100):
            context.ensure()
        with self.assertRaises(ValueError):
            with context.active():
                raise ValueError("synthetic scope exit")
        self.assertEqual(captured, context.save())
        self.assertEqual(captured, context.get_from_contextvar())
        self.assertEqual(self.marker.get(), 41)
        helper.clearContext()
        self.assertFalse(context.save())
        self.assertFalse(context.get_from_contextvar())
        self.assertEqual(captured.use_count(), 1)
