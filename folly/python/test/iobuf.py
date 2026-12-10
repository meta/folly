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

import array
import ctypes
import io
import pickle
import struct
import unittest
import weakref
from typing import Callable

from folly.build_mode import folly_is_asan_build, folly_is_debug_build
from folly.iobuf import copy_from_buffer, IOBuf, WritableIOBuf
from folly.python.test.iobuf_helper import (
    BUFFER_FLAGS,
    FlagIgnoringReadOnlyBuffer,
    FortranOrderBuffer,
    get_buffer_with_flags,
    get_empty_chain,
    get_empty_writable_chain,
    iobuf_from_strided_view,
    make_chain,
    make_oversized_chain,
    RequestHonoringBuffer,
    SuboffsetBuffer,
    to_uppercase_string,
    to_uppercase_string_heap,
    wrap_and_delayed_free,
)


class IOBufTests(unittest.TestCase):
    def test_empty_chain(self) -> None:
        ebuf = get_empty_chain()
        self.assertFalse(ebuf)
        self.assertTrue(ebuf.is_chained)
        self.assertEqual(len(ebuf), 0)
        self.assertEqual(ebuf.chain_size(), 0)
        self.assertEqual(ebuf.chain_count(), 8)
        self.assertEqual(b"".join(ebuf), b"")
        self.assertEqual(ebuf.chain_bytes(), b"")
        self.assertEqual(b"", bytes(ebuf))

    def test_chain(self) -> None:
        control = [b"facebook\x00", b"", bytes(range(256)), b"cython"]
        chain = make_chain([IOBuf(x) for x in control])
        self.assertTrue(chain.is_chained)
        self.assertTrue(chain)
        self.assertEqual(bytes(chain), control[0])
        self.assertEqual(len(chain), len(control[0]))
        self.assertEqual(chain.chain_size(), sum(len(x) for x in control))
        self.assertEqual(chain.chain_count(), len(control))
        # pyre-fixme[6]: For 1st argument expected `Buffer` but got `Optional[IOBuf]`.
        self.assertEqual(memoryview(chain.next), control[1])
        self.assertEqual(b"".join(chain), b"".join(control))
        self.assertEqual(chain.chain_bytes(), b"".join(control))

    def test_cyclic_chain(self) -> None:
        control = [b"aaa", b"aaaa"]
        chain = make_chain([IOBuf(x) for x in control])
        self.assertTrue(chain.is_chained)
        self.assertTrue(chain)
        self.assertEqual(bytes(chain), control[0])
        self.assertEqual(len(chain), len(control[0]))
        self.assertEqual(chain.chain_size(), sum(len(x) for x in control))
        self.assertEqual(chain.chain_count(), len(control))
        # pyre-fixme[6]: For 1st argument expected `Buffer` but got `Optional[IOBuf]`.
        self.assertEqual(memoryview(chain.next), control[1])
        self.assertEqual(b"".join(chain), b"".join(control))
        self.assertEqual(chain.chain_bytes(), b"".join(control))

    def test_hash(self) -> None:
        x = b"omg"
        y = b"wtf"
        xb = IOBuf(x)
        yb = IOBuf(y)
        hash(xb)
        self.assertNotEqual(hash(xb), hash(yb))
        self.assertEqual(hash(xb), hash(IOBuf(x)))

    def test_empty(self) -> None:
        x = b""
        xb = IOBuf(x)
        self.assertEqual(memoryview(xb), x)
        self.assertEqual(bytes(xb), x)
        self.assertFalse(xb)
        self.assertEqual(len(xb), len(x))

    def test_iter(self) -> None:
        x = b"testtest"
        xb = IOBuf(x)
        self.assertEqual(b"".join(iter(xb)), x)

    def test_bytes(self) -> None:
        x = b"omg\x00wtfbbq"
        xb = IOBuf(x)
        self.assertEqual(bytes(xb), x)
        self.assertEqual(xb.chain_bytes(), x)

    def test_cmp(self) -> None:
        x = IOBuf(b"abc")
        y = IOBuf(b"def")
        z = IOBuf(b"abc")
        self.assertEqual(x, z)
        self.assertNotEqual(x, y)
        self.assertLess(x, y)
        self.assertLessEqual(x, y)
        self.assertLessEqual(x, z)
        self.assertGreater(y, x)
        self.assertGreaterEqual(y, x)

    def test_typed(self) -> None:
        # pyre-fixme[6]: Expected `Union[IOBuf, bytearray, bytes, memoryview]` for
        #  1st param but got `array[int]`.
        x = IOBuf(array.array("l", [1, 2, 3, 4, 5]))
        self.assertEqual(x.chain_size(), 5 * struct.calcsize("l"))

    def test_unshaped(self) -> None:
        x = IOBuf(memoryview(b"a").cast("B", shape=[]))
        self.assertEqual(x.chain_size(), 1)

    def test_multidimensional(self) -> None:
        x = IOBuf(memoryview(b"abcdef").cast("B", shape=[3, 2]))
        self.assertEqual(x.chain_size(), 6)

    def test_conversion_from_python_to_cpp(self) -> None:
        iobuf = make_chain(
            [
                IOBuf(memoryview(b"abc")),
                IOBuf(memoryview(b"def")),
                IOBuf(memoryview(b"ghi")),
            ]
        )
        self.assertEqual(to_uppercase_string(iobuf), "ABCDEFGHI")
        self.assertEqual(to_uppercase_string_heap(iobuf), "ABCDEFGHI")

    def test_conversion_from_python_to_cpp_with_wrong_type(self) -> None:
        not_an_iobuf = [1, 2, 3]
        with self.assertRaises(TypeError):
            to_uppercase_string(not_an_iobuf)
        with self.assertRaises(TypeError):
            to_uppercase_string_heap(not_an_iobuf)

    def test_writable_buffer_request_rejected(self) -> None:
        class SubIOBuf(IOBuf):
            pass

        data = bytes(bytearray(b"hello world"))
        for cls in (IOBuf, SubIOBuf):
            with self.assertRaisesRegex(TypeError, "read-write bytes-like object"):
                io.BytesIO(b"XXXXX").readinto(cls(data))
        with self.assertRaises(BufferError):
            WritableIOBuf(IOBuf(data))
        # A C consumer can combine the write request with any other flag.
        flags = BUFFER_FLAGS
        writable = flags["WRITABLE"]
        requests = {
            "WRITABLE": writable,
            "WRITABLE|ND": writable | flags["ND"],
            "WRITABLE|STRIDES": writable | flags["STRIDES"],
            "WRITABLE|FORMAT": writable | flags["FORMAT"],
            "RECORDS": flags["RECORDS"],
        }
        for name, request in requests.items():
            with self.assertRaises(BufferError, msg=name):
                get_buffer_with_flags(IOBuf(data), request)
        get_buffer_with_flags(IOBuf(data), flags["ND"])
        self.assertEqual(data, b"hello world")
        self.assertEqual(io.BytesIO(b"XXXXX").readinto(WritableIOBuf(bytearray(5))), 5)

    def test_buffer_read_fail(self) -> None:
        finish = bytearray(b"1234567890123456")
        xb = IOBuf(finish)
        buf = memoryview(xb)

        try:
            self.assertEqual(bytes(buf[17]), None)
            self.fail("Expected exception for reading out of bounds")
        except IndexError as e:
            self.assertEqual(
                str(e),
                "index out of bounds on dimension 1",
            )

    def test_delayed_free_in_cpp(self) -> None:
        """
        Delays "giving back" the reference to memory view to Python, so that
        folly::IOBuf free function is executed after this test is done.
        What happens is that https://fburl.com/code/t38bo0vg is running on a
        C++ thread while Python interpreter is shutting down.
        I suspect that it causes https://fburl.com/code/zip8hjif check to succed,
        so that every thread thinks that it's holding GIL.
        """
        data = b"1234567890"
        wrap_and_delayed_free(mv=memoryview(data), free_delay_ms=1000)

    def test_non_contiguous_view_refused(self) -> None:
        # A cimporter can pass its own view; every strided one must be refused.
        every_other = memoryview(bytearray(b"0123456789abcdef"))[::2]
        self.assertFalse(every_other.contiguous)
        self.assertFalse(iobuf_from_strided_view(every_other))
        # CPython calls any buffer that publishes a `suboffsets` array
        # non-contiguous, even one whose entries are all -1 (no indirection).
        self.assertFalse(iobuf_from_strided_view(SuboffsetBuffer(bytearray(b"0123"))))
        self.assertTrue(iobuf_from_strided_view(memoryview(bytearray(b"0123"))))
        # A Fortran-order array is one contiguous block, so it is accepted.
        fortran = FortranOrderBuffer(bytearray(b"0123456789abcdef"))
        self.assertFalse(memoryview(fortran).c_contiguous)
        self.assertTrue(iobuf_from_strided_view(fortran))

    def test_ctypes_buffer(self) -> None:
        one_d = (ctypes.c_char * 16).from_buffer_copy(b"0123456789abcdef")
        two_d = (ctypes.c_char * 4 * 4).from_buffer_copy(b"0123456789abcdef")
        for cls in (IOBuf, WritableIOBuf):
            for data in (one_d, two_d):
                self.assertEqual(bytes(cls(data)), b"0123456789abcdef")

    def test_uninitialized_wrapper_raises(self) -> None:
        # A wrapper made by `__new__` points at no buffer: every access that
        # would dereference it must raise instead of crashing.
        other = IOBuf(b"x")
        common: dict[str, Callable[[IOBuf], object]] = {
            "clone": lambda b: b.clone(),
            "cloneCoalesced": lambda b: b.cloneCoalesced(),
            "next": lambda b: b.next,
            "prev": lambda b: b.prev,
            "is_chained": lambda b: b.is_chained,
            "chain_size": lambda b: b.chain_size(),
            "chain_count": lambda b: b.chain_count(),
            "bytes": bytes,
            "bool": bool,
            "len": len,
            "memoryview": memoryview,
            "iter": lambda b: next(iter(b)),
            "hash": hash,
            # The C API other extensions use to take a copy of the chain.
            "iobuf_from_python_iobuf": to_uppercase_string,
            "iobuf_ptr_from_python_iobuf": to_uppercase_string_heap,
        }
        writable: dict[str, Callable[[WritableIOBuf], object]] = {
            "append": lambda b: b.append(1),
            "prepend": lambda b: b.prepend(1),
            "trim_start": lambda b: b.trim_start(1),
            "trim_end": lambda b: b.trim_end(1),
            "append_to_chain": lambda b: b.append_to_chain(
                WritableIOBuf(bytearray(b"x"))
            ),
            "coalesce": lambda b: b.coalesce(),
            "length": lambda b: b.length(),
            "capacity": lambda b: b.capacity(),
        }
        cases: list[
            tuple[str, Callable[[], IOBuf], dict[str, Callable[..., object]]]
        ] = [
            ("IOBuf.__new__", lambda: IOBuf.__new__(IOBuf), common),
            (
                "WritableIOBuf.__new__",
                lambda: WritableIOBuf.__new__(WritableIOBuf),
                {**common, **writable},
            ),
        ]
        for wrapper, make, operations in cases:
            for name, operation in operations.items():
                expected = (
                    "^Cannot coalesce an IOBuf that does not own its chain$"
                    if name == "coalesce"
                    else "^IOBuf is not initialized$"
                )
                with self.assertRaisesRegex(
                    RuntimeError, expected, msg=f"{wrapper}: {name}"
                ):
                    operation(make())
        # These already handle a wrapper with no buffer, and keep doing so.
        for make in (
            lambda: IOBuf.__new__(IOBuf),
            lambda: WritableIOBuf.__new__(WritableIOBuf),
        ):
            with self.assertRaisesRegex(ValueError, "^Cannot convert a null IOBuf$"):
                make().chain_bytes()
            self.assertIsInstance(make() == other, bool)
            self.assertIsInstance(other == make(), bool)
            self.assertIsInstance(make() < other, bool)


