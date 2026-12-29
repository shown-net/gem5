# SPDX-License-Identifier: BSD-3-Clause
"""X86 FS boot-checkpoint, kernel, and sampling Marker lifecycles."""

from __future__ import annotations

import json
from pathlib import Path
import sys
from time import monotonic

import m5

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from m5.stats import dump

from gem5.resources.resource import DiskImageResource, KernelResource
from gem5.simulate.exit_handler import (
    ExitHandler,
    ExitHypercall,
    CheckpointExitHandler,
    register_exit_handler,
)
from gem5.simulate.simulator import Simulator
from gem5.utils.override import overrides

from spr.run_params import parse_run
from spr.result import format_roi_result
from types import SimpleNamespace


class KernelSession:
    """Save KVM at HANDOFF or START, or measure a restored O3 interval."""

    def __init__(self, board, traces, *, started, capture_stats=True, stats_identity=None, on_handoff=None,
                 on_complete=None, save_handoff=None) -> None:
        from m5 import options
        self._started = started
        self._board_ready = monotonic()
        self._traces = traces
        self._board = board
        self._capture_stats = capture_stats
        self._stats_identity = stats_identity or {}
        self._on_handoff = on_handoff
        self._on_complete = on_complete
        self._save_handoff = save_handoff
        self._root = Path(options.outdir)
        self._complete = False
        self._worker = None
        self._warmup = None

    @property
    def _controller(self):
        return self._traces[0]

    def _message(self, message: str) -> None:
        print(message, flush=True)

    def handoff(self, simulator: Simulator, _payload: dict[str, str]) -> bool:
        at_start = self._worker is not None
        self._controller.holdMarkerHandoff(at_start)
        run = self._board._run_inputs
        if run.takeover != "handoff" and not at_start:
            # Keep both stops on the same KVM execution when requested.
            if run.takeover == "both":
                self._save(simulator)
            else:
                m5.drain()
            # START is restricted to one worker alongside housekeeping.
            _, worker = self._board.get_processor().get_cores()
            self._worker = worker.get_simobject()
            self._warmup = {"paired": run.takeover == "both"}
            self._capture_begin = monotonic()
            executable = self._save_handoff.parent / "program.elf"
            self._worker.beginWarmup(
                run.marker_start_pc, str(executable) if run.takeover != "cold" else "",
                run.warmup_layout,
            )
            return False
        self._save(simulator)
        return True

    def _save(self, simulator):
        destination = self._save_handoff
        metadata = dict(self._stats_identity)
        if self._worker is not None:
            destination = destination.with_name("warmup-checkpoint")
            self._warmup["capture_seconds"] = monotonic() - self._capture_begin
        saving = monotonic()
        simulator.save_checkpoint(destination)
        metadata["checkpoint_seconds"] = monotonic() - saving
        if self._worker is not None:
            if self._board._run_inputs.takeover != "cold":
                encoding = monotonic()
                counts = self._worker.finishWarmup(
                    self._board._run_inputs.marker_end_pc,
                    str(destination / "warmup.bin"), metadata["handoff"],
                )
                self._warmup.update(json.loads(counts))
                self._warmup["preview_and_encode_seconds"] = monotonic() - encoding
            metadata["warmup"] = self._warmup
        (destination / "marker-handoff.json").write_text(
            json.dumps(metadata) + "\n")

    def restore_handoff(self, simulator, processor, checkpoint):
        # The checkpoint contains the active KVM state. Restore it on queue
        # zero and take over without advancing the guest on KVM.
        simulator._instantiate()
        self._controller.holdMarkerHandoff(self._board._run_inputs.takeover != "handoff")
        self._handoff = monotonic()
        self._root.mkdir(parents=True, exist_ok=True)
        processor.switch(restored_before_first_tick=True)
        run = self._board._run_inputs
        mode = run.takeover
        if mode != "handoff":
            handoff = json.loads((checkpoint / "marker-handoff.json").read_text())
            self._warmup = dict(handoff["warmup"], mode=mode)
            begin = monotonic()
            if mode != "cold":
                counts = self._controller.restoreWarmup(
                    str(checkpoint / "warmup.bin"), handoff["handoff"],
                    run.warmup_observations,
                )
                self._warmup.update(json.loads(counts))
            self._warmup["restore_seconds"] = monotonic() - begin
        elif self._board._handoff_llc_bytes:
            begin = monotonic()
            counts = self._controller.seedHandoffLlc(self._board._handoff_llc_bytes)
            self._warmup = dict(json.loads(counts), mode="handoff_dirty_llc",
                                restore_seconds=monotonic() - begin)
        if self._capture_stats:
            from m5.stats import configure_calibration_capture
            cpus = list(range(1, self._board._run_inputs.num_cores))
            if self._stats_identity.get("window_scope") == "coordinator":
                if self._stats_identity.get("sampled_cpus") != cpus[1:]:
                    raise ValueError("coordinator snapshot CPUs disagree with the board")
                cpus = cpus[:1]
            configure_calibration_capture(self._board._roi_owners, cpus)
        from m5.simulate import _dump_configs
        from m5.objects import Root
        _dump_configs(Root.getInstance(), outdir=str(self._root),
                      ini_config="config.ini", json_config="", dot_config="")
        if self._on_handoff is not None:
            self._on_handoff(self._traces)
        self._controller.resumeMarkerHandoff()
        self._detailed = monotonic()
        self._message("GEM5_FS_KERNEL_HANDOFF cpu=o3")

    def boundary(self, _simulator: Simulator, payload: dict[str, str]) -> bool:
        kind = payload["kind"]
        if kind != "end":
            raise ValueError(f"unexpected Marker boundary {kind!r}")
        import atexit
        atexit.unregister(dump)
        if self._capture_stats:
            from _m5.core import getClockFrequency
            complete = monotonic()
            from m5.stats import get_calibration_capture
            result = format_roi_result(get_calibration_capture(),
                                       self._stats_identity, getClockFrequency(),
                                       self._board._roi_metadata)
            # Host phases are disjoint. The C++ ROI stopwatch covers a
            # subset of the last phase, not a fifth additive interval.
            result["host_seconds"] = {
                "board": self._board_ready - self._started,
                "restore_to_handoff": self._handoff - self._board_ready,
                "takeover_and_config": self._detailed - self._handoff,
                "o3_to_completion": complete - self._detailed,
            }
            if self._warmup is not None:
                result["warmup"] = self._warmup
            (self._root / "stats.json").write_text(
                json.dumps(result, allow_nan=False, separators=(",", ":")) + "\n",
                encoding="utf-8",
            )
        if self._on_complete is not None:
            self._on_complete(self._traces)
        self._complete = True
        self._message("GEM5_FS_KERNEL_COMPLETE cpu=o3")
        return True

    def guest_finished(self) -> None:
        if not self._complete:
            raise RuntimeError("guest finished before Marker END")


