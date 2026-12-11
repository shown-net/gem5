# SPDX-License-Identifier: BSD-3-Clause
"""Publish the calibration team window as continuous FST streams."""

import json
from pathlib import Path
import struct
import sys

from m5 import options
from m5.objects import FstCapture

from m9_profile import write_profile

COMPONENTS = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(COMPONENTS.parent), str(COMPONENTS / "minesim/tools")]
from finalize_gem5_fst_container import HEADER, OnlinePayload, REQUIRED_COMPANIONS
from prepare_spr_capture import NATIVE_COMPANIONS, NATIVE_REQUIRED_FEATURES
from src.collection.gem5.sim.fs_x86_guest import run_kernel
from src.collection.gem5.sim.run_params import parse_run


def seal_team(trace_dir, count):
    manifest = []
    windows = []
    boundary_paths = [
        trace_dir / f"functional-boundary-core{rank}.json" for rank in range(count)
    ]
    with OnlinePayload(trace_dir) as archive:
        if sorted(archive.cores) != list(range(count)):
            raise ValueError("team FTC does not contain every participant")
        for rank, boundary_path in enumerate(boundary_paths):
            name = f"core{rank}.records.micro.fst"
            row = json.loads(boundary_path.read_text())
            begin = row["measurement_start_ordinal"]
            end = row["measurement_end_ordinal_exclusive"]
            execution = row["execution_end_ordinal_exclusive"]
            with archive.source(name).open("rb") as stream:
                magic, version, header, stride, core, records, flags, *_ = HEADER.unpack(
                    stream.read(HEADER.size))
                if ((magic, version, header, stride, core) != (b"FSTRC01\0", 7, 72, 64, rank)
                        or row["measurement_policy"] != "team-marker-v1"
                        or row["source_cpu_id"] != rank + 1 or row["records"] != records
                        or not 0 < begin < end <= execution <= records
                        or flags & NATIVE_REQUIRED_FEATURES != NATIVE_REQUIRED_FEATURES
                        or not flags & (1 << 16)):
                    raise ValueError(f"invalid team FST population for rank {rank}")
                for boundary in (begin, end, execution):
                    stream.seek(header + stride * (boundary - 1) + 50)
                    record_flags, = struct.unpack("<H", stream.read(2))
                    if not record_flags & 1 or (record_flags & 1024 and not record_flags & 2048):
                        raise ValueError(f"rank {rank}: endpoint {boundary} splits a retired macro")
            companions = set(NATIVE_COMPANIONS)
            companions.update(suffix for bit, suffix in REQUIRED_COMPANIONS.items() if flags & bit)
            for suffix in companions:
                if not archive.source(name + suffix).is_file():
                    raise ValueError(f"missing team FST member {name + suffix}")
            manifest.append(f"{rank} fastsim-binary-score-range-v1 {name} {core} "
                            f"{begin} {end} {execution}\n")
            windows.append(row)
        receipt = archive.seal("".join(manifest).encode(), {})
        receipt.update(schema="fastsim-gem5-team-ftc-v1", streams=windows,
                       container="capture.pilot")
    (trace_dir / "fst-capture-receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    for boundary_path in boundary_paths:
        boundary_path.unlink()


def configure_observations(board, params):
    wrappers = board.get_processor()._switchable_cores["switch"][1:]
    if not 1 <= len(wrappers) <= 4:
        raise ValueError("team FST requires a team Marker with 1–4 participants")
    trace_dir = Path(options.outdir).resolve() / "tao_trace"
    trace_dir.mkdir()
    probes = []
    for rank, wrapper in enumerate(wrappers):
        cpu = wrapper.get_simobject()
        cpu.fst_probe = FstCapture(manager=cpu, core=rank, participant_count=len(wrappers),
                                   output_dir=str(trace_dir), marker_team=True,
                                   functional_retirement=True, begin_pcs=[], end_pcs=[],
                                   work_ids=[])
        probes.append(cpu.fst_probe)

    def start(_traces):
        write_profile(trace_dir / "uarch_profile.json", board, wrappers,
                      config_ini=trace_dir.parent / "config.ini")
        for probe in probes:
            probe.startTeamCapture()

    def finish(_traces):
        for probe in probes:
            probe.finishTeamCapture()
        seal_team(trace_dir, len(probes))

    return start, finish


if __name__ == "__m5_main__":
    params = parse_run()
    if not (params.save_checkpoint or params.restore_marker_handoff):
        raise ValueError("team FST requires a Marker handoff checkpoint")
    run_kernel(params, configure_observations=None if params.save_checkpoint else configure_observations,
               capture_stats=False)