class CopyFromBufferTests(unittest.TestCase):
    @unittest.skipIf(
        folly_is_debug_build or folly_is_asan_build,
        "debug and ASan allocators abort on the oversized allocation first",
    )
    def test_allocation_failure_raises(self) -> None:
        base = ctypes.c_char()
        # Claims 2**62 bytes at a real address; only the length is ever used.
        huge = (ctypes.c_char * (1 << 62)).from_address(ctypes.addressof(base))
        with self.assertRaises(MemoryError):
            copy_from_buffer(huge)

    def test_copies_whole_typed_buffer(self) -> None:
        data = array.array("i", [1, 2, 3])
        self.assertEqual(bytes(copy_from_buffer(data)), data.tobytes())
        self.assertEqual(bytes(copy_from_buffer(memoryview(data))), data.tobytes())
        nbytes = data.itemsize * len(data)
        self.assertEqual(bytes(copy_from_buffer(data, nbytes)), data.tobytes())

    def test_copies_whole_multidimensional_buffer(self) -> None:
        data = memoryview(bytearray(b"abcdef")).cast("B", [2, 3])
        self.assertEqual(bytes(copy_from_buffer(data)), b"abcdef")

    def test_length_within_buffer(self) -> None:
        self.assertEqual(bytes(copy_from_buffer(b"abcdef", 3)), b"abc")
        self.assertEqual(bytes(copy_from_buffer(b"abcdef", 6)), b"abcdef")
        self.assertEqual(bytes(copy_from_buffer(b"abcdef", 0)), b"")

    def test_length_beyond_buffer(self) -> None:
        with self.assertRaises(ValueError):
            copy_from_buffer(bytearray(b"abc"), 4096)
        with self.assertRaises(ValueError):
            copy_from_buffer(b"abc", -1)


