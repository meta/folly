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

from cpython.ref cimport PyObject
from folly cimport cFollyTry
from folly.fiber_manager cimport cFiberManager, cFiberManagerOptions

cdef extern from "folly/python/fibers.h" namespace "folly::python":
    void bridgeFibers "folly::python::bridgeFibers"[T](
        T(*)(),
        void(*)(cFollyTry[T]&&, PyObject*),
        PyObject* pyFuture
    ) except +

cdef extern from "folly/python/fibers.h" namespace "folly::python::fibers_detail":
    # This is what a function ptr looks like in pxd language.
    cdef void assign_func(cFiberManager*(*get_fiber_manager)(const cFiberManagerOptions& opts))
