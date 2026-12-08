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

from libcpp.memory cimport unique_ptr

from folly.executor cimport set_executor_for_loop, get_executor, get_running_executor_drive, cAsyncioExecutor, AsyncioExecutor, ProactorExecutor
from folly.executor import loop_to_q


cdef extern from "folly/python/test/test_set_executor.h" namespace "folly::python::test":
   cdef cppclass cDeleter "folly::python::test::TestAsyncioExecutor::Deleter":
      pass

   cdef cppclass cTestAsyncioExecutor "folly::python::test::TestAsyncioExecutor"(cAsyncioExecutor):
      pass

   cdef unique_ptr[cTestAsyncioExecutor, cDeleter] makeTestAsyncioExecutor()
   cdef void addPlainCallback(cAsyncioExecutor*, int*)


def test_set_custom_executor(test):
   loop = asyncio.new_event_loop()
   try:
      asyncio.set_event_loop(loop)
      executor = makeTestAsyncioExecutor()
      test.assertEqual(set_executor_for_loop(loop, executor.get()), 0)
      test.assertTrue(get_executor() == executor.get())
   finally:
      loop.close()


def test_cannot_override_existing_loop(test):
   loop = asyncio.new_event_loop()
   try:
      asyncio.set_event_loop(loop)
      # Creates a default executor
      executor = get_executor()
      test.assertEqual(set_executor_for_loop(loop, executor), -1)
   finally:
      loop.close()


def test_clear_existing_loop(test):
   loop = asyncio.new_event_loop()
   try:
      asyncio.set_event_loop(loop)
      # Creates a default executor
      executor = get_executor()
      test.assertEqual(set_executor_for_loop(loop, NULL), 0)
      # This would return -1 if an executor were set
      # (see test_cannot_override_existing_loop)
      test.assertEqual(set_executor_for_loop(loop, executor), 0)
   finally:
      loop.close()


cdef int _plain_callback_runs = 0


def plain_callback_runs_at_dealloc(test, lookups):
   """Looks the loop's executor up once per (running, driveBeforeDealloc)
   pair while the loop runs, queues a plain callback after it stops, and
   returns how often that callback ran once the loop was collected."""
   loop = asyncio.new_event_loop()

   async def look_up():
      return [<size_t>get_running_executor_drive(running, drive) for running, drive in lookups]

   addresses = loop.run_until_complete(look_up())
   test.assertEqual(len(set(addresses)), 1)
   global _plain_callback_runs
   _plain_callback_runs = 0
   addPlainCallback(<cAsyncioExecutor*><size_t>addresses[0], &_plain_callback_runs)
   loop.close()
   del loop
   gc.collect()
   return _plain_callback_runs


def draining_lookups_keep_custom_executor(test):
   """A custom executor installed for the loop must come back unchanged from
   draining lookups, which only adjust folly's own executor type."""
   loop = asyncio.new_event_loop()
   executor = makeTestAsyncioExecutor()
   expected = <size_t><cAsyncioExecutor*>executor.get()
   try:
      test.assertEqual(set_executor_for_loop(loop, executor.get()), 0)

      async def look_up():
         return [<size_t>get_running_executor_drive(True, True) for _ in range(64)]

      test.assertEqual(loop.run_until_complete(look_up()), [expected] * 64)
   finally:
      set_executor_for_loop(loop, NULL)
      loop.close()


def draining_lookups_keep_proactor_executor(test):
   """The Windows executor type, built here on Linux (its constructor only
   stores the IOCP handle), must also come back unchanged from draining
   lookups."""
   loop = asyncio.new_event_loop()
   executor = ProactorExecutor(0)
   expected = <size_t>(<AsyncioExecutor>executor)._executor
   loop_to_q[loop] = executor
   try:

      async def look_up():
         return [<size_t>get_running_executor_drive(True, True) for _ in range(64)]

      test.assertEqual(loop.run_until_complete(look_up()), [expected] * 64)
   finally:
      del loop_to_q[loop]
      loop.close()
