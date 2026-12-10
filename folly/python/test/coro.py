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

import asyncio
import concurrent.futures
import sys
import threading
import unittest

from folly.python.test import simplebridgecoro


class FuturesTest(unittest.IsolatedAsyncioTestCase):
    async def test_bridge_coro(self) -> None:
        val = 1337
        res = await simplebridgecoro.get_value_x5_coro(val)
        self.assertEqual(val * 5, res)

    async def test_bridge_coro_without_event_loop(self) -> None:
        fut: concurrent.futures.Future[int] = concurrent.futures.Future()
        with self.assertRaises(RuntimeError):
            await asyncio.to_thread(simplebridgecoro.get_value_x5_coro_into, fut, 1337)
        self.assertFalse(fut.done())

    async def test_bridge_coro_refuses_a_cached_closed_loop(self) -> None:
        # The loop's executor is cached while it runs, then the loop is closed
        # while still set.
        errors: list[type[BaseException]] = []
        fut: concurrent.futures.Future[int] = concurrent.futures.Future()

        def bridge_on_cached_closed_loop() -> None:
            loop = asyncio.new_event_loop()
            asyncio.set_event_loop(loop)
            loop.run_until_complete(simplebridgecoro.get_value_x5_coro(1))
            loop.close()
            try:
                simplebridgecoro.get_value_x5_coro_into(fut, 1337)
            except RuntimeError as ex:
                errors.append(type(ex))

        thread = threading.Thread(target=bridge_on_cached_closed_loop)
        thread.start()
        thread.join()
        self.assertEqual(errors, [RuntimeError])
        self.assertFalse(fut.done())

    async def test_bridge_coro_with_null_executor(self) -> None:
        for bridge in (
            simplebridgecoro.get_value_x5_coro_null_executor_into,
            simplebridgecoro.get_value_x5_coro_null_executor_with_cancellation_into,
        ):
            with self.subTest(bridge=bridge.__name__):
                fut: concurrent.futures.Future[int] = concurrent.futures.Future()
                refcount = sys.getrefcount(fut)
                with self.assertRaises(RuntimeError):
                    bridge(fut, 1337)
                self.assertFalse(fut.done())
                self.assertEqual(sys.getrefcount(fut), refcount)

    async def test_cancellation(self) -> None:
        res = await self._return_five_after_cancelled()
        self.assertEqual(5, res)

    async def _return_five_after_cancelled(self) -> int:
        task = asyncio.create_task(simplebridgecoro.return_five_after_cancelled())
        await asyncio.sleep(0.1)
        self.assertFalse(task.done())
        task.cancel()
        return await task

    async def _test_executor_stats(
        self, task_count: int, block_ms: int, time_slice_ms: int, drive_count: int
    ) -> None:
        previous_time_slice_ms = simplebridgecoro.get_drive_time_slice_ms()
        simplebridgecoro.set_drive_time_slice_ms(time_slice_ms)
        self.addCleanup(
            simplebridgecoro.set_drive_time_slice_ms, previous_time_slice_ms
        )
        initial_stats = simplebridgecoro.get_executor_stats()
        # Some compilation mode (libcxx) injects a different executor
        if initial_stats is None:
            return
        initial_count = initial_stats.drive_count

        # Run multiple coroutines
        tasks = []
        expected = []
        for i in range(task_count):
            expected.append(i)
            tasks.append(simplebridgecoro.blocking_task(block_ms, i))
        results = await asyncio.gather(*tasks)
        self.assertEqual(results, expected)

        final_stats = simplebridgecoro.get_executor_stats()
        assert final_stats is not None
        self.assertEqual(final_stats.drive_count, initial_count + drive_count)

    async def test_executor_stats(self) -> None:
        task_count = 4
        # 4 * 1, comfortably less than the explicit test time slice
        block_ms = 1
        time_slice_ms = 100
        # Drive called once
        drive_count = 1
        await self._test_executor_stats(
            task_count, block_ms, time_slice_ms, drive_count
        )

    async def test_executor_stats_timeslice_0(self) -> None:
        task_count = 4
        # Irrelevant, no time slice
        block_ms = 1
        time_slice_ms = 0
        # Drive called twice per task (schedule, process result)
        drive_count = 8
        await self._test_executor_stats(
            task_count, block_ms, time_slice_ms, drive_count
        )

    async def test_executor_stats_blocking(self) -> None:
        task_count = 3
        # More than the explicit 5ms time slice
        block_ms = 6
        time_slice_ms = 5
        # Drive called many times because we time slice
        drive_count = task_count
        await self._test_executor_stats(
            task_count, block_ms, time_slice_ms, drive_count
        )
