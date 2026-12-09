# SPDX-License-Identifier: BSD-3-Clause
"""Validate and seal the retired Marker capture with the Minesim FTC writer."""

import json
import struct
import sys


def validate_companions(archive, name, core, records):
    specifications = (
        (".deps", "<8sIIIIQQQ", b"FSTDEP1\0", 1, 16),
        (".mreq", "<8sIIIIQQQII", b"FSTMREQ1", 2, 24),
        (".asmap", "<8sIIIIQQQ", b"FSTASM1\0", 1, 16),
    )
    for suffix, layout, magic, version, width in specifications:
        header = struct.Struct(layout)
        member = archive.source(name + suffix)
        with member.open("rb") as source:
            fields = header.unpack(source.read(header.size))
        if suffix == ".asmap":
            identity = fields[:6]
            count, reserved = fields[6:]
            valid = not reserved and count > 0
            extra_bytes = 0
            expected = (magic, version, header.size, width, core, records)
        else:
            identity = fields[:6]
            count = fields[6]
            expected = (magic, version, header.size, core,
                        int(suffix == ".mreq"), records)
            if suffix == ".deps":
                valid = fields[7] >= count and (count != 0 or fields[7] == 0)
                extra_bytes = 4 * fields[7]
            else:
                valid = fields[8:] == (width, 0)
                extra_bytes = 0
        if (identity != expected or not valid or count > records
            or member.length != header.size + width * count + extra_bytes):
            raise ValueError(f"invalid FTC companion header: {name + suffix}")


def seal(trace_dir, fastsim_root, markers, verify):
    sys.path.insert(0, str(fastsim_root / "tools"))
    try:
        from finalize_gem5_fst_container import HEADER, OnlinePayload
        from prepare_spr_capture import validate_slice_macro_counts
    finally:
        sys.path.pop(0)

    manifest = []
    boundaries = []
    expected_features = 0x574  # destination, CPL, RAW, roles, syscall, SPR
    with OnlinePayload(trace_dir) as archive:
        if sorted(archive.cores) != list(range(len(markers))):
            raise ValueError("FTC streams do not match Marker participants")
        wanted = set()
        for core, (_, _, workid) in enumerate(markers):
            boundary = json.loads(
                (trace_dir / f"core{core}.boundary.json").read_text()
            )
            if boundary["core"] != core or boundary["workid"] != workid:
                raise ValueError(f"core {core}: Marker identity mismatch")
            name = f"core{core}.records.micro.fst"
            for suffix in ("", ".deps", ".mreq", ".asmap"):
                wanted.add(name + suffix)
                if not archive.source(name + suffix).is_file():
                    raise ValueError(f"missing FTC member {name + suffix}")
            member = archive.source(name)
            with member.open("rb") as source:
                fields = HEADER.unpack(source.read(HEADER.size))
            magic, version, header, stride, stream, records, flags = fields[:7]
            offset, count, width, abi = fields[7:]
            hot_end = header + stride * records
            table = (hot_end, 128) if count else (0, 0)
            if (
                (magic, version, header, stride, stream)
                != (b"FSTRC01\0", 7, 72, 64, core)
                or records <= 0
                or boundary["records"] != records
                or flags != (expected_features | (8 if count else 0))
                or (offset, width) != table
                or count > records
                or abi != 1
                or member.length != hot_end + count * width
            ):
                raise ValueError(f"invalid v7 record or syscall header: {name}")
            validate_companions(archive, name, core, records)
            macros = boundary["macros"]
            validate_slice_macro_counts(
                member,
                dict(
                    core_id=core,
                    total_records=records,
                    warmup_records=0,
                    warmup_instructions=0,
                    measurement_instructions=macros,
                ),
                streaming=True,
            )
            manifest.append(f"{core} binary {name} {core}\n")
            boundaries.append(boundary)
        if set(archive.members) != wanted:
            raise ValueError("unexpected FTC members")
        receipt = archive.seal("".join(manifest).encode(), {}, verify=verify)
    if verify:
        (trace_dir / "manifest-v7.txt").write_text("".join(manifest))
    receipt["streams"] = boundaries
    (trace_dir / "fst-capture-receipt.json").write_text(
        json.dumps(receipt, indent=2) + "\n"
    )
    return receipt
