# SPDX-License-Identifier: BSD-3-Clause
"""Functional FTC layout and block access for the producer and its consumers."""

import bisect
import ctypes
from dataclasses import dataclass
import hashlib
import io
import json
import os
import struct
from typing import NamedTuple

import numpy as np

MAGIC = b"FSTSPIKE\x02"
BLOCK_LIMIT = 1 << 20
DIRECTORY_LIMIT = 8 * BLOCK_LIMIT
FOOTER = struct.Struct("<8sQQ32s")
SCHEMA = "ftc-atomic-2"
RECORDS = "fst-v8"
HEADER = struct.Struct("<8sIIII6Q")
SPAN = np.dtype([("end", "<u8"), ("code", "<u4"), ("flags", "<u4")])
HOT = np.dtype([("pc", "<u8"), ("address", "<u8"), ("next_pc", "<u8"),
                ("token", "<u4"), ("layout", "<u4"), ("size", "<u2"),
                ("flags", "<u2"), ("op", "<i2"), ("reserved", "<u2")])
SYSCALL = struct.Struct("<16Q")
FSEM_HEADER = struct.Struct("<8s4I3Q2I")
FSEM = struct.Struct("<QIIQQQIHH")
CODE = struct.Struct("<QB15s")
OPERAND_PREFIX = struct.Struct("<I4B")
OPERAND = struct.Struct("<HH4B")
TABLE = struct.Struct("<8s4I3Q")
REQUEST = np.dtype([("ordinal", "<u8"), ("micro_pc", "<u4"), ("attributes", "<u4"),
                    ("flags", "<u8"), ("byte_enable", "<u8"), ("context", "<u4"),
                    ("requestor", "<u4")])
FETCH = struct.Struct("<QQ4BI")
FETCH_PAGE = struct.Struct("<12QH3B3x")


FEATURES = sum(1 << bit for bit in (0, 4, 7, 8, 9, 19, 20, 21, 22, 23))
REG_CLASSES = frozenset(range(8)) | {255}
STRIDES = {0, OPERAND.size, SPAN.itemsize, HOT.itemsize, REQUEST.itemsize}
SUFFIXES = ("", ".requests", ".fsem", ".asmap", ".vmap", ".xlat",
            ".code", ".spans", ".ifetch", ".layouts")


class Operand(NamedTuple):
    original_index: int
    flat_index: int
    original_class: int
    flat_class: int
    temporary: int
    original_flat: int


class OperandLayout(NamedTuple):
    micro_pc: int
    sources: tuple[Operand, ...]
    destinations: tuple[Operand, ...]
    store: int
    zero_idiom: int


def iter_layouts(src, count):
    """Declared slots in decoder order. IDs are local to the core."""
    for index in range(count):
        pc, sources, destinations, store, zero = OPERAND_PREFIX.unpack(src.read(OPERAND_PREFIX.size))
        size = (sources + destinations) * OPERAND.size
        data = src.read(size)
        if len(data) != size or store > 3 or zero > 4:
            raise ValueError(f"invalid operand layout {index}")
        slots = tuple(Operand(*fields) for fields in OPERAND.iter_unpack(data))
        for slot in slots:
            if (slot.original_class not in REG_CLASSES
                    or slot.flat_class not in REG_CLASSES
                    or slot.temporary > 1 or slot.original_flat > 1):
                raise ValueError(f"invalid register in operand layout {index}")
        yield OperandLayout(pc, slots[:sources], slots[sources:], store, zero)
    if src.read(1):
        raise ValueError("trailing data in operand layouts")


@dataclass(frozen=True)
class Block:
    offset: int
    stored: int
    raw: int
    codec: str
    stride: int
    checksum: int | str  # Journal CRC32 of stored bytes or published SHA-256 of raw data

    def __post_init__(self):
        if not (len(MAGIC) <= self.offset and 0 < self.stored <= self.raw <= BLOCK_LIMIT
                and ((self.codec == "raw" and self.stride == 0 and self.stored == self.raw)
                     or (self.codec == "zstd" and self.stride in STRIDES
                         and (not self.stride or self.raw % self.stride == 0)))):
            raise ValueError("invalid FTC block")


class MemberStream(io.RawIOBase):
    def __init__(self, member):
        self.member = member
        self.pos = 0
        self.cached_index = -1
        self.cached = b""

    def readable(self):
        return True

    def seekable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, offset, whence=os.SEEK_SET):
        bases = {os.SEEK_SET: 0, os.SEEK_CUR: self.pos, os.SEEK_END: self.member.length}
        pos = bases[whence] + offset
        if pos < 0:
            raise ValueError("negative container member seek")
        self.pos = pos
        return pos

    def readinto(self, buf):
        if self.pos >= self.member.length or not len(buf):
            return 0
        index = bisect.bisect_right(self.member.starts, self.pos) - 1
        if index != self.cached_index:
            self.cached = self.member.archive.decode(self.member.blocks[index])
            self.cached_index = index
        offset = self.pos - self.member.starts[index]
        size = min(len(buf), len(self.cached) - offset)
        buf[:size] = self.cached[offset:offset + size]
        self.pos += size
        return size


