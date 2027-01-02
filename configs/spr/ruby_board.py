# SPDX-License-Identifier: BSD-3-Clause
"""Single-socket Ruby board used for x86 calibration."""

from __future__ import annotations

from types import SimpleNamespace
from gem5.components.spr import configure_cores, make_cache, ruby_memory
from spr.model import resolve_microarchitecture
from gem5.components.processors.cpu_types import CPUTypes
from gem5.components.boards.mem_mode import MemMode
from gem5.components.processors.simple_core import SimpleCore
from gem5.components.processors.switchable_processor import SwitchableProcessor
from gem5.isas import ISA
from spr.runtime_board import PayloadX86Board


def guest_isa(environment, model_isa):
    guest = environment["guest"]
    identity = environment["processor"]
    flags = guest["cpuid"]
    isa = dict(model_isa)
    signature = (identity["family"] << 8 | (identity["model"] & 0xf) << 4 |
                 (identity["model"] >> 4) << 16 | identity["stepping"])
    legacy = list(isa["FamilyModelStepping"])
    extended = list(isa["ExtendedFeatures"])
    brand = list(isa["FamilyModelSteppingBrandFeatures"])
    legacy[0] = signature
    for registers, word, bit, flag in (
        (brand, 3, 5, "abm"), (extended, 1, 3, "bmi1"),
        (legacy, 3, 13, "cx16"), (legacy, 3, 17, "pcid"),
        (legacy, 3, 26, "xsave"), (legacy, 3, 28, "avx"),
        (extended, 1, 7, "smep"), (extended, 1, 9, "erms"),
        (extended, 1, 10, "invpcid"), (extended, 1, 20, "smap"),
        (extended, 2, 4, "fsrm"), (extended, 2, 14, "serialize"), (extended, 3, 3, "pku"),
        (extended, 3, 16, "la57"), (brand, 2, 26, "pdpe1gb"),
    ):
        registers[word] = (registers[word] & ~(1 << bit)) | (int(flags[flag]) << bit)
    # Linux selects PREFETCHW for prefetchw() using CPUID.80000001H:ECX[8].
    # Leave the model word intact for existing boot profiles.
    if "3dnowprefetch" in flags:
        prefetchw = flags["3dnowprefetch"]
        if type(prefetchw) is not bool:
            raise ValueError("guest.cpuid.3dnowprefetch must be boolean")
        brand[3] = (brand[3] & ~(1 << 8)) | (int(prefetchw) << 8)
    if not flags["xsave"]:
        isa["ExtendedState"] = [0] * 8
    virtual_bits = 57 if flags["la57"] else 48
    isa.update(vendor_string=identity["vendor"], name_string=identity["name"],
               FamilyModelStepping=legacy, ExtendedFeatures=extended,
               FamilyModelSteppingBrandFeatures=brand,
               LongModeAddressSize=[virtual_bits << 8 | guest["physical_address_bits"], 0, 0, 0])
    return isa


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
    processor = HousekeepingSwitchableProcessor(
        num_cores=run.num_cores, isa=ISA.X86, clk_freq=params.sys_clock,
        housekeeping_o3=params.housekeeping_o3 or run.marker_copies,
    )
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


class HousekeepingSwitchableProcessor(SwitchableProcessor):
    """KVM boot followed by Timing CPU0 plus homogeneous workload O3 cores."""

    def __init__(self, *, num_cores: int, isa: ISA, clk_freq: str,
                 housekeeping_o3: bool = False) -> None:
        self._start_key = "start"
        self._switch_key = "switch"
        super().__init__(
            switchable_cores={
                self._start_key: [
                    SimpleCore(cpu_type=CPUTypes.KVM, core_id=index, isa=isa)
                    for index in range(num_cores)
                ],
                self._switch_key: [
                    SimpleCore(
                        cpu_type=(CPUTypes.TIMING if index == 0 and
                                  not housekeeping_o3 else CPUTypes.O3),
                        core_id=index,
                        isa=isa,
                    )
                    for index in range(num_cores)
                ],
            },
            starting_cores=self._start_key,
            clk_freq=clk_freq,
        )

    def incorporate_processor(self, board) -> None:
        super().incorporate_processor(board)
        board.set_mem_mode(MemMode.ATOMIC_NONCACHING)

    def switch(self, *, restored_before_first_tick: bool) -> None:
        if not restored_before_first_tick:
            raise RuntimeError("O3 takeover requires a restored HANDOFF before the first tick")
        self.switch_to_processor(self._switch_key)
