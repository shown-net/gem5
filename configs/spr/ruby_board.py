# SPDX-License-Identifier: BSD-3-Clause
"""Single-socket Ruby board used for x86 calibration."""

from __future__ import annotations

from types import SimpleNamespace
from gem5.components.spr import configure_cores, make_cache, ruby_memory
from spr.model import resolve_microarchitecture
from gem5.components.processors.cpu_types import CPUTypes
from gem5.components.processors.simple_core import SimpleCore
from gem5.isas import ISA
from spr.runtime_board import HandoffProcessor, PayloadX86Board, guest_isa


def build_model(run):
    if "handoff_dirty_llc" in run.model["parameters"].get("cache", {}):
        raise ValueError("cache.handoff_dirty_llc has been retired")
    environment = run.model["platform"]
    values = resolve_microarchitecture(
        run.model["parameters"], environment, root=run.tables
    )
    isa_values = guest_isa(environment, values["isa"])
    params = SimpleNamespace(**values["system"])
    params.mem_size = f"{environment['guest']['memory_mib']}MiB"
    housekeeping_o3 = params.housekeeping_o3 or run.marker_copies
    processor = HandoffProcessor([
        SimpleCore(cpu_type=(CPUTypes.TIMING if index == 0 and
                             not housekeeping_o3 else CPUTypes.O3),
                   core_id=index, isa=ISA.X86)
        for index in range(run.num_cores)
    ], params.sys_clock)
    configure_cores(processor._all_cores(), values, isa_values)
    cache_values = values["cache"]
    if "llc_ways" in run.stats_identity:
        if cache_values["l3_assoc"] != run.stats_identity["llc_ways"]:
            raise ValueError("LLC associativity differs from requested capacity")
    cache = make_cache(values)
    board = PayloadX86Board(
        extra_kernel_args=environment["guest"]["kernel_args"],
        clk_freq=params.sys_clock, processor=processor,
        memory=ruby_memory(params, values["memory"]),
        cache_hierarchy=cache,
    )
    board.cache_line_size = params.cacheline_size
    board._run_inputs = run
    board._roi_controllers = []
    return board
