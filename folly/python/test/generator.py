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

# pyre-fixme[21]: Could not find module `folly.python.test.simplegenerator`.
from folly.python.test.simplegenerator import SimpleGenerator


class GeneratorTest(unittest.IsolatedAsyncioTestCase):
    async def test_iter_generator(self) -> None:
        gen = SimpleGenerator("normal")
        expected = 1
        async for v in gen:
            self.assertEqual(v, expected)
            expected += 1
        self.assertEqual(expected, 6)

    async def test_iter_generator_empty(self) -> None:
        gen = SimpleGenerator("empty")
        async for _ in gen:  # noqa: F841
            self.assertFalse(True, "this should never run")
        else:
            self.assertTrue(
                True, "this will be run when generator is empty, as expected"
            )

    async def test_iterator_dropped_while_anext_is_pending(self) -> None:
        # The C++ task outlives __anext__, and once Python drops the iterator
        # nothing but that task keeps the generator alive.
        gen = SimpleGenerator("normal")
        fut = gen.__anext__()
        del gen
        self.assertEqual(await fut, 1)

    async def test_iter_generator_error(self) -> None:
        gen = SimpleGenerator("error")
        async for v in gen:
            self.assertEqual(v, 42)
            break
        with self.assertRaises(RuntimeError):
            async for v in gen:
                pass
