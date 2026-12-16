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

import sys
from builtins import memoryview as py_memoryview
from folly.executor cimport cAsyncioExecutor, get_running_executor
from cpython cimport Py_buffer
from cpython.buffer cimport PyBUF_WRITABLE, PyBuffer_IsContiguous
from cpython.bytes cimport PyBytes_AS_STRING, PyBytes_FromStringAndSize
from weakref import WeakValueDictionary
from cpython.object cimport Py_LT, Py_LE, Py_EQ, Py_NE, Py_GT, Py_GE
from cython.operator cimport dereference as deref
from libc.string cimport memcpy

__cache = WeakValueDictionary()
__all__ = ['IOBuf']


cdef extern from "Python.h":
    Py_ssize_t PY_SSIZE_T_MAX


cdef extern from "folly/python/iobuf_ext.h" namespace "folly::python":
    unique_ptr[cIOBuf] iobuf_from_asyncio_memoryview(cAsyncioExecutor*, PyObject*, void*, uint64_t)


cdef bytes iobuf_chain_to_bytes(cIOBuf* head):
    if head == NULL:
        raise ValueError("Cannot convert a null IOBuf")

    cdef uint64_t chain_length = head.computeChainDataLength()
    if chain_length > <uint64_t>PY_SSIZE_T_MAX:
        raise OverflowError("IOBuf chain is too large for Python bytes")

    cdef bytes result = PyBytes_FromStringAndSize(
        NULL,
        <Py_ssize_t>chain_length,
    )
    cdef char* destination = PyBytes_AS_STRING(result)
    cdef cIOBuf* current = head
    cdef Py_ssize_t offset = 0
    cdef uint64_t segment_length

    while True:
        segment_length = current.length()
        if segment_length != 0:
            memcpy(destination + offset, current.data(), segment_length)
            offset += segment_length
        current = current.next()
        if current == head:
            break

    return result


cdef unique_ptr[cIOBuf] create_new_iobuf(ssize_t capacity) except *:
    """Create a new IOBuf with the given capacity"""
    return move(create_iobuf(capacity))

cdef unique_ptr[cIOBuf] from_python_buffer(memoryview view):
    """Take a python object that supports buffer protocol"""
    if not PyBuffer_IsContiguous(&view.view, b'A'):
        raise ValueError("View must be contiguous")
    return move(
        iobuf_from_asyncio_memoryview(
            get_running_executor(True),
            <PyObject*>view,
            view.view.buf,
            view.view.len,
        )
    )

def copy_from_buffer(data, length=None):
    """Create an IOBuf that OWNS a copy of the data (no Python object pinning).

    Unlike IOBuf(buffer) which shares memory via Py_INCREF (and pins the
    Python buffer until the IOBuf is destroyed), this copies data into
    IOBuf-managed memory. Use when the IOBuf may outlive the Python buffer
    (e.g., thrift transport retains the IOBuf after serialization).

    Args:
        data: buffer-protocol object (bytes, bytearray, memoryview)
        length: number of leading bytes to copy, at most the buffer's size in
            bytes. If None, copies the whole buffer.
    """
    # Convert Python memoryview to bytes (Cython can't wrap a Python memoryview
    # in a typed memoryview due to __cinit__ signature mismatch)
    if isinstance(data, memoryview):
        data = bytes(data)
    cdef memoryview view = memoryview(data, PyBUF_C_CONTIGUOUS)
    cdef Py_ssize_t nbytes = view.view.len if length is None else length
    if nbytes < 0 or nbytes > view.view.len:
        raise ValueError(f"length must be between 0 and {view.view.len}, got {nbytes}")
    return from_unique_ptr(move(
        iobuf_copy_from_buffer(view.view.buf, nbytes)
    ))

cdef inline cIOBuf* _ptr(IOBuf buf) except NULL:
    # `_this` is NULL for a wrapper made by `__new__`, which Python code
    # can reach.
    if buf._this == NULL:
        raise RuntimeError("IOBuf is not initialized")
    return buf._this

