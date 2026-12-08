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

import ctypes
import sys
import unittest

from folly.build_mode import folly_is_asan_build


class BuildModeTests(unittest.TestCase):
    @unittest.skipIf(
        sys.platform == "win32",
        "needs dlopen(NULL), which Windows has no equivalent of",
    )
    def test_asan_flag_matches_the_runtime(self) -> None:
        # ASan interposes malloc, so its runtime answers this only in an ASan build.
        asan_linked = hasattr(ctypes.CDLL(None), "__asan_init")
        self.assertEqual(folly_is_asan_build, asan_linked)
