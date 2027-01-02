# SPDX-License-Identifier: BSD-3-Clause
"""Guest payload and KVM runtime support, independent of model selection."""
import os

from m5.objects import X86E820Entry
from m5.params import AddrRange
from gem5.components.boards.x86_board import X86Board
from gem5.components.boards.mem_mode import MemMode
from gem5.components.processors.cpu_types import CPUTypes
from gem5.components.processors.simple_core import SimpleCore
from gem5.components.processors.switchable_processor import SwitchableProcessor
from gem5.isas import ISA
from gem5.utils.override import overrides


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


class HandoffProcessor(SwitchableProcessor):
    """Keep the same KVM object paths for both HANDOFF consumers."""

    def __init__(self, cores, clk_freq):
        super().__init__(
            switchable_cores={
                "start": [SimpleCore(cpu_type=CPUTypes.KVM, core_id=index,
                                     isa=ISA.X86) for index in range(len(cores))],
                "switch": cores,
            },
            starting_cores="start",
            clk_freq=clk_freq,
        )

    def incorporate_processor(self, board) -> None:
        super().incorporate_processor(board)
        board.set_mem_mode(MemMode.ATOMIC_NONCACHING)

    def switch(self, *, restored_before_first_tick: bool) -> None:
        if not restored_before_first_tick:
            raise RuntimeError("CPU takeover requires a restored HANDOFF before the first tick")
        self.switch_to_processor("switch")


class PayloadX86Board(X86Board):
    def __init__(self, *args, extra_kernel_args=(), **kwargs):
        self._cpu_microarch_kernel_args = tuple(extra_kernel_args)
        super().__init__(*args, **kwargs)

    @overrides(X86Board)
    def get_default_kernel_args(self):
        # The shared guest profile owns console selection, including removal.
        defaults = [arg for arg in super().get_default_kernel_args()
                    if not arg.startswith("console=")]
        return [*defaults, *self._cpu_microarch_kernel_args]

    @overrides(X86Board)
    def _pre_instantiate(self, full_system=None):
        root = super()._pre_instantiate(full_system=full_system)
        # RAM holes share controller timing but each physical range has its
        # own data backing. Register the actual backings for KVM/physmem.
        memory = self.get_memory()
        if self._run_inputs.capture_ftc:
            self.memories = memory.get_mem_interfaces()
        else:
            self.memories = [
                backing for ctrl in memory.get_memory_controllers()
                for backing in (ctrl.dram, *ctrl.range_backings)
            ]
        if self._run_inputs.workflow == "kernel" and not self._run_inputs.capture_ftc:
            from spr.marker import attach_markers
            observation = self._run_inputs.observation
            if self._run_inputs.capture_stats:
                root.eventq_stats = any(
                    name.startswith("eventq") for name in observation["events"]["global"]
                )
            self._roi_controllers.extend(attach_markers(self, self._run_inputs))
        kvm_cores = [
            core for core in self.get_processor()._all_cores()
            if core.is_kvm_core()
        ]
        # A HANDOFF restore takes over before KVM executes another tick.
        if self._run_inputs.restore_marker_handoff or len(kvm_cores) == 1:
            for core in kvm_cores:
                core.get_simobject().eventq_index = 0
            root.sim_quantum = 0
        else:
            from m5.ticks import fromSeconds
            run = self._run_inputs
            policy = run.model["platform"]["kvm"]
            if (policy["placement"] != "main_and_cpu0_shared"
                    or set(run.kvm_cpus) != os.sched_getaffinity(0)):
                raise ValueError("KVM placement differs from the CPU lease")
            # Queue 0 handles global events, queue i+1 serves guest CPU i.
            root.eventq_cpus = [run.kvm_cpus[0], *run.kvm_cpus]
            phase = "boot_us" if run.workflow == "boot" else "prepare_us"
            root.sim_quantum = fromSeconds(policy[phase] * 1e-6)
        return root

    def _setup_memory_ranges(self):
        size = self.get_memory().get_size()
        if size <= 3 * 2**30:
            return super()._setup_memory_ranges()
        ranges = [AddrRange(0, size=3 * 2**30),
                  AddrRange(4 * 2**30, size=size - 3 * 2**30)]
        self.get_memory().set_memory_range(ranges)
        self.mem_ranges = ranges + [AddrRange(0xC0000000, size=0x100000)]

    def _setup_io_devices(self):
        super()._setup_io_devices()
        ranges = self.get_memory().get_uninterleaved_range()[1:]
        if not ranges:
            return
        entries = [X86E820Entry(addr=e.addr, size=e.size, range_type=e.range_type)
                   for e in self.workload.e820_table.entries]
        entries += [X86E820Entry(addr=r.start, size=f"{r.size()}B", range_type=1)
                    for r in ranges]
        self.workload.e820_table.entries = entries