cdef IOBuf from_unique_ptr(unique_ptr[cIOBuf] ciobuf):
    inst = <IOBuf>IOBuf.__new__(IOBuf)
    inst._ours = move(ciobuf)
    inst._parent = None
    inst._this = inst._ours.get()
    __cache[(<unsigned long>inst._this, id(inst))] = inst
    return inst

cdef api object python_iobuf_from_ptr(unique_ptr[cIOBuf] iobuf):
    return from_unique_ptr(move(iobuf))

cdef WritableIOBuf writable_from_unique_ptr(unique_ptr[cIOBuf] ciobuf):
    inst = <WritableIOBuf>WritableIOBuf.__new__(WritableIOBuf)
    inst._ours = move(ciobuf)
    inst._parent = None
    inst._this = inst._ours.get()
    __cache[(<unsigned long>inst._this, id(inst))] = inst
    return inst

cdef api object python_writable_iobuf_from_ptr(unique_ptr[cIOBuf] iobuf):
    return writable_from_unique_ptr(move(iobuf))

cdef cIOBuf from_python_iobuf(object obj) except *:
    return deref(_ptr(<IOBuf?>obj).clone())

cdef cIOBuf* ptr_from_python_iobuf(object obj) except NULL:
    return _ptr(<IOBuf?>obj).clone().release()