class WritableIOBufTests(unittest.TestCase):
    def test_bytes_writable(self) -> None:
        x = bytearray(b"omgwtfbbq")
        xb = WritableIOBuf(x)
        self.assertEqual(bytes(xb), x)
        self.assertEqual(xb.writable(), True)

    def test_buffer_overwrite(self) -> None:
        start = b"omgwtfbbq"
        finish = b"123456789"
        x = bytearray(start)
        xb = WritableIOBuf(x)
        buf = memoryview(xb)

        self.assertEqual(bytes(buf), start)
        buf[:] = finish
        self.assertEqual(bytes(buf), finish)

        self.assertNotEqual(bytes(buf), start)

    def test_buffer_write_empty(self) -> None:
        start = bytearray(9)
        finish = b"123456789"
        xb = WritableIOBuf(bytearray(9))
        buf = memoryview(xb)

        self.assertEqual(bytes(buf), start)
        buf[:] = finish
        self.assertEqual(bytes(buf), finish)
        self.assertEqual(memoryview(xb), finish)

        self.assertNotEqual(bytes(buf), start)

    def test_buffer_update_in_place(self) -> None:
        x = bytearray(b"123")
        xb = WritableIOBuf(x)
        memoryview(xb)[:] = b"456"
        self.assertEqual(x, b"456")  # xb wrapped x, so by mutating xb we mutated x

    def test_read_only_buffer_rejected(self) -> None:
        data = bytes(bytearray(b"hello"))
        # The last source ignores PyBUF_WRITABLE and exports read-only memory anyway.
        sources = (
            memoryview(data),
            pickle.PickleBuffer(data),
            FlagIgnoringReadOnlyBuffer(data),
        )
        for source in sources:
            with self.assertRaises(BufferError):
                WritableIOBuf(source)
        self.assertEqual(data, b"hello")

        # A source that exports writable memory when asked is still accepted.
        honoring = RequestHonoringBuffer(bytearray(b"hello"))
        memoryview(WritableIOBuf(honoring))[0] = ord("J")
        self.assertEqual(bytes(memoryview(IOBuf(honoring))), b"Jello")

    def test_buffer_write_out_of_bounds(self) -> None:
        start = bytearray(9)
        finish = b"1234567890"
        xb = WritableIOBuf(bytearray(9))
        buf = memoryview(xb)

        self.assertEqual(bytes(buf), start)
        try:
            buf[:] = finish
            self.fail("Expected exception for writing out of bounds")
        except ValueError as e:
            self.assertEqual(
                str(e),
                "memoryview assignment: lvalue and rvalue have different structures",
            )
        self.assertEqual(bytes(buf), start)

    def test_buffer_read_out_of_bounds(self) -> None:
        start = bytearray(b"1234567890")
        xb = WritableIOBuf(start)
        buf = memoryview(xb)

        self.assertEqual(bytes(buf), start)
        try:
            self.assertEqual(bytes(buf[10]), None)
            self.fail("Expected exception for reading out of bounds")
        except IndexError as e:
            self.assertEqual(
                str(e),
                "index out of bounds on dimension 1",
            )

    def test_buffer_write_empty_pieces(self) -> None:
        start = bytearray(9)
        builder = bytearray(9)
        piece_1 = b"123"
        piece_2 = b"456"
        piece_3 = b"789"
        xb = WritableIOBuf(start)

        buf = memoryview(xb)
        buf[0:3] = piece_1
        for i in range(3):
            builder[i] = piece_1[i]
        self.assertEqual(bytes(buf), builder)

        buf = memoryview(xb)
        buf[3:6] = piece_2
        for i in range(3):
            builder[i + 3] = piece_2[i]
        self.assertEqual(bytes(buf), builder)

        buf = memoryview(xb)
        buf[6:9] = piece_3
        for i in range(3):
            builder[i + 6] = piece_3[i]
        self.assertEqual(bytes(buf), builder)

    def test_empty_writable_chain(self) -> None:
        ebuf = get_empty_writable_chain()
        self.assertFalse(ebuf)
        self.assertTrue(ebuf.is_chained)
        self.assertEqual(len(ebuf), 0)
        self.assertEqual(ebuf.chain_size(), 0)
        self.assertEqual(ebuf.chain_count(), 8)
        self.assertEqual(b"".join(ebuf), b"")
        self.assertEqual(b"", bytes(ebuf))

    def test_appendable_writable_chain(self) -> None:
        x = bytearray(b"omgwtfbbq")
        xb = WritableIOBuf(x)
        self.assertFalse(xb.is_chained)

        y = bytearray(b"wtfbbqomg")
        yb = WritableIOBuf(y)
        xb.append_to_chain(yb)

        self.assertTrue(xb.is_chained)
        self.assertEqual(len(xb), 9)
        self.assertEqual(xb.chain_size(), 18)
        self.assertEqual(xb.chain_count(), 2)
        self.assertEqual(b"".join(xb), b"".join([x, y]))

    def test_appendable_writable_chain_overwrite(self) -> None:
        start = bytearray(9)
        x = bytearray(b"omgwtfbbq")
        for i in range(9):
            start[i] = x[i]

        xb = WritableIOBuf(x)
        self.assertFalse(xb.is_chained)

        y = bytearray(b"wtfbbqomg")
        yb = WritableIOBuf(y)
        xb.append_to_chain(yb)

        finish = b"123456789"
        buf = memoryview(xb)
        buf[:] = finish

        self.assertTrue(xb.is_chained)
        self.assertEqual(len(xb), 9)
        self.assertEqual(xb.chain_size(), 18)
        self.assertEqual(xb.chain_count(), 2)
        self.assertEqual(b"".join(xb), b"".join([x, y]))
        self.assertEqual(bytes(buf), x)

        self.assertNotEqual(b"".join(xb), b"".join([start, y]))

    def test_appendable_writable_chain_appended_buffer(self) -> None:
        x = bytearray(b"omgwtfbbq")
        y = bytearray(b"wtfbbqomg")
        xb = WritableIOBuf(x)
        yb = WritableIOBuf(y)
        xb.append_to_chain(yb)

        # A temporary receiver: a bad tie on rejection would then drop xb.
        with self.assertRaises(ValueError):
            WritableIOBuf(bytearray(b"z")).append_to_chain(yb)
        with self.assertRaises(ValueError):
            xb.append_to_chain(WritableIOBuf.__new__(WritableIOBuf))
        with self.assertRaises(TypeError):
            xb.append_to_chain(None)  # pyrefly: ignore[bad-argument-type]

        head = weakref.ref(xb)
        del xb
        owner = head()
        self.assertIsNotNone(owner)
        self.assertEqual(yb.chain_bytes(), y + x)

        # After the lifetime check: a bad tie here makes owner keep itself alive.
        zb = WritableIOBuf(bytearray(b"bbqomgwtf"))
        yb.append_to_chain(zb)
        with self.assertRaises(ValueError):
            zb.append_to_chain(owner)

    def test_append_to_chain_refuses_own_chain(self) -> None:
        a = WritableIOBuf(bytearray(b"a"))
        with self.assertRaises(ValueError):
            a.append_to_chain(a)

        a.append_to_chain(WritableIOBuf(bytearray(b"b")))
        view = a.next
        assert view is not None
        tied = WritableIOBuf(bytearray(b"d"))
        a.append_to_chain(tied)
        # Both recorded `a` as their owner; `a` then joins `b`'s chain, and `b`
        # joins `c`'s, so reaching the real owner takes more than one step.
        b = WritableIOBuf(bytearray(b"c"))
        b.append_to_chain(a)
        c = WritableIOBuf(bytearray(b"e"))
        c.append_to_chain(b)
        for stale in (view, tied, a, b):
            with self.assertRaises(ValueError):
                stale.append_to_chain(c)
        self.assertEqual(c.chain_bytes(), b"ecabd")

    def test_appendable_writable_chain_coalesce(self) -> None:
        x = bytearray(b"omgwtfbbq")
        xb = WritableIOBuf(x)
        self.assertFalse(xb.is_chained)

        y = bytearray(b"wtfbbqomg")
        xb.append_to_chain(WritableIOBuf(y))

        xb.coalesce()
        self.assertFalse(xb.is_chained)
        self.assertEqual(len(xb), 18)
        self.assertEqual(xb.chain_size(), 18)
        self.assertEqual(xb.chain_count(), 1)

        buf = memoryview(xb)
        self.assertEqual(bytes(buf), b"".join([x, y]))

    def test_appendable_writable_chain_coalesce_exception(self) -> None:
        x = bytearray(b"omgwtfbbq")
        xb = WritableIOBuf(x)
        self.assertFalse(xb.is_chained)

        y = bytearray(b"wtfbbqomg")
        xb.append_to_chain(WritableIOBuf(y))
        alias = xb

        with self.assertRaisesRegex(
            RuntimeError, "Cannot coalesce IOBuf with more than one reference"
        ):
            xb.coalesce()
        self.assertIs(alias, xb)
        self.assertTrue(xb.is_chained)
        self.assertEqual(b"".join(xb), x + y)

        del alias
        xb.coalesce()
        self.assertFalse(xb.is_chained)
        self.assertEqual(bytes(xb), x + y)

    def test_coalesce_with_exported_buffer(self) -> None:
        x = bytearray(b"abc")
        y = bytearray(b"def")
        xb = WritableIOBuf(x)
        xb.append_to_chain(WritableIOBuf(y))
        view = memoryview(xb)

        with self.assertRaisesRegex(
            RuntimeError, "Cannot coalesce IOBuf with more than one reference"
        ):
            xb.coalesce()
        self.assertTrue(xb.is_chained)
        self.assertEqual(bytes(view), x)
        self.assertEqual(b"".join(xb), x + y)

        view.release()
        xb.coalesce()
        self.assertFalse(xb.is_chained)
        self.assertEqual(bytes(xb), x + y)

    def test_coalesce_chain_view(self) -> None:
        x = bytearray(b"abc")
        y = bytearray(b"def")
        xb = WritableIOBuf(x)
        xb.append_to_chain(WritableIOBuf(y))
        tail = xb.next
        assert tail is not None

        with self.assertRaisesRegex(RuntimeError, "does not own its chain"):
            tail.coalesce()
        self.assertEqual(xb.chain_count(), 2)
        self.assertEqual(xb.chain_bytes(), x + y)
        with self.assertRaisesRegex(RuntimeError, "does not own its chain"):
            WritableIOBuf.__new__(WritableIOBuf).coalesce()

    def test_buffer_creation_with_size_write(self) -> None:
        finish = bytearray(b"123456789012345")
        xb = WritableIOBuf.create_unitialized(17)
        buf = memoryview(xb)

        self.assertEqual(len(xb), 0)
        self.assertEqual(len(buf), 0)
        self.assertEqual(bytes(buf), b"")
        self.assertEqual(xb.length(), 0)
        xb.append(15)
        buf = memoryview(xb)
        self.assertNotEqual(bytes(buf), b"")
        buf[0:15] = finish
        self.assertEqual(len(xb), 15)
        self.assertEqual(len(memoryview(xb)), 15)
        self.assertEqual(memoryview(xb), finish)
        self.assertEqual(buf, finish)
        self.assertEqual(xb.length(), 15)
        self.assertEqual(bytes(xb), b"123456789012345")

    def test_buffer_creation_with_size_write_fail(self) -> None:
        finish = bytearray(b"12345678901234567")
        xb = WritableIOBuf.create_unitialized(16)
        xb.append(16)
        buf = memoryview(xb)

        self.assertEqual(xb.capacity(), 16)
        try:
            buf[:] = finish
            self.fail("Expected exception for writing out of bounds")
        except ValueError as e:
            self.assertEqual(
                str(e),
                "memoryview assignment: lvalue and rvalue have different structures",
            )

    def test_buffer_creation_with_size_read_fail(self) -> None:
        finish = bytearray(b"1234567890123456")
        xb = WritableIOBuf.create_unitialized(16)
        xb.append(16)
        buf = memoryview(xb)

        buf[:] = finish
        try:
            self.assertEqual(bytes(buf[17]), None)
            self.fail("Expected exception for reading out of bounds")
        except IndexError as e:
            self.assertEqual(
                str(e),
                "index out of bounds on dimension 1",
            )

    def test_buffer_creation_with_size_append(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(16)
        self.assertEqual(xb.length(), 16)

    def test_buffer_creation_with_negative_size(self) -> None:
        with self.assertRaises(ValueError):
            WritableIOBuf.create_unitialized(-1)

    def test_buffer_creation_with_zero_size(self) -> None:
        # Zero is the boundary of the negative-size check, and a valid size.
        self.assertEqual(len(WritableIOBuf.create_unitialized(0)), 0)

    @unittest.skipIf(
        folly_is_debug_build or folly_is_asan_build,
        "debug and ASan allocators abort on the oversized allocation first",
    )
    def test_buffer_creation_with_size_too_large(self) -> None:
        with self.assertRaises(MemoryError):
            WritableIOBuf.create_unitialized(1 << 62)

    @unittest.skipIf(
        folly_is_debug_build or folly_is_asan_build,
        "debug and ASan allocators abort on the oversized allocation first",
    )
    def test_coalesce_too_large_raises(self) -> None:
        # Coalescing would need 2**63 bytes, which `IOBuf::create` refuses.
        with self.assertRaises(MemoryError):
            make_oversized_chain().coalesce()
        with self.assertRaises(MemoryError):
            make_oversized_chain().cloneCoalesced()

    def test_buffer_creation_with_size_append_fail(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        try:
            xb.append(17)
            self.fail("Expected exception for appending more than capacity")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot append more than capacity")

    def test_buffer_creation_with_size_append_fail_negative(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        try:
            xb.append(-1)
            self.fail("Expected exception for negative amount")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot append, amount must be positive")

    def test_buffer_creation_with_size_multiple_append(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(15)
        xb.append(1)
        self.assertEqual(xb.length(), 16)

    def test_buffer_creation_with_size_multiple_append_fail(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(16)
        try:
            xb.append(1)
            self.fail("Expected exception for appending more than capacity")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot append more than capacity")

    def test_buffer_creation_with_size_trim_start(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(5)
        self.assertEqual(xb.length(), 0)

    def test_buffer_creation_with_size_write_trim_start(self) -> None:
        finish = bytearray(b"1234567890123456")
        xb = WritableIOBuf.create_unitialized(16)
        xb.append(16)
        buf = memoryview(xb)

        buf[0:16] = finish
        self.assertEqual(memoryview(xb), finish)
        self.assertEqual(buf, finish)
        self.assertEqual(xb.length(), 16)
        self.assertEqual(bytes(xb), b"1234567890123456")
        xb.trim_start(6)
        self.assertEqual(bytes(xb), b"7890123456")
        self.assertEqual(xb.length(), 10)
        xb.trim_start(6)
        self.assertEqual(bytes(xb), b"3456")
        self.assertEqual(xb.length(), 4)

    def test_buffer_creation_with_size_trim_start_fail(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        try:
            xb.trim_start(6)
            self.fail("Expected exception for trimming more than length")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim more than length")

    def test_buffer_creation_with_size_trim_start_multiple(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(4)
        xb.trim_start(1)
        self.assertEqual(xb.length(), 0)

    def test_buffer_creation_with_size_trim_start_fail_multiple(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(5)
        try:
            xb.trim_start(1)
            self.fail("Expected exception for trimming more than length")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim more than length")

    def test_buffer_creation_with_size_trim_start_fail_negative(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)

        try:
            xb.trim_start(-1)
            self.fail("Expected exception for negative amount")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim start, amount must be positive")

    def test_buffer_creation_with_size_trim_end(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_end(5)
        self.assertEqual(xb.length(), 0)

    def test_buffer_creation_with_size_write_trim_end(self) -> None:
        finish = bytearray(b"1234567890123456")
        xb = WritableIOBuf.create_unitialized(16)
        xb.append(16)
        buf = memoryview(xb)

        buf[0:16] = finish
        self.assertEqual(memoryview(xb), finish)
        self.assertEqual(buf, finish)
        self.assertEqual(xb.length(), 16)
        self.assertEqual(bytes(xb), b"1234567890123456")
        xb.trim_end(6)
        self.assertEqual(bytes(xb), b"1234567890")
        self.assertEqual(xb.length(), 10)
        xb.trim_end(6)
        self.assertEqual(bytes(xb), b"1234")
        self.assertEqual(xb.length(), 4)

    def test_buffer_creation_with_size_trim_end_fail(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        try:
            xb.trim_end(6)
            self.fail("Expected exception for trimming more than length")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim more than length")

    def test_buffer_creation_with_size_trim_end_multiple(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_end(4)
        xb.trim_end(1)
        self.assertEqual(xb.length(), 0)

    def test_buffer_creation_with_size_trim_end_fail_multiple(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_end(5)
        try:
            xb.trim_end(1)
            self.fail("Expected exception for trimming more than length")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim more than length")

    def test_buffer_creation_with_size_trim_end_fail_negative(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)

        try:
            xb.trim_end(-1)
            self.fail("Expected exception for negative amount")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot trim end, amount must be positive")

    def test_buffer_creation_with_size_prepend(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(5)
        self.assertEqual(xb.length(), 0)
        xb.prepend(5)
        self.assertEqual(xb.length(), 5)

    def test_buffer_creation_with_size_write_prepend(self) -> None:
        finish = bytearray(b"1234567890123456")
        xb = WritableIOBuf.create_unitialized(16)
        xb.append(16)
        buf = memoryview(xb)

        buf[0:16] = finish
        self.assertEqual(memoryview(xb), finish)
        self.assertEqual(buf, finish)
        self.assertEqual(xb.length(), 16)
        self.assertEqual(bytes(xb), b"1234567890123456")
        xb.trim_start(6)
        self.assertEqual(bytes(xb), b"7890123456")
        self.assertEqual(xb.length(), 10)
        xb.prepend(6)
        self.assertEqual(bytes(xb), b"1234567890123456")
        self.assertEqual(xb.length(), 16)

    def test_buffer_creation_with_size_prepend_fail(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(5)
        self.assertEqual(xb.length(), 0)
        try:
            xb.prepend(6)
            self.fail("Expected exception for prepending more than headroom")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot prepend more than headroom")

    def test_buffer_creation_with_size_prepend_fail_multiple(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)
        xb.append(5)
        self.assertEqual(xb.length(), 5)
        xb.trim_start(5)
        self.assertEqual(xb.length(), 0)
        xb.prepend(5)
        try:
            xb.prepend(1)
            self.fail("Expected exception for prepending more than headroom")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot prepend more than headroom")

    def test_buffer_creation_with_size_prepend_fail_negative(self) -> None:
        xb = WritableIOBuf.create_unitialized(16)
        self.assertEqual(xb.length(), 0)
        self.assertEqual(xb.capacity(), 16)

        try:
            xb.prepend(-1)
            self.fail("Expected exception for negative amount")
        except ValueError as e:
            self.assertEqual(str(e), "Cannot prepend, amount must be positive")


class WritableIOBufSafetyTests(unittest.TestCase):
    def test_read_only_buffer_is_rejected(self) -> None:
        # Only bytes used to be refused, so every other read-only buffer was
        # handed back out as writable memory.
        for buf in (memoryview(b"abc"), memoryview(bytearray(b"abc"))[::2]):
            with self.assertRaises((BufferError, ValueError, TypeError)):
                WritableIOBuf(buf)

    def test_clone_does_not_share_the_buffer(self) -> None:
        original = WritableIOBuf(bytearray(b"abc"))
        copy = original.clone()
        memoryview(copy)[0] = ord("z")
        self.assertEqual(bytes(original), b"abc")
        self.assertEqual(bytes(copy), b"zbc")

    def test_create_unitialized_rejects_a_negative_size(self) -> None:
        with self.assertRaises(ValueError):
            WritableIOBuf.create_unitialized(-1)