class Member:
    def __init__(self, archive, name, blocks):
        self.archive = archive
        self.name = name
        self.blocks = blocks
        self.starts = []
        self.length = 0
        for block in blocks:
            self.starts.append(self.length)
            self.length += block.raw

    def is_file(self):
        return bool(self.blocks)

    def open(self, mode):
        if mode != "rb" or not self.is_file():
            raise ValueError(f"missing or unreadable container member {self.name}")
        return io.BufferedReader(MemberStream(self))


def zstd_library():
    library = ctypes.CDLL("libzstd.so.1")
    library.ZSTD_decompress.argtypes = (
        ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t)
    library.ZSTD_decompress.restype = ctypes.c_size_t
    return library


def read_block(file, block):
    stored = os.pread(file.fileno(), block.stored, block.offset)
    if len(stored) != block.stored:
        raise ValueError("truncated container data block")
    return stored


def decode_block(stored, block, library):
    raw = stored
    if block.codec == "zstd":
        temp = ctypes.create_string_buffer(block.raw)
        size = library.ZSTD_decompress(temp, block.raw, stored, len(stored))
        if size != block.raw:
            raise ValueError("invalid Zstd data block")
        raw = temp if block.stride else temp.raw
    if block.stride:
        columns = np.frombuffer(raw, dtype=np.uint8).reshape(block.stride, -1)
        return columns.T.tobytes()
    return raw


class Capture:
    """Seekable published members. The caller owns the binary input file."""

    def __init__(self, file):
        self.file = file
        self._library = zstd_library()
        size = os.fstat(file.fileno()).st_size
        if size < len(MAGIC) + FOOTER.size or os.pread(file.fileno(), len(MAGIC), 0) != MAGIC:
            raise ValueError("invalid FTC envelope")
        footer = os.pread(file.fileno(), FOOTER.size, size - FOOTER.size)
        magic, pos, length, digest = FOOTER.unpack(footer)
        if (magic != b"FSTEND02" or not 0 < length <= DIRECTORY_LIMIT
                or pos < len(MAGIC) or pos + length + FOOTER.size != size):
            raise ValueError("invalid FTC footer")
        raw = os.pread(file.fileno(), length, pos)
        if hashlib.sha256(raw).digest() != digest:
            raise ValueError("FTC directory checksum mismatch")
        self.members = {}
        for name, info in json.loads(raw).items():
            blocks = [Block(*entry) for entry in info["blocks"]]
            member = Member(self, name, blocks)
            if (not blocks or member.length != info["bytes"]
                    or any(b.offset + b.stored > pos for b in blocks)):
                raise ValueError(f"invalid FTC member {name}")
            self.members[name] = member

        with self.open("metadata/contract.json") as src:
            self.contract = json.load(src)
        if self.contract.get("schema") != SCHEMA or self.contract.get("records") != RECORDS:
            raise ValueError("unexpected FTC stream contract")
        with self.open("metadata/roi.json") as src:
            self.streams = json.load(src)["streams"]
        if not 1 <= len(self.streams) <= 4:
            raise ValueError("invalid FTC participant count")
        for core, cuts in enumerate(self.streams):
            name = f"tao_trace/cpu{core}.fst"
            if (cuts["core_id"] != core or not 0 <= cuts["roi_begin_record"] <= cuts["records"]
                    or any(name + suffix not in self.members for suffix in SUFFIXES)):
                raise ValueError(f"incomplete FTC stream {core}")

    def layouts(self, core):
        with self.open(f"tao_trace/cpu{core}.fst.layouts") as src:
            count = TABLE.unpack(src.read(TABLE.size))[6]
            return tuple(iter_layouts(src, count))

    def records(self, core, *, roi=True, chunk=16384):
        """Yield (first ordinal, rows) for the common ROI or the full stream."""
        cuts = self.streams[core]
        first = cuts["roi_begin_record"] if roi else 0
        if chunk < 1:
            raise ValueError("positive chunk size required")
        with self.open(f"tao_trace/cpu{core}.fst") as src:
            src.seek(HEADER.size + first * HOT.itemsize)
            while first < cuts["records"]:
                count = min(chunk, cuts["records"] - first)
                yield first, np.frombuffer(src.read(count * HOT.itemsize), HOT, count)
                first += count

    def open(self, name):
        return self.members[name].open("rb")

    def decode(self, block):
        data = decode_block(read_block(self.file, block), block, self._library)
        if hashlib.sha256(data).hexdigest() != block.checksum:
            raise ValueError("FTC block checksum mismatch")
        return data
