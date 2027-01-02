# SPDX-License-Identifier: BSD-3-Clause
"""Observe native statistics at Marker retirement."""
import os
from pathlib import Path

from m5.objects import CalibrationMarker

from .stat_paths import select_stats


def _kernel_pcs(kernel, command_line):
    """Use only guest symbol addresses verified against the same running build."""
    if "nokaslr" not in command_line.split():
        return []
    release = os.uname().release
    # Order matches LinuxServiceStats::Kind. Host relocation is never passed
    # through to the guest. Check the individual symbol offsets as well.
    names = ("wake_up_new_task", "__switch_to", "try_to_wake_up",
             "futex_wait_queue_me", "futex_wake", "ttwu_do_wakeup")

    def offsets(path):
        selected = {}
        with path.open() as symbols:
            for line in symbols:
                fields = line.split()
                if len(fields) == 3 and (fields[2] in names or fields[2] == "_stext"):
                    address, _, symbol = fields
                    if symbol in selected or not int(address, 16):
                        return {}
                    selected[symbol] = int(address, 16)
        return selected

    try:
        notes = Path("/sys/kernel/notes").read_bytes()
        image = Path(kernel).read_bytes()
        if (not notes or b"GNU\0" not in notes or notes not in image
                or b"Linux version " + release.encode() + b" " not in image):
            return []
        guest = offsets(Path("/boot") / f"System.map-{release}")
        host = offsets(Path("/proc/kallsyms"))
        if len(guest) != len(names) + 1 or host.keys() != guest.keys():
            return []
        if any(host[k] - host["_stext"] != guest[k] - guest["_stext"] for k in names):
            return []
        return [guest[k] for k in names]
    except OSError:
        return []


def attach_markers(board, run):
    wrappers = board.get_processor()._switchable_cores["switch"]
    cores = [item.get_simobject() for item in wrappers[1:]]
    if not cores or len(cores) != run.num_cores - 1:
        raise ValueError("Marker requires one detailed core per workload CPU")
    if run.stats_identity.get("window_scope") == "coordinator":
        # Other cores still execute the workload but have no local ROI.
        cores = cores[:1]
    hierarchy = board.get_cache_hierarchy()
    capture_stats = run.capture_stats
    owners, metadata = select_stats(board, cores, run) if capture_stats else ({}, {})
    board._roi_owners = owners
    board._roi_metadata = metadata
    kernel_pcs = []
    if capture_stats and any(".linuxService." in name and
                             not name.endswith(".linuxService.interruptVectors")
                             for name in owners):
        kernel_pcs = _kernel_pcs(run.fs_kernel, str(board.workload.command_line))
        if not kernel_pcs:
            print("Linux scheduler symbols unverified, retaining syscall boundaries only",
                  flush=True)
    copies = run.marker_copies
    observers = [wrappers[0].get_simobject(), *cores] if copies else cores
    controllers = getattr(hierarchy, "_l1_controllers", ())
    for index, core in enumerate(observers, start=0 if copies else 1):
        core.marker_controller = CalibrationMarker(
            manager=core,
            marker_stat_names=[name for name in owners
                               if name.startswith(core.path() + ".")],
            marker_start_pc=run.marker_start_pc,
            marker_end_pc=run.marker_end_pc,
            marker_complete_pc=run.marker_complete_pc, marker_copies=copies,
            marker_exec_pc=run.marker_exec_pc,
            marker_capture_stats=capture_stats,
        )
        if kernel_pcs:
            core.marker_controller.marker_kernel_pcs = kernel_pcs
        if core.path() + ".firstReads.samples" in owners:
            core.marker_controller.marker_ruby = hierarchy.ruby_system
        if (
            index
            and hasattr(core.marker_controller, "marker_fill_source")
            and controllers
            and hasattr(controllers[index], "L2cache")
        ):
            core.marker_controller.marker_fill_source = controllers[index].Dcache
            if hasattr(core.marker_controller, "marker_l2_source"):
                core.marker_controller.marker_l2_source = controllers[index].L2cache
            if hasattr(core.marker_controller, "marker_icache_source"):
                core.marker_controller.marker_icache_source = controllers[index].Icache
    return [core.marker_controller for core in observers]
