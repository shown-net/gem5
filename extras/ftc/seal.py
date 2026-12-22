#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Seal v26 native captures. Block codec adapted from Minesim's online sealer."""

import argparse
import bisect
from collections import defaultdict
import ctypes
from dataclasses import dataclass
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import zlib

from thread_plan import clock_scope, thread_plan

MAGIC = b"FSTSPIKE\x02"
BLOCK_LIMIT = 1 << 20
DIRECTORY_LIMIT = 8 * BLOCK_LIMIT
HEADER = struct.Struct("<8sIIII6Q")
REQUIRED_COMPANIONS = {
    1 << 5: ".deps", 1 << 6: ".mreq", 1 << 7: ".fsem", 1 << 9: ".xlat.gz",
    1 << 11: ".ffe.gz", 1 << 12: ".imap", 1 << 13: ".sreq", 1 << 14: ".uops.gz",
    1 << 15: ".ixlat.gz", 1 << 16: ".core.gz", 1 << 17: ".mmuctl.gz",
    1 << 18: ".archb.gz",
}


@dataclass(frozen=True)
class Block:
    offset: int
    stored: int
    raw: int
    codec: str
    stride: int
    crc: int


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


def decode_block(file, block, library):
    stored = os.pread(file.fileno(), block.stored, block.offset)
    if len(stored) != block.stored:
        raise ValueError("truncated container data block")
    raw = stored
    if block.codec == "zstd":
        temp = ctypes.create_string_buffer(block.raw)
        size = library.ZSTD_decompress(temp, block.raw, stored, len(stored))
        if size != block.raw:
            raise ValueError("invalid Zstd data block")
        raw = temp.raw
    if block.stride:
        rows = len(raw) // block.stride
        restored = bytearray(len(raw))
        for lane in range(block.stride):
            restored[lane::block.stride] = raw[lane * rows:(lane + 1) * rows]
        return restored
    return raw


