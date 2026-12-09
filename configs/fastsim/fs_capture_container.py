# SPDX-License-Identifier: BSD-3-Clause
"""Collect an x86 Linux O3 retired window controlled by per-worker Markers."""

import argparse
from pathlib import Path
import sys
from types import SimpleNamespace

import m5
from gem5.components.boards.x86_board import X86Board
from gem5.components.boards.mem_mode import MemMode
from gem5.components.processors.cpu_types import CPUTypes
from gem5.resources.resource import DiskImageResource, KernelResource
from m5.objects import FstCapture

sys.path.insert(0, str(Path(__file__).resolve().parent))
from seal_fst_capture import seal


class MarkerBoard(X86Board):
    def __init__(self, *, extra_kernel_args, **kwargs):
        self._extra_kernel_args = extra_kernel_args
        super().__init__(**kwargs)

    def get_default_kernel_args(self):
        return super().get_default_kernel_args() + list(self._extra_kernel_args)


def numbers(value, count):
    try:
        fields = tuple(int(part, 0) for part in value.split(":"))
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error
    if len(fields) != count or any(not 0 <= x < (1 << 64) for x in fields):
        raise argparse.ArgumentTypeError(f"expected {count} uint64 values")
    return fields


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--initrd", type=Path)
    boot = parser.add_mutually_exclusive_group()
    boot.add_argument("--atomic-boot", action="store_true")
    boot.add_argument("--kvm-boot", action="store_true")
    parser.add_argument("--disk-root-partition", default="1")
    parser.add_argument("--kernel-arg", action="append", default=[])
    parser.add_argument("--readfile", type=Path)
    parser.add_argument("--fastsim-root", type=Path, required=True)
    parser.add_argument("--calibration-root", type=Path)
    parser.add_argument(
        "--fst-marker", action="append", required=True,
        type=lambda value: numbers(value, 4),
        metavar="CORE:BEGIN:END:WORKID",
    )
    parser.add_argument(
        "--syscall-args", action="append", default=[],
        type=lambda value: numbers(value, 2), metavar="NUMBER:COUNT",
    )
    parser.add_argument("--fst-container-verify-v7", action="store_true")
    parser.add_argument("--reference-only", action="store_true")
    parser.add_argument("--max-ticks", type=int, default=0)
    args = parser.parse_args()
    markers = [item[1:] for item in sorted(args.fst_marker)]
    if sorted(item[0] for item in args.fst_marker) != list(range(len(markers))):
        parser.error("Marker core numbers must be unique and contiguous from 0")
    pcs = [pc for begin, end, _ in markers for pc in (begin, end)]
    if 0 in pcs or len(set(pcs)) != len(pcs):
        parser.error("Marker PCs must all be distinct and nonzero")
    if (len(dict(args.syscall_args)) != len(args.syscall_args)
        or any(count > 6 for _, count in args.syscall_args)
        or args.max_ticks < 0):
        parser.error("invalid syscall argument declaration or tick limit")
    if args.reference_only and args.fst_container_verify_v7:
        parser.error("reference-only captures do not produce v7 witnesses")
    fastsim_root = args.fastsim_root.resolve()
    for path in (
        args.kernel, args.disk,
        fastsim_root / "tools/finalize_gem5_fst_container.py",
        *([args.readfile] if args.readfile else []),
        *([args.initrd] if args.initrd else []),
    ):
        if not path.is_file():
            parser.error(f"missing input {path}")

    calibration_root = args.calibration_root or (
        fastsim_root.parents[1] / "calibration" / "cpu_microarchitecture"
    )
    sys.path.insert(0, str(calibration_root.resolve()))
    from src.collection.gem5.models.ruby_board import build_model

    boot_cpu = CPUTypes.O3
    if args.atomic_boot:
        boot_cpu = CPUTypes.ATOMIC
    elif args.kvm_boot:
        boot_cpu = CPUTypes.KVM
    board = build_model(
        SimpleNamespace(model={}, num_cores=len(markers)),
        board_class=MarkerBoard,
        cache_protocol="mesif",
        boot_cpu_type=boot_cpu,
        system={"housekeeping_o3": True},
    )
    processor = board.get_processor()
    capture_cores = (
        [core for core in processor._all_cores() if core.get_type() == CPUTypes.O3]
        if boot_cpu != CPUTypes.O3 else processor.get_cores()
    )
    board.set_kernel_disk_workload(
        kernel=KernelResource(local_path=str(args.kernel.resolve())),
        disk_image=DiskImageResource(
            local_path=str(args.disk.resolve()),
            root_partition=args.disk_root_partition,
        ),
        readfile=str(args.readfile.resolve()) if args.readfile else None,
        kernel_args=board.get_default_kernel_args() + args.kernel_arg,
        exit_on_work_items=False,
    )
    if args.initrd:
        board.workload.initrd = str(args.initrd.resolve())
    if args.atomic_boot:
        board.set_mem_mode(MemMode.ATOMIC)
    trace_dir = Path(m5.options.outdir).resolve() / "tao_trace"
    trace_dir.mkdir()
    begins, ends, work_ids = zip(*markers)
    for index, core in enumerate(capture_cores):
        cpu = core.get_simobject()
        cpu.fst_probe = FstCapture(
            manager=cpu, core=index, output_dir=str(trace_dir),
            mirror=args.fst_container_verify_v7,
            reference_only=args.reference_only,
            begin_pcs=begins, end_pcs=ends, work_ids=work_ids,
            syscall_numbers=[number for number, _ in args.syscall_args],
            syscall_arg_counts=[count for _, count in args.syscall_args],
        )

    board._pre_instantiate()
    m5.instantiate()
    board._post_instantiate()
    event = m5.simulate(args.max_ticks) if args.max_ticks else m5.simulate()
    if boot_cpu != CPUTypes.O3:
        if event.getCause() != "switchcpu":
            raise RuntimeError(f"{boot_cpu.name} boot ended early: {event.getCause()}")
        processor.switch()
        remaining = args.max_ticks - m5.curTick()
        if args.max_ticks and remaining <= 0:
            raise RuntimeError("FST tick limit reached at the O3 handoff")
        event = m5.simulate(remaining) if args.max_ticks else m5.simulate()
    # A guest exit can beat the global exit in a parallel simulation.
    # The completed journal is written only after every Marker has closed.
    complete = (trace_dir / "capture.pilot.journal").is_file()
    if event.getCause() != "FST team END" and not complete:
        raise RuntimeError(f"FST capture ended early: {event.getCause()}")
    if args.reference_only:
        return
    receipt = seal(trace_dir, fastsim_root, markers, args.fst_container_verify_v7)
    print(f"FST capture published at {receipt['container']}")


if __name__ == "__m5_main__":
    if any(arg.partition("=")[0] == "--participant-cores" for arg in sys.argv[1:]):
        from m9_capture import main as run_m9

        run_m9()
    else:
        main()