cdef class IOBuf:
    """
    Python wrapper for folly::IOBuf, providing efficient zero-copy buffer management.

    IOBuf is designed for high-performance network programming and data processing,
    allowing multiple IOBuf objects to share the same underlying memory buffer with
    reference counting. IOBuf objects can be chained together to represent
    non-contiguous data efficiently.

    Key Features:
        - Zero-copy buffer sharing with reference counting
        - Support for buffer chaining to represent fragmented data
        - Compatible with Python's buffer protocol (memoryview, bytes, bytearray)
        - Read-only buffer exports (use WritableIOBuf for mutable operations)

    Usage:
        Create from bytes:
            >>> buf = IOBuf(b"hello world")
            >>> len(buf)
            11

        Access as bytes:
            >>> bytes(buf)
            b'hello world'

        Use with memoryview:
            >>> mv = memoryview(buf)
            >>> bytes(mv)
            b'hello world'

        Chain multiple buffers:
            >>> buf1 = IOBuf(b"hello")
            >>> buf2 = IOBuf(b" world")
            >>> chain = make_chain([buf1, buf2])
            >>> chain.chain_bytes()
            b'hello world'
            >>> chain.chain_size()
            11

    Hashing:
        IOBuf caches the hash of the whole chain. Once you hash it, don't change
        the chain's bytes or length for the rest of its lifetime, even through
        a writable memoryview, the original buffer, or C++ code. IOBuf doesn't
        enforce this, and a read-only view doesn't prevent writes through aliases.
        If you need to keep changing the buffer, use chain_bytes() as the key.

    Thread Safety:
        IOBuf objects are not thread-safe. Multiple threads should not access
        the same IOBuf instance concurrently without external synchronization.
        The underlying buffer's reference count is atomic, but IOBuf chain
        operations require external locking when used across threads.

    See Also:
        - WritableIOBuf: Mutable variant for buffer modification
        - C++ documentation: https://fburl.com/fbcref_iobuf
    """
    def __init__(self, buffer not None):
        cdef memoryview view = memoryview(buffer, PyBUF_C_CONTIGUOUS)
        self._ours = move(from_python_buffer(view))
        self._this = self._ours.get()
        self._parent = None
        self._hash = None
        __cache[(<unsigned long>self._this, id(self))] = self

    def __dealloc__(self):
        self._ours.reset()

    @staticmethod
    cdef IOBuf create(cIOBuf* this, object parent):
        key = (<unsigned long>this, id(parent))
        cdef IOBuf inst = __cache.get(key)
        if inst is None:
            inst = <IOBuf>IOBuf.__new__(IOBuf)
            inst._this = this
            inst._parent = parent
            __cache[key] = inst
        return inst

    cdef void cleanup(self):
        self._ours.reset()

    cdef unique_ptr[cIOBuf] c_clone(self) noexcept:
        return move(self._this.clone())

    def clone(self):
        """ Clone the iobuf chain """
        return from_unique_ptr(_ptr(self).clone())

    def cloneCoalesced(self):
        """ Clone the iobuf chain """
        return from_unique_ptr(move(_ptr(self).cloneCoalesced()))

    @property
    def next(self):
        cdef cIOBuf* this = _ptr(self)
        _next = this.next()
        if _next == this:
            return None

        return IOBuf.create(_next, self if self._parent is None else self._parent)

    @property
    def prev(self):
        cdef cIOBuf* this = _ptr(self)
        _prev = this.prev()
        if _prev == this:
            return None

        return IOBuf.create(_prev, self if self._parent is None else self._parent)

    @property
    def is_chained(self):
        return _ptr(self).isChained()

    def chain_size(self):
        return _ptr(self).computeChainDataLength()

    def chain_count(self):
        return _ptr(self).countChainElements()

    def chain_bytes(self):
        return iobuf_chain_to_bytes(self._this)

    def __bytes__(self):
        cdef cIOBuf* this = _ptr(self)
        return <bytes>this.data()[:this.length()]

    def __bool__(self):
        return not _ptr(self).empty()

    def __copy__(self):
        return self

    def __deepcopy__(self, memo):
        return self

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        if flags & PyBUF_WRITABLE:
            raise BufferError("IOBuf is read-only; use WritableIOBuf for a writable buffer")
        cdef cIOBuf* this = _ptr(self)
        self.shape[0] = this.length()
        self.strides[0] = 1

        buffer.buf = <void *>this.data()
        buffer.format = NULL
        buffer.internal = NULL
        buffer.itemsize = 1
        buffer.len = self.shape[0]
        buffer.ndim = 1
        buffer.obj = self
        buffer.readonly = 1
        buffer.shape = self.shape
        buffer.strides = self.strides
        buffer.suboffsets = NULL

    def writable(self):
        return False

    def __releasebuffer__(self, Py_buffer *buffer):
        # Read-only means we need no logic here
        pass

    def __len__(self):
        return _ptr(self).length()

    def __iter__(self):
        "Iterates through the chain of buffers returning a memory view for each"
        yield py_memoryview(self)
        next = self.next
        while next is not None and next is not self:
            yield py_memoryview(next)
            next = next.next

    def __hash__(self):
        if not self._hash:
            self._hash = hash(b''.join(self))
        return self._hash

    def __richcmp__(self, other, op):
        cdef int cop = op
        if not (isinstance(self, IOBuf) and isinstance(other, IOBuf)):
            if cop == Py_EQ:  # different types are never equal
                return False
            elif cop == Py_NE:  # different types are always notequal
                return True
            else:
                return NotImplemented

        cdef cIOBuf* othis = (<IOBuf>other)._this
        if cop == Py_EQ:
            return check_iobuf_equal(self._this, othis)
        elif cop == Py_NE:
            return not(check_iobuf_equal(self._this, othis))
        elif cop == Py_LT:
            return check_iobuf_less(self._this, othis)
        elif cop == Py_LE:
            return not(check_iobuf_less(othis, self._this))
        elif cop == Py_GT:
            return check_iobuf_less(othis, self._this)
        elif cop == Py_GE:
            return not(check_iobuf_less(self._this, othis))
        else:
            return NotImplemented

