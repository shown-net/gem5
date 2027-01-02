#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Seal functional FTC streams. Block codec adapted from Minesim's online sealer."""

import argparse
from collections import defaultdict
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import zlib

import numpy as np

from atomic_ftc import (
    BLOCK_LIMIT, CODE, DIRECTORY_LIMIT, FETCH, FETCH_PAGE, FOOTER, HEADER, HOT,
    FEATURES, FSEM, FSEM_HEADER, MAGIC, OPERAND_PREFIX, RECORDS, REQUEST, SCHEMA,
    SPAN, SUFFIXES, SYSCALL, TABLE, Block, Member, decode_block, iter_layouts,
    read_block, zstd_library,
)


class OnlinePayload:
    def __init__(self, trace_dir, destination):
        self.trace_dir = Path(trace_dir)
        self.path = self.trace_dir / "capture.pending"
        self.journal = self.trace_dir / "capture.journal"
        self.destination = Path(destination)
        self.cores = []
        by_name = defaultdict(list)
        with self.journal.open() as journal:
            if journal.readline().rstrip("\n") != "ATOMIC_FTC_JOURNAL_V2":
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
                if not 0 <= block.checksum < 1 << 32:
                    raise ValueError("invalid container block CRC32")
                by_name[name].append(block)
        if not 1 <= len(self.cores) <= 4 or sorted(self.cores) != list(range(len(self.cores))):
            raise ValueError("online container has unexpected participants or no members")
        position = len(MAGIC)
        for block in sorted((b for items in by_name.values() for b in items),
                            key=lambda b: b.offset):
            if block.offset != position:
                raise ValueError("online container ranges overlap or leave gaps")
            position += block.stored
        self.payload_size = position
        self.members = {name: Member(self, name, blocks) for name, blocks in by_name.items()}
        self.catalog = {}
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
        stored = read_block(self.file, block)
        if zlib.crc32(stored) != block.checksum:
            raise ValueError("online container block checksum mismatch")
        return decode_block(stored, block, self._library)

    def index_member(self, name, inspect=None):
        member = self.members[name]
        digest = hashlib.sha256()
        rows = []
        for start, block in zip(member.starts, member.blocks):
            raw = self.decode(block)
            if inspect:
                inspect(start, raw)
            digest.update(raw)
            rows.append([block.offset, block.stored, block.raw, block.codec,
                         block.stride, hashlib.sha256(raw).hexdigest()])
        self.catalog["tao_trace/" + name] = dict(
            bytes=member.length, sha256=digest.hexdigest(), blocks=rows)

    def seal(self, manifest, plans):
        catalog = self.catalog
        for name in self.members:
            if "tao_trace/" + name not in catalog:
                self.index_member(name)
        appended = []
        position = self.payload_size
        for name, raw in {"tao_trace/manifest.txt": manifest, **plans}.items():
            if name in catalog or not raw:
                raise ValueError(f"duplicate or empty FTC metadata member: {name}")
            rows = []
            for start in range(0, len(raw), BLOCK_LIMIT):
                data = raw[start:start + BLOCK_LIMIT]
                rows.append([position, len(data), len(data), "raw", 0, hashlib.sha256(data).hexdigest()])
                position += len(data)
                appended.append(data)
            catalog[name] = dict(bytes=len(raw), sha256=hashlib.sha256(raw).hexdigest(), blocks=rows)
        directory = json.dumps(catalog, separators=(",", ":"), sort_keys=True).encode()
        if len(directory) > DIRECTORY_LIMIT:
            raise ValueError("FTC directory exceeds the container size limit")
        footer = FOOTER.pack(b"FSTEND02", position, len(directory),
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


def validate_hardware_entries(stream, semantics, boundary):
    """Accepted exceptions are boundaries, hardware entries are members."""
    minimum = 0
    markers = (boundary["start_anchor_ordinal"], boundary["end_anchor_ordinal"])
    with stream.open("rb") as hot, semantics.open("rb") as facts:
        facts.seek(FSEM_HEADER.size)
        while row := facts.read(FSEM.size):
            ordinal, binding, kind, pc, va, error, upc, cause, vector = FSEM.unpack(row)
            if not minimum <= ordinal <= boundary["records"]:
                raise ValueError("unordered hardware entry")
            if kind == 4:
                if (binding or not 1 <= cause <= 8 or vector > 255
                        or (cause == 1 and (vector != 14 or error == (1 << 64) - 1))
                        or (cause != 1 and va)):
                    raise ValueError("invalid accepted exception")
                minimum = ordinal
                continue
            if (ordinal == boundary["records"] or kind not in (1, 3) or ordinal in markers
                    or pc or va or upc or cause or vector or error != (1 << 64) - 1):
                raise ValueError("invalid hardware-entry record")
            minimum = ordinal + 1
            hot.seek(HEADER.size + ordinal * HOT.itemsize)
            record = np.frombuffer(hot.read(HOT.itemsize), HOT, 1)[0]
            flags = int(record["flags"])
            if not flags & 1 or not flags & 1024 or record["op"] >= -1:
                raise ValueError("hardware entry requires a valid micro-op")


def validate_stream(archive, name, core, boundary):
    member = archive.members[name]
    roi_begin = boundary["roi_begin_record"]
    records = boundary["records"]
    start, end = boundary["start_anchor_ordinal"], boundary["end_anchor_ordinal"]
    entry = boundary["entry_records"]
    local = boundary["start_begin_record"]
    if not (0 <= entry <= roi_begin <= start + 1 <= end < records
            and 0 <= local <= start):
        raise ValueError(f"invalid local window on core {core}")

    def inspect(position, raw):
        # The syscall tail may share a block with the final record.
        tail = HEADER.size + records * HOT.itemsize
        if position == 0:
            fields = HEADER.unpack(raw)
            offset, calls, width, abi = fields[7:]
            if (fields[:7] != (b"FSTRC01\0", 8, HEADER.size, HOT.itemsize, core,
                               records, FEATURES | (8 if calls else 0))
                    or abi != 1 or calls > records
                    or (offset, width) != ((tail, SYSCALL.size) if calls else (0, 0))
                    or member.length != tail + calls * SYSCALL.size):
                raise ValueError(f"invalid FST header or slice for {name}")
            return
        if position >= tail:
            return
        size = min(tail - position, len(raw))
        if size % HOT.itemsize:
            raise ValueError(f"misaligned FST block for {name}")
        first = (position - HEADER.size) // HOT.itemsize
        rows = np.frombuffer(raw, HOT, size // HOT.itemsize)
        if np.any(rows["layout"] >= layouts) or np.any(rows["reserved"]):
            raise ValueError(f"invalid FST layout or reserved bits on core {core}")
        for key, ordinal in (("start", start), ("end", end)):
            if first <= ordinal < first + len(rows):
                row = rows[ordinal - first]
                if row["pc"] != boundary[key + "_pc"]:
                    raise ValueError(f"invalid {key} anchor on core {core}")
        indices = np.flatnonzero(rows["size"])
        if len(indices):
            facts = np.frombuffer(requests.read(len(indices) * REQUEST.itemsize), REQUEST)
            if not np.array_equal(facts["ordinal"], first + indices):
                raise ValueError(f"request/access mismatch on core {core}")

    semantics = archive.members[name + ".fsem"]
    with semantics.open("rb") as src:
        h = FSEM_HEADER.unpack(src.read(FSEM_HEADER.size))
    if (h[:6] != (b"FSTRETV1", 3, FSEM_HEADER.size, core, 1, records)
            or h[8:] != (FSEM.size, 0) or semantics.length != FSEM_HEADER.size + h[6] * FSEM.size):
        raise ValueError(f"invalid .fsem on core {core}")
    stream_hash = h[7]
    policy = bytes.fromhex(boundary["static_uop_policy_sha256"])
    if len(policy) != 32 or not any(policy):
        raise ValueError(f"invalid producer policy on core {core}")
    expected = struct.pack("<8s4IQ32s", b"FSTXLT1", 3, 64, core, 1, 0, policy)
    with archive.members[name + ".xlat"].open("rb") as src:
        if src.read(len(expected)) != expected:
            raise ValueError(f"invalid translation policy on core {core}")

    def table(suffix, magic, width, *, variable=False):
        companion = archive.members[name + suffix]
        with companion.open("rb") as src:
            header = TABLE.unpack(src.read(TABLE.size))
        count = header[6]
        length = TABLE.size + count * width
        if (header[:6] != (magic, 1, TABLE.size, core, width, records)
                or header[7] != stream_hash or count > records
                or (records and not count and suffix != ".requests")
                or (companion.length < length if variable else companion.length != length)):
            raise ValueError(f"invalid {suffix} table on core {core}")
        return count

    layouts = table(".layouts", b"FTCLAY2\0", OPERAND_PREFIX.size, variable=True)
    with archive.members[name + ".layouts"].open("rb") as src:
        src.seek(TABLE.size)
        for _ in iter_layouts(src, layouts):
            pass
    table(".requests", b"FTCREQ1\0", REQUEST.itemsize)
    with archive.members[name + ".requests"].open("rb") as requests:
        requests.seek(TABLE.size)
        archive.index_member(name, inspect)
        if requests.read(1):
            raise ValueError(f"extra request on core {core}")

    count = table(".ifetch", b"FTCFET1\0", FETCH.size, variable=True)
    with archive.members[name + ".ifetch"].open("rb") as src:
        src.seek(TABLE.size)
        last = -1
        for _ in range(count):
            at, root, status, reason, pages, split, reserved = FETCH.unpack(src.read(FETCH.size))
            if (not last < at < records or (last < 0 and at != 0) or reserved
                    or not ((status == 1 and pages in (1, 2) and not reason and root)
                            or (status == 0 and not pages and 1 <= reason <= 4)
                            or (status == 2 and not pages and not reason and not root))
                    or (not 0 < split < 15 if pages == 2 else split != 0)):
                raise ValueError(f"invalid fetch mapping at {at} on core {core}")
            for _ in range(pages):
                page = FETCH_PAGE.unpack(src.read(FETCH_PAGE.size))
                pcid, bits, levels, flags = page[-4:]
                if (pcid > 4095 or bits not in (12, 21, 22, 30) or levels > 8
                        or not flags & 1 or flags & ~7 or bool(levels) != bool(flags & 2)):
                    raise ValueError(f"invalid fetch page at {at} on core {core}")
            last = at
        if src.read(1):
            raise ValueError(f"extra fetch data on core {core}")

    codes = table(".code", b"FTCCODE\0", CODE.size)
    table(".spans", b"FTCSPAN\0", SPAN.itemsize)
    previous = prefix = measured = 0

    def spans(position, raw):
        nonlocal previous, prefix, measured
        if not position:
            return
        # Keep validation bounded by the current archive block. Ordinals
        # are exclusive ends, so a cut can fall inside a peer's macro.
        block = np.frombuffer(raw, SPAN)
        ends, flags = block["end"], block["flags"]
        last = int(ends[-1])
        if (ends[0] <= previous or last > records or np.any(ends[1:] <= ends[:-1])
                or np.any(block["code"] >= codes) or np.any(flags & ~np.uint32(1 | 2 | 4 | 8 | 32))
                or np.any((flags & 3) == 2)):
            raise ValueError(f"invalid macro spans after {previous} on core {core}")
        retired = (flags & 7) == 3  # starts, complete, not hardware
        for key, ordinal in (("START", start), ("END", end)):
            if previous <= ordinal < last:
                index = ends.searchsorted(ordinal, side="right")
                begin = int(ends[index - 1]) if index else previous
                if (not retired[index] or ends[index] != ordinal + 1
                        or (key == "START" and begin != local)):
                    raise ValueError(f"invalid {key} span on core {core}")
        cut = ends.searchsorted(roi_begin, side="right")
        prefix += np.count_nonzero(retired[:cut])
        measured += np.count_nonzero(retired[cut:])
        previous = last

    archive.index_member(name + ".spans", spans)
    if previous != records:
        raise ValueError(f"incomplete macro coverage on core {core}")
    validate_hardware_entries(member, semantics, boundary)
    return f"{core} binary-roi {name} {core} {prefix} {measured} {roi_begin} {records-roi_begin}\n"


def seal(directory, destination):
    from thread_plan import thread_plan

    with OnlinePayload(directory, destination) as archive:
        cores = sorted(archive.cores)
        names = [f"cpu{core}.fst" for core in cores]
        boundaries = [json.loads((directory / f"boundary-{c}.json").read_text()) for c in cores]
        if ([b["core_id"] for b in boundaries] != cores
                or [b["source_cpu_id"] for b in boundaries] != [c + 1 for c in cores]
                or any(len({b[key] for b in boundaries}) != 1 for key in
                       ("static_uop_policy_sha256", "capture_start_tick",
                        "common_begin_tick", "common_end_tick"))):
            raise ValueError("capture participants or common cuts disagree")
        first = boundaries[0]
        if not first["capture_start_tick"] <= first["common_begin_tick"] <= first["common_end_tick"]:
            raise ValueError("reversed capture cuts")
        windows = [(b["source_cpu_id"], b["local_start_tick"], b["local_end_tick"])
                   for b in boundaries]
        if (min(w[1] for w in windows) != first["common_begin_tick"]
                or max(w[2] for w in windows) != first["common_end_tick"]
                or any(w[1] > w[2] for w in windows)):
            raise ValueError("inconsistent local ROI windows")
        expected = {name + suffix for name in names for suffix in SUFFIXES}
        if expected != archive.members.keys():
            raise ValueError(f"unexpected native streams: {expected ^ archive.members.keys()}")
        if not any(b["local_start_tick"] == first["common_begin_tick"]
                   and b["roi_begin_record"] == b["start_anchor_ordinal"] + 1
                   and b["entry_records"] == b["start_begin_record"] for b in boundaries):
            raise ValueError("common cuts do not enclose a worker START")
        if not any(b["local_end_tick"] == first["common_end_tick"]
                   and b["end_anchor_ordinal"] + 1 == b["records"] for b in boundaries):
            raise ValueError("common cut does not end on a worker END")
        manifest = "".join(validate_stream(archive, names[c], c, boundaries[c])
                           for c in cores).encode("ascii")
        plan = thread_plan(directory, boundaries, [archive.members[n] for n in names])
        contract = dict(schema=SCHEMA, isa="x86-64", records=RECORDS,
                        static_uop_policy_sha256=first["static_uop_policy_sha256"],
                        schedule="thread-state-v1")
        topology = dict(schema="worker-streams-v1", guest_cores=len(cores) + 1,
                        management_cpu=0, stream_cpus=[c + 1 for c in cores])
        fields = ("core_id", "entry_records", "roi_begin_record", "records",
                  "start_pc", "start_begin_record", "start_anchor_ordinal",
                  "end_pc", "end_anchor_ordinal")
        roi = {"streams": [{key: b[key] for key in fields} for b in boundaries]}
        receipt = archive.seal(manifest, {
            "metadata/source-topology.json": json.dumps(topology).encode(),
            "metadata/roi.json": json.dumps(roi).encode(),
            "thread-state.plan": plan,
            "metadata/contract.json": json.dumps(contract).encode(),
        })
        return dict(receipt, schema=SCHEMA, windows=windows, boundaries=boundaries)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(seal(args.input, args.output)))