class AfterBootContinueHandler(ExitHandler, hypercall=ExitHypercall.AFTER_BOOT):
    @overrides(ExitHandler)
    def _process(self, simulator: Simulator) -> None:
        # Run the guest bootstrap until its RuntimeReady checkpoint.
        pass

    @overrides(ExitHandler)
    def _exit_simulation(self) -> bool:
        return False


class RuntimeReadyCheckpointHandler(CheckpointExitHandler,
                                    hypercall=ExitHypercall.CHECKPOINT):
    @overrides(ExitHandler)
    def _process(self, simulator):
        self._ready = hasattr(simulator, "_cpu_microarch_save_checkpoint")
        if self._ready:
            print("GEM5_FS_BOOT_CHECKPOINT active=kvm boundary=runtime_ready", flush=True)
            simulator.save_checkpoint(simulator._cpu_microarch_save_checkpoint)
        else:
            super()._process(simulator)

    @overrides(ExitHandler)
    def _exit_simulation(self):
        return self._ready


class AfterBootScriptHandler(ExitHandler, hypercall=ExitHypercall.AFTER_BOOT_SCRIPT):
    @overrides(ExitHandler)
    def _process(self, simulator: Simulator) -> None:
        session = getattr(simulator, "_cpu_microarch_session", None)
        if session is None:
            return
        session.guest_finished()

    @overrides(ExitHandler)
    def _exit_simulation(self) -> bool:
        return True


