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

# distutils: language=c++

from cython.operator cimport dereference as deref
from cpython.buffer cimport PyBUF_STRIDES
from folly.iobuf cimport from_python_buffer
from folly.iobuf cimport const_uchar, createChain, from_unique_ptr, IOBuf, wrapBuffer, WritableIOBuf, writable_from_unique_ptr
from cython.view cimport memoryview
from cpython.bytearray cimport PyByteArray_AS_STRING

from cpython cimport Py_buffer
from cpython.buffer cimport (
    PyBUF_FORMAT,
    PyBUF_ND,
    PyBUF_RECORDS,
    PyBUF_WRITABLE,
    PyBuffer_FillInfo,
    PyBuffer_Release,
    PyObject_GetBuffer,
)
from cpython.bytes cimport PyBytes_AS_STRING
from libcpp.memory cimport unique_ptr
from libcpp.utility cimport move
from folly.iobuf cimport cIOBuf
from builtins import memoryview as py_memoryview

def get_empty_chain():
    return from_unique_ptr(createChain(1024, 128))

def get_empty_writable_chain():
    return writable_from_unique_ptr(createChain(1024, 128))

def make_chain(data):
    cdef IOBuf head = data.pop(0)
    # Make a new chain
    head = from_unique_ptr(head.c_clone())
    cdef IOBuf tbuf
    cdef IOBuf last = head
    for tbuf in data:
        last._this.insertAfterThisOne(tbuf.c_clone())
        last = last.next
    return head

def make_writable_chain(data):
    cdef WritableIOBuf head = data.pop(0)
    # Make a new chain
    head = writable_from_unique_ptr(head.c_clone())
    cdef WritableIOBuf tbuf
    cdef WritableIOBuf last = head
    for tbuf in data:
        last._this.insertAfterThisOne(tbuf.c_clone())
        last = last.next
    return head

def to_uppercase_string(iobuf: object) -> str:
    return to_uppercase_string_cpp(iobuf).decode("utf-8")

def to_uppercase_string_heap(iobuf: object) -> str:
    return to_uppercase_string_cpp_heap(iobuf).decode("utf-8")

def wrap_and_delayed_free(mv: py_memoryview, free_delay_ms: int):
    cdef memoryview view = memoryview(mv, PyBUF_C_CONTIGUOUS)
    wrap_and_delayed_free_cpp(
        <PyObject*>mv,
        view.view.buf,
        view.view.len,
        free_delay_ms)


# Two nodes that each claim 2**62 bytes over one small real buffer, so coalescing
# the chain asks folly for 2**63 bytes and `IOBuf::create` throws before copying.
_oversized_backing = b"oversized"


def make_oversized_chain():
    cdef const_uchar* buf = <const_uchar*>PyBytes_AS_STRING(_oversized_backing)
    cdef unique_ptr[cIOBuf] head = move(wrapBuffer(buf, <unsigned long long>1 << 62))
    deref(head).appendToChain(move(wrapBuffer(buf, <unsigned long long>1 << 62)))
    return writable_from_unique_ptr(move(head))


def iobuf_from_strided_view(object mv):
    """Calls `from_python_buffer` with a non-contiguous view, as a cimporter can.

    Returns False when it refused (an empty pointer), True when it built an IOBuf.
    """
    cdef memoryview view = memoryview(mv, PyBUF_STRIDES)
    cdef unique_ptr[cIOBuf] buf = move(from_python_buffer(view))
    return buf.get() is not NULL


cdef class SuboffsetBuffer:
    """Exporter that publishes a `suboffsets` array, as PIL-style exporters do."""
    cdef bytearray _data
    cdef Py_ssize_t _shape[1]
    cdef Py_ssize_t _strides[1]
    cdef Py_ssize_t _suboffsets[1]

    def __cinit__(self, bytearray data not None):
        self._data = data

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        self._shape[0] = len(self._data)
        self._strides[0] = 1
        self._suboffsets[0] = -1
        buffer.buf = PyByteArray_AS_STRING(self._data)
        buffer.obj = self
        buffer.len = len(self._data)
        buffer.itemsize = 1
        buffer.readonly = 0
        buffer.ndim = 1
        buffer.format = NULL
        buffer.shape = self._shape
        buffer.strides = self._strides
        buffer.suboffsets = self._suboffsets
        buffer.internal = NULL

    def __releasebuffer__(self, Py_buffer *buffer):
        pass


cdef class FortranOrderBuffer:
    """Exporter of 16 bytes as a 4x4 Fortran-order array: F-contiguous, not C-contiguous."""
    cdef bytearray _data
    cdef Py_ssize_t _shape[2]
    cdef Py_ssize_t _strides[2]

    def __cinit__(self, bytearray data not None):
        if len(data) != 16:
            raise ValueError("FortranOrderBuffer needs exactly 16 bytes")
        self._data = data

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        self._shape[0] = 4
        self._shape[1] = 4
        # The first index moves fastest.
        self._strides[0] = 1
        self._strides[1] = 4
        buffer.buf = PyByteArray_AS_STRING(self._data)
        buffer.obj = self
        buffer.len = 16
        buffer.itemsize = 1
        buffer.readonly = 0
        buffer.ndim = 2
        buffer.format = NULL
        buffer.shape = self._shape
        buffer.strides = self._strides
        buffer.suboffsets = NULL
        buffer.internal = NULL

cdef class FlagIgnoringReadOnlyBuffer:
    """Read-only exporter that ignores PyBUF_WRITABLE instead of refusing it."""
    cdef bytes _data

    def __cinit__(self, bytes data not None):
        self._data = data

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        PyBuffer_FillInfo(
            buffer, self, PyBytes_AS_STRING(self._data), len(self._data), 1, flags & ~PyBUF_WRITABLE
        )

    def __releasebuffer__(self, Py_buffer *buffer):
        pass


cdef class RequestHonoringBuffer:
    """Exports writable memory only when PyBUF_WRITABLE is requested, as the protocol expects."""
    cdef bytearray _data

    def __cinit__(self, bytearray data not None):
        self._data = data

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        cdef bint readonly = 0 if (flags & PyBUF_WRITABLE) else 1
        PyBuffer_FillInfo(buffer, self, PyByteArray_AS_STRING(self._data), len(self._data), readonly, flags)

    def __releasebuffer__(self, Py_buffer *buffer):
        pass


# Request flags a C consumer can combine, for tests that drive `__getbuffer__`.
BUFFER_FLAGS = {
    "WRITABLE": PyBUF_WRITABLE,
    "ND": PyBUF_ND,
    "STRIDES": PyBUF_STRIDES,
    "FORMAT": PyBUF_FORMAT,
    "RECORDS": PyBUF_RECORDS,
}


def get_buffer_with_flags(object obj, int flags):
    """Requests a buffer from `obj` with exactly `flags`, as a C consumer does, then releases it."""
    cdef Py_buffer view
    PyObject_GetBuffer(obj, &view, flags)
    PyBuffer_Release(&view)
