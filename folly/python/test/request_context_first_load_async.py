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
import gc
import importlib
import os
import sys
import weakref

import folly.python.test.request_context_helper as helper
from later.unittest import TestCase


class RequestContextFirstLoadAsyncTest(TestCase):
    """Keep one test method: cold-import checks modify process-global state."""

    async def test_task_local_first_load_and_release(self) -> None:
        os.environ.pop("DISABLE_FOLLY_PYTHON_REQUEST_CONTEXT", None)
        helper.setContext()
        if "folly.request_context" in sys.modules:
            self.fail("request-context module was not cold")
        context = importlib.import_module("folly.request_context")
        captured = context.get_from_contextvar()
        self.assertTrue(captured)
        self.assertEqual(captured, context.save())
        for _ in range(25):
            await asyncio.sleep(0)
            self.assertEqual(captured, context.save())
            self.assertEqual(captured, context.get_from_contextvar())
        gate = asyncio.Event()

        async def check_inherited_context(expected: object) -> None:
            await gate.wait()
            for _ in range(25):
                await asyncio.sleep(0)
                self.assertEqual(context.save(), expected)
                self.assertEqual(context.get_from_contextvar(), expected)

        tasks = [asyncio.create_task(check_inherited_context(captured))]
        try:
            helper.clearContext()
            empty = context.save()
            self.assertFalse(empty)
            self.assertFalse(context.get_from_contextvar())
            helper.setContext()
            second = context.get_from_contextvar()
            self.assertTrue(second)
            self.assertNotEqual(captured, second)
            tasks.append(asyncio.create_task(check_inherited_context(second)))
            helper.clearContext()
            tasks.append(asyncio.create_task(check_inherited_context(empty)))
            gate.set()
            await asyncio.gather(*tasks)
        finally:
            gate.set()
            await asyncio.gather(*tasks, return_exceptions=True)
            helper.clearContext()
        task_refs = [weakref.ref(task) for task in tasks]
        tasks.clear()
        await asyncio.sleep(0)
        gc.collect()
        self.assertTrue(all(ref() is None for ref in task_refs))
        self.assertFalse(context.save())
        self.assertFalse(context.get_from_contextvar())
        self.assertEqual((captured.use_count(), second.use_count()), (1, 1))
