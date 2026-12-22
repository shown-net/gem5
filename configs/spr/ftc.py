# SPDX-License-Identifier: BSD-3-Clause
"""Optional FTC observer for CPU's existing single-disk HANDOFF flow."""

from pathlib import Path


def configure_observations(board, params):
    from m5 import options
    try:
        from m5.objects import FstCapture
        from m5.ftc_linux import scheduler_profile
    except ImportError as error:
        raise RuntimeError("FTC requires gem5 build with extras/ftc") from error

    if (params.workflow != "kernel" or not params.restore_marker_handoff
            or params.stats_identity.get("window_scope") == "coordinator"):
        raise ValueError("FTC requires the v26 per-workload-core Marker HANDOFF")
    if not params.marker_identity_pc:
        raise ValueError("FTC requires a pre-ROI worker identity marker")
    wrappers = board.get_processor()._switchable_cores["switch"][1:]
    directory = Path(options.outdir).resolve() / "tao_trace"
    directory.mkdir(parents=True)
    profile = scheduler_profile(params.fs_kernel, str(board.workload.command_line))
    probes = []
    for rank, wrapper in enumerate(wrappers):
        cpu = wrapper.get_simobject()
        cpu.ftc_probe = FstCapture(
            manager=cpu, core=rank, participant_count=len(wrappers),
            output_dir=str(directory), roi_endpoints=True, scheduler=profile,
            identity_pc=params.marker_identity_pc,
        )
        probes.append(cpu.ftc_probe)

    def start(_controllers):
        for probe in probes:
            probe.startCapture()

    def complete(_controllers):
        if not (directory / "capture.pilot.journal").is_file():
            raise RuntimeError("CPU completed without sealing all FTC streams")

    return start, complete