cdef class WritableIOBuf(IOBuf):
    """IOBuf with writable buffer views.

    Once hashed, keep the chain's bytes and length unchanged for its lifetime,
    including through views or other aliases.
    """

    @staticmethod
    def create_unitialized(ssize_t size):
        if size < 0:
            raise ValueError("Cannot create an IOBuf, size must be positive")
        return writable_from_unique_ptr(create_new_iobuf(size))

    def __init__(self, buffer not None):
        # We don't support bytes here, because the python expectations
        # are that bytes are immutable.
        if isinstance(buffer, bytes):
            raise ValueError("Buffer must not be of type bytes.")

        cdef memoryview view = memoryview(buffer, PyBUF_C_CONTIGUOUS | PyBUF_WRITABLE)
        # Some exporters ignore PyBUF_WRITABLE and hand back read-only memory anyway.
        if view.view.readonly:
            raise BufferError("WritableIOBuf needs a writable buffer")
        self._ours = from_python_buffer(view)

        self._this = self._ours.get()
        self._parent = None
        self._hash = None
        __cache[(<unsigned long>self._this, id(self))] = self

    def __getbuffer__(self, Py_buffer *buffer, int flags):
        cdef cIOBuf* this = _ptr(self)
        self.shape[0] = this.length()
        self.strides[0] = 1

        buffer.buf = <void *>this.data()
        buffer.format = NULL
        buffer.internal = NULL
        buffer.itemsize = 1
        buffer.len = this.length()
        buffer.ndim = 1
        buffer.obj = self
        buffer.readonly = 0
        buffer.shape = self.shape
        buffer.strides = self.strides
        buffer.suboffsets = NULL

    def __copy__(self):
        return self.clone()

    def __deepcopy__(self, memo):
        return self.clone()

    def writable(self):
        return True

    def append(self, ssize_t amount):
        if amount < 0:
            raise ValueError("Cannot append, amount must be positive")

        cdef cIOBuf* this = _ptr(self)
        if amount > this.tailroom():
            raise ValueError("Cannot append more than capacity")

        this.append(amount)

    def prepend(self, ssize_t amount):
        if amount < 0:
            raise ValueError("Cannot prepend, amount must be positive")

        cdef cIOBuf* this = _ptr(self)
        if amount > this.headroom():
            raise ValueError("Cannot prepend more than headroom")

        this.prepend(amount)

    def trim_start(self, ssize_t amount):
        if amount < 0:
            raise ValueError("Cannot trim start, amount must be positive")

        cdef cIOBuf* this = _ptr(self)
        if amount > this.length():
            raise ValueError("Cannot trim more than length")

        this.trimStart(amount)

    def trim_end(self, ssize_t amount):
        if amount < 0:
            raise ValueError("Cannot trim end, amount must be positive")

        cdef cIOBuf* this = _ptr(self)
        if amount > this.length():
            raise ValueError("Cannot trim more than length")

        this.trimEnd(amount)

    def append_to_chain(self, WritableIOBuf other not None):
        cdef cIOBuf* this = _ptr(self)
        # Walk to the root: the owner a view recorded may since have been appended elsewhere.
        cdef IOBuf owner = self
        while owner._parent is not None:
            owner = <IOBuf>owner._parent
        if not other._ours:
            raise ValueError("Cannot append an IOBuf that does not own its chain")
        if other is owner:
            raise ValueError("Cannot append an IOBuf chain to itself")
        # other keeps pointing at its node, which the chain now owns.
        other._parent = owner
        this.appendToChain(move(other._ours))

    def coalesce(self):
        if not self._ours:
            raise RuntimeError("Cannot coalesce an IOBuf that does not own its chain")
        single = 1 if sys.version_info >= (3, 14) else 2
        if sys.getrefcount(self) > single:
            raise RuntimeError("Cannot coalesce IOBuf with more than one reference")
        _ptr(self).coalesce()

    def length(self):
        return _ptr(self).length()

    def capacity(self):
        return _ptr(self).capacity()

    @staticmethod
    cdef WritableIOBuf create(cIOBuf* this, object parent):
        key = (<unsigned long>this, id(parent))
        cdef WritableIOBuf inst = __cache.get(key)
        if inst is None:
            inst = <WritableIOBuf>WritableIOBuf.__new__(WritableIOBuf)
            inst._this = this
            inst._parent = parent
            __cache[key] = inst
        return inst

    def clone(self):
        """ Clone the iobuf chain """
        # A clone shares the buffer with this one. Both sides are writable,
        # so each needs its own copy of the data.
        cdef unique_ptr[cIOBuf] cloned = _ptr(self).clone()
        cloned.get().unshare()
        return writable_from_unique_ptr(move(cloned))

    @property
    def next(self):
        cdef cIOBuf* this = _ptr(self)
        _next = this.next()
        if _next == this:
            return None

        return WritableIOBuf.create(_next, self if self._parent is None else self._parent)

    @property
    def prev(self):
        cdef cIOBuf* this = _ptr(self)
        _prev = this.prev()
        if _prev == this:
            return None

        return WritableIOBuf.create(_prev, self if self._parent is None else self._parent)