class OnlinePayload:
    def __init__(self, trace_dir, destination):
        self.trace_dir = Path(trace_dir)
        self.path = self.trace_dir / "capture.pilot.pending"
        self.journal = self.trace_dir / "capture.pilot.journal"
        self.destination = Path(destination)
        self.cores = []
        by_name = defaultdict(list)
        with self.journal.open() as journal:
            if journal.readline().rstrip("\n") != "FASTSIM_FST_CONTAINER_JOURNAL_V1":
                raise ValueError("unknown online container journal")
            for line in journal:
                tokens = line.split()
                if len(tokens) == 2 and tokens[0] == "core":
                    self.cores.append(int(tokens[1]))
                    continue
                if len(tokens) != 8 or tokens[0] != "block":
                    raise ValueError("malformed online container journal entry")
                _, name, position, stored, raw, codec, stride, crc = tokens
                if not re.fullmatch(r"[A-Za-z0-9_.-]+", name) or name in (".", ".."):
                    raise ValueError("invalid online container member name")
                block = Block(int(position), int(stored), int(raw), codec, int(stride), int(crc))
                if not (0 < block.stored <= block.raw <= BLOCK_LIMIT and
                        0 <= block.crc < 1 << 32 and
                        ((codec == "raw" and block.stride == 0 and block.stored == block.raw) or
                         (codec == "zstd" and block.stride in (0, 56, 64) and
                          (not block.stride or block.raw % block.stride == 0)))):
                    raise ValueError("invalid online container block encoding")
                by_name[name].append(block)
        if not self.cores or sorted(self.cores) != list(range(len(self.cores))) or not by_name:
            raise ValueError("online container has unexpected participants or no members")
        position = len(MAGIC)
        for block in sorted((b for items in by_name.values() for b in items),
                            key=lambda b: b.offset):
            if block.offset != position:
                raise ValueError("online container ranges overlap or leave gaps")
            position += block.stored
        self.payload_size = position
        self.members = {name: Member(self, name, blocks) for name, blocks in by_name.items()}
        self._library = zstd_library()
        self.file = self.path.open("r+b")
        try:
            fcntl.flock(self.file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.identity = os.fstat(self.file.fileno())
            if self.file.read(len(MAGIC)) != MAGIC or self.identity.st_size != self.payload_size:
                raise ValueError("invalid online container payload envelope")
        except BaseException:
            self.file.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.file.close()

    def decode(self, block):
        raw = decode_block(self.file, block, self._library)
        if zlib.crc32(raw) != block.crc:
            raise ValueError("online container block checksum mismatch")
        return raw

    def seal(self, manifest, plans):
        catalog = {}
        for name, member in self.members.items():
            digest = hashlib.sha256()
            rows = []
            for block in member.blocks:
                raw = self.decode(block)
                digest.update(raw)
                rows.append([block.offset, block.stored, block.raw, block.codec,
                             block.stride, hashlib.sha256(raw).hexdigest()])
            catalog["tao_trace/" + name] = dict(bytes=member.length, sha256=digest.hexdigest(),
                                                blocks=rows)

        appended = []
        position = self.payload_size
        for name, raw in {"tao_trace/manifest.txt": manifest, **plans}.items():
            if name in catalog or not raw:
                raise ValueError(f"duplicate or empty replay metadata member: {name}")
            rows = []
            for start in range(0, len(raw), BLOCK_LIMIT):
                data = raw[start:start + BLOCK_LIMIT]
                rows.append([position, len(data), len(data), "raw", 0, hashlib.sha256(data).hexdigest()])
                position += len(data)
                appended.append(data)
            catalog[name] = dict(bytes=len(raw), sha256=hashlib.sha256(raw).hexdigest(), blocks=rows)
        directory = json.dumps(catalog, separators=(",", ":"), sort_keys=True).encode()
        if len(directory) > DIRECTORY_LIMIT:
            raise ValueError("online container directory exceeds the FastSim reader limit")
        footer = struct.pack("<8sQQ32s", b"FSTEND02", position, len(directory),
                             hashlib.sha256(directory).digest())
        out = self.file
        out.seek(0, os.SEEK_END)
        if (out.tell() != self.payload_size or
                not os.path.samestat(self.identity, self.path.stat())):
            raise ValueError("online payload changed before publication")
        try:
            for data in appended:
                out.write(data)
            out.write(directory)
            out.write(footer)
            out.flush()
            os.fsync(out.fileno())
            os.link(self.path, self.destination)
        except BaseException:
            if (not self.destination.exists() or
                    not os.path.samestat(self.identity, self.destination.stat())):
                out.truncate(self.payload_size)
            raise
        self.path.unlink()
        self.journal.unlink()
        return dict(container=str(self.destination), bytes=self.destination.stat().st_size,
                    members=len(catalog), format="FTC-v2",
                    input_id=hashlib.sha256("".join(
                        f"{name} {item['bytes']} {item['sha256']}\n"
                        for name, item in sorted(catalog.items())
                    ).encode()).hexdigest())


FEATURES = (1 << 19) | (1 << 8) | (1 << 4) | (1 << 2) | 1 | sum(REQUIRED_COMPANIONS)
COMPANIONS = (*REQUIRED_COMPANIONS.values(), ".asmap", ".vmap")
FLAGS = struct.Struct("<50xH12x")


def macros(source, records):
    count = 0
    while records:
        n = min(records, BLOCK_LIMIT // FLAGS.size)
        data = source.read(n * FLAGS.size)
        if len(data) != n * FLAGS.size:
            raise ValueError("truncated hot records")
        count += sum(1 for flags, in FLAGS.iter_unpack(data)
                     if flags & 1 and (not flags & 1024 or flags & 2048))
        records -= n
    return count


def hardware_entries(stream, semantics, boundary, reference):
    """Count retired hardware-entry pseudo macros omitted by the FTC projection."""
    counts = dict(task=0, other=0, switch=0)
    samples = reference["samples"]
    # An account hook changes scope after its last micro-op.
    hooks = [s["ordinal"] for s in samples[1:-1]]
    previous = -1
    with stream.open("rb") as hot, semantics.open("rb") as facts:
        facts.seek(56)
        while row := facts.read(16):
            ordinal, _, kind = struct.unpack("<QII", row)
            if not previous < ordinal < boundary["records"] or kind not in (1, 3):
                raise ValueError("invalid hardware-entry record")
            previous = ordinal
            if ordinal < boundary["warmup_records"]:
                continue
            hot.seek(HEADER.size + ordinal * FLAGS.size)
            flags, = FLAGS.unpack(hot.read(FLAGS.size))
            if not flags & 1 or not flags & 1024:
                raise ValueError("hardware entry requires a valid micro-op")
            if flags & 2048:
                sample = samples[bisect.bisect_left(hooks, ordinal)]
                counts[clock_scope(sample, reference["tid"])] += 1
    return counts


def validate_stream(archive, name, core, boundary, reference):
    member = archive.members[name]
    warm = boundary["warmup_records"]
    records = boundary["records"]
    with member.open("rb") as hot:
        fields = HEADER.unpack(hot.read(HEADER.size))
        offset, calls, width, abi = fields[7:]
        if (fields[:7] != (b"FSTRC01\0", 7, 72, 64, core, records, FEATURES | (8 if calls else 0))
                or abi != 1 or not 0 < warm < records
                or (offset, width) != ((72 + records * 64, 128) if calls else (0, 0))
                or member.length != 72 + records * 64 + calls * 128):
            raise ValueError(f"invalid native v26 header or slice for {name}")
        prefix = macros(hot, warm)
        # Charge a macro at its final uop. Switch hooks apply after that
        # retirement. Recount at source, without any replay projection.
        counts = dict(task=0, other=0, switch=0)
        start = warm
        samples = reference["samples"]
        for a, b in zip(samples, samples[1:]):
            limit = records if b["kind"] == 10 else b["ordinal"] + 1
            if not start <= limit <= records:
                raise ValueError("invalid task clock ordinal")
            counts[clock_scope(a, reference["tid"])] += macros(hot, limit - start)
            start = limit
        measured = sum(counts.values())
        reference["macros"] = counts
        if "start_anchor_ordinal" in boundary:
            start, end = (boundary[k + "_anchor_ordinal"] for k in ("start", "end"))
            if not 0 <= max(0, warm - 1) <= start < end < records:
                raise ValueError(f"invalid local window on core {core}")
            for key, ordinal in (("start", start), ("end", end)):
                hot.seek(72 + ordinal * 64)
                if int.from_bytes(hot.read(8), "little") != boundary[key + "_pc"]:
                    raise ValueError(f"invalid {key} anchor on core {core}")
    hashes = set()
    for suffix, magic, version, size in ((".sreq", b"FSTSREQ1", 3, 56),
                                         (".mreq", b"FSTMREQ1", 2, 24),
                                         (".fsem", b"FSTRETV1", 2, 16)):
        companion = archive.members[name + suffix]
        with companion.open("rb") as src:
            h = struct.unpack("<8s4I3Q2I", src.read(56))
        if (h[:6] != (magic, version, 56, core, 1, records)
                or h[8:] != (size, 0) or companion.length != 56 + h[6] * size):
            raise ValueError(f"invalid {suffix} on core {core}")
        hashes.add(h[7])
    if len(hashes) != 1:
        raise ValueError(f"native members disagree on stream hash on core {core}")
    reference["hardware_entries"] = hardware_entries(
        member, archive.members[name + ".fsem"], boundary, reference)
    return f"{core} binary-warmup-slice {name} {core} {prefix} {measured} {warm} {records-warm}\n"


def seal(directory, destination):
    with OnlinePayload(directory, destination) as archive:
        cores = sorted(archive.cores)
        names = [f"board.processor.switch{str(c).zfill(len(str(len(cores)-1)))}"
                 ".core.tao_trace.tao_trace.records.micro.fst" for c in cores]
        expected = {name + suffix for name in names for suffix in ("", *COMPANIONS)}
        if expected != archive.members.keys():
            raise ValueError(f"unexpected native streams: {expected ^ archive.members.keys()}")
        # Keep SimObject names private to the online writer.
        archive.members = {f"cpu{core}.fst{suffix}": archive.members[name + suffix]
                           for core, name in enumerate(names) for suffix in ("", *COMPANIONS)}
        names = [f"cpu{core}.fst" for core in cores]
        boundaries = [json.loads((directory / f"boundary-{c}.json").read_text()) for c in cores]
        if ([b["core_id"] for b in boundaries] != cores
                or len({b["source_cpu_id"] for b in boundaries}) != len(cores)
                or any(len({b[key] for b in boundaries}) != 1 for key in
                       ("static_uop_policy_sha256", "capture_start_tick",
                        "common_begin_tick", "common_end_tick"))):
            raise ValueError("capture participants or common cuts disagree")
        first = boundaries[0]
        if not first["capture_start_tick"] <= first["common_begin_tick"] <= first["common_end_tick"]:
            raise ValueError("reversed capture cuts")
        windows = [(b["source_cpu_id"], b["local_start_tick"], b["local_end_tick"])
                   for b in boundaries if "start_anchor_ordinal" in b]
        if windows and (len(windows) != len(cores)
                        or min(w[1] for w in windows) != first["common_begin_tick"]
                        or max(w[2] for w in windows) != first["common_end_tick"]
                        or any(w[1] > w[2] for w in windows)):
            raise ValueError("inconsistent local ROI windows")
        plan, clocks = thread_plan(directory, boundaries, [archive.members[n] for n in names])
        manifest = "".join(validate_stream(archive, names[c], c, boundaries[c], clocks[c])
                           for c in cores).encode("ascii")
        contract = dict(schema="ftc-functional-1", isa="x86-64", records="fst-v7",
                        schedule="thread-state-v1")
        receipt = archive.seal(manifest, {
            "thread-state.plan": plan,
            "metadata/contract.json": json.dumps(contract).encode(),
        })
        return dict(receipt, windows=windows, boundaries=boundaries, task_clock=clocks)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(seal(args.input, args.output)))