def _board(params, *, detailed):
    from spr.ruby_board import build_model
    board = build_model(params)
    processor = board.get_processor()
    if params.readfile_archive:
        # Release guest-checkpoint only after restoring RuntimeReady.
        board.init_param = Path(params.readfile_archive).stat().st_size
        if not board.init_param:
            raise ValueError("empty guest archive")
    # The x86 board's hard-coded lpj assumes a different guest kernel HZ and
    # changes Linux delay loops. Let the same host kernel calibrate normally.
    # This initrd resolves the root by UUID, not the legacy disk_device hint.
    kernel_args = [arg for arg in board.get_default_kernel_args()
                   if not arg.startswith(("lpj=", "root=", "disk_device="))]
    kernel_args.append(f"root=UUID={params.fs_root_uuid}")
    board.set_kernel_disk_workload(
        kernel=KernelResource(local_path=Path(params.fs_kernel)),
        disk_image=DiskImageResource(
            local_path=Path(params.fs_root_image),
            root_partition=params.fs_root_partition,
        ),
        disk_device="/dev/sda",
        kernel_args=kernel_args,
        readfile=params.readfile_archive,
        readfile_contents=params.readfile_command or None,
        checkpoint=(
            Path(params.fs_checkpoint) if detailed else None
        ),
    )
    if params.fs_initrd:
        board.workload.initrd = str(Path(params.fs_initrd).resolve())
    return board, processor


def _print_platform(params: SimpleNamespace, board) -> None:
    workload_cpus = "1" if params.num_cores == 2 else f"1-{params.num_cores - 1}"
    protocol = board.get_cache_hierarchy().get_coherence_protocol().value
    if protocol != "MESIF_Three_Level":
        raise ValueError(f"SPR requires MESIF_Three_Level, got {protocol}")
    hierarchy = "ruby_mesif3"
    marker = (
        f"GEM5_FS_PLATFORM system_cores={params.num_cores} "
        f"workload_cores={params.num_cores - 1} housekeeping_core=0 "
        f"workload_cpus={workload_cpus} init=systemd hierarchy={hierarchy} "
        "model=ruby_board"
    )
    print(marker, flush=True)


def run_boot(params: SimpleNamespace) -> None:
    board, _ = _board(params, detailed=False)
    board.sparse_checkpoint = True
    _print_platform(params, board)
    simulator = Simulator(board=board)
    simulator._cpu_microarch_save_checkpoint = Path(params.save_checkpoint)
    simulator.run()


def _measurement_board(params: SimpleNamespace):
    board, processor = _board(params, detailed=True)
    traces = board._roi_controllers
    _print_platform(params, board)
    return board, processor, traces


def run_kernel(params: SimpleNamespace) -> None:
    """Run a single Marker window with independently selected observers."""
    started = monotonic()
    capture_stats = params.observation is not None and not params.save_checkpoint
    params.capture_stats = capture_stats
    board, processor, traces = _measurement_board(params)
    if params.checkpoint_base:
        if not params.save_checkpoint:
            raise ValueError("checkpoint base requires a HANDOFF destination")
        board.checkpoint_base = str(Path(params.checkpoint_base).resolve())
    on_handoff = on_complete = None
    if params.capture_ftc:
        from spr.ftc import configure_observations
        on_handoff, on_complete = configure_observations(board, params)
    session = KernelSession(board, traces, started=started, capture_stats=capture_stats,
                            stats_identity=params.stats_identity,
                            on_handoff=on_handoff, on_complete=on_complete,
                            save_handoff=Path(params.save_checkpoint) if params.save_checkpoint else None)
    if params.save_checkpoint:
        register_exit_handler(4, session.handoff, "Save Marker HANDOFF")
    register_exit_handler(8, session.boundary, "Handle kernel Marker boundary")
    simulator = Simulator(board=board)
    simulator._cpu_microarch_session = session
    if params.restore_marker_handoff:
        session.restore_handoff(simulator, processor, Path(params.fs_checkpoint))
    simulator.run()
    # END seals the measurements and stops this process. No checkpoint or
    # model takeover follows, so do not resume the guest to drain the model.


if __name__ in ("__m5_main__", "__main__"):
    params = parse_run()
    {"boot": run_boot, "kernel": run_kernel}[params.workflow](params)
