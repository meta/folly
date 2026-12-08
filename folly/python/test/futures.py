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
from sys import platform

# pyre-fixme[21]: Could not find name `simplebridge` in `folly.python.test`.
from folly.python.test import simplebridge


def _errors_without_event_loop(fn, *args):
    # A joined thread, unlike asyncio.to_thread, has dropped every reference
    # to the arguments by the time the caller resumes.
    errors = []

    def target():
        try:
            fn(*args)
        except Exception as ex:
            errors.append(type(ex))

    thread = threading.Thread(target=target)
    thread.start()
    thread.join()
    return errors


class Futures(unittest.IsolatedAsyncioTestCase):
    async def test_bridge(self):
        val = 1337
        res = await simplebridge.get_value_x5(val)
        self.assertEqual(val * 5, res)

    async def test_bridge_without_event_loop(self):
        fut = concurrent.futures.Future()
        with self.assertRaises(RuntimeError):
            await asyncio.to_thread(simplebridge.get_value_x5_into, fut, 1337)
        self.assertFalse(fut.done())

    async def test_bridge_with_null_executor(self):
        fut = concurrent.futures.Future()
        refcount = sys.getrefcount(fut)
        with self.assertRaises(RuntimeError):
            simplebridge.get_value_x5_null_executor_into(fut, 1337)
        self.assertFalse(fut.done())
        self.assertEqual(sys.getrefcount(fut), refcount)

    async def test_bridge_semifuture(self):
        val = 1337
        res = await simplebridge.get_value_x5_semifuture(val)
        self.assertEqual(val * 5, res)

    async def test_bridge_semifuture_without_event_loop(self):
        fut = concurrent.futures.Future()
        refcount = sys.getrefcount(fut)
        self.assertEqual(
            _errors_without_event_loop(
                simplebridge.get_value_x5_semifuture_into, fut, 1337
            ),
            [RuntimeError],
        )
        self.assertEqual(sys.getrefcount(fut), refcount)

    async def test_bridges_raise_instead_of_terminating(self):
        # An invalid future or a null executor makes each declaration throw
        # in C++; without `except +` the process terminates.
        for bridge, args in (
            (simplebridge.get_empty_future_into, ()),
            (simplebridge.get_empty_future_with_executor_into, ()),
            (simplebridge.get_value_x5_semifuture_null_executor_into, (1337,)),
        ):
            with self.subTest(bridge=bridge.__name__):
                fut = concurrent.futures.Future()
                refcount = sys.getrefcount(fut)
                with self.assertRaises(RuntimeError):
                    bridge(fut, *args)
                self.assertFalse(fut.done())
                self.assertEqual(sys.getrefcount(fut), refcount)

    async def test_bridge_exception(self):
        with self.assertRaises(ValueError, msg="0 is not allowed"):
            await simplebridge.get_value_x5(0)

    # Folly fibers are not supported on Windows, so this test only exists
    # on other platforms instead of skipping there.
    if not platform.startswith("win"):

        async def test_bridge_fibers(self):
            val = 1337
            res = await simplebridge.get_value_x5_fibers(val)
            self.assertEqual(val * 5, res)

        async def test_bridge_fibers_without_event_loop(self):
            fut = concurrent.futures.Future()
            with self.assertRaises(RuntimeError):
                await asyncio.to_thread(
                    simplebridge.get_value_x5_fibers_into, fut, 1337
                )
            self.assertFalse(fut.done())

        async def test_bridge_fibers_with_closed_event_loop(self):
            def bridge_twice_on_closed_loop(fut):
                loop = asyncio.new_event_loop()
                asyncio.set_event_loop(loop)
                loop.close()
                try:
                    simplebridge.get_value_x5_fibers_into(fut, 1337)
                except RuntimeError:
                    # The first call must not leave a manager cached for the loop.
                    simplebridge.get_value_x5_fibers_into(fut, 1337)

            fut = concurrent.futures.Future()
            self.assertEqual(
                _errors_without_event_loop(bridge_twice_on_closed_loop, fut),
                [RuntimeError],
            )
            self.assertFalse(fut.done())
