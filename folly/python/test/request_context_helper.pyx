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

from cpython.pylifecycle cimport Py_EndInterpreter, Py_NewInterpreter
from cpython.pystate cimport PyThreadState, PyThreadState_Get, PyThreadState_Swap
from folly.request_context cimport RequestContext
from libcpp.memory cimport make_shared, shared_ptr
from libcpp.utility cimport move

import sys

cdef extern from "folly/io/async/Request.h" namespace "folly" nogil:
    cdef cppclass NoGILRequestContext "folly::RequestContext":
        @staticmethod
        shared_ptr[NoGILRequestContext] setContext(shared_ptr[NoGILRequestContext])

cdef extern from "folly/python/test/RequestContextTestHelpers.h":
    Py_ssize_t cSetContextInSubinterpreter "folly::python::test::setContextInSubinterpreter"()
    int cSetContextInInterpreterReusingOwnerAddress "folly::python::test::setContextInInterpreterReusingOwnerAddress"(
        const char* importOwner, Py_ssize_t* ownerSet, Py_ssize_t* laterSet
    )

def setContext():
    cdef shared_ptr[RequestContext] ptr = make_shared[RequestContext]()
    RequestContext.setContext(move(ptr))

def setContextWithoutGIL():
    with nogil:
        NoGILRequestContext.setContext(make_shared[NoGILRequestContext]())

def createAndEndSubinterpreter():
    cdef PyThreadState* main = PyThreadState_Get()
    cdef PyThreadState* sub = Py_NewInterpreter()
    if sub is NULL:
        raise RuntimeError("subinterpreters unavailable")
    Py_EndInterpreter(sub)
    PyThreadState_Swap(main)

def setContextInSubinterpreter():
    cdef Py_ssize_t set = cSetContextInSubinterpreter()
    if set < 0:
        raise RuntimeError("subinterpreter unavailable")
    return set


# A subinterpreter gets none of the binary's import setup: neither its path
# entries nor, where extensions are linked into the binary, their finder.
_IMPORT_OWNER = """\
import sys
sys.path[:0] = {path!r}
try:
    import static_extension_finder
except ImportError:
    pass
else:
    if static_extension_finder.StaticExtensionFinder not in sys.meta_path:
        static_extension_finder._initialize()
import folly.request_context
"""

def setContextInInterpreterReusingOwnerAddress():
    cdef Py_ssize_t owner_set = -1
    cdef Py_ssize_t later_set = -1
    script = _IMPORT_OWNER.format(path=sys.path).encode()
    cdef int reused = cSetContextInInterpreterReusingOwnerAddress(script, &owner_set, &later_set)
    if reused < 0:
        raise RuntimeError("could not create a subinterpreter or import folly.request_context in it")
    return owner_set, later_set if reused else None


def clearContext():
    RequestContext.setContext(shared_ptr[RequestContext]())
