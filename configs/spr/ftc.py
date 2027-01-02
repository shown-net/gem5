# SPDX-License-Identifier: BSD-3-Clause
"""Functional FTC board and producer for CPU's existing single-disk HANDOFF flow."""

from pathlib import Path

from gem5.components.cachehierarchies.classic.no_cache import NoCache
from gem5.components.memory.abstract_memory_system import AbstractMemorySystem
from gem5.components.processors.base_cpu_core import BaseCPUCore
from gem5.components.spr import apply_parameters, make_x86_mmu
from gem5.isas import ISA
from m5.objects import SimpleMemory, X86NonCachingSimpleCPU
from spr.model import load_yaml
from spr.runtime_board import HandoffProcessor, PayloadX86Board, guest_isa


class FunctionalRam(AbstractMemorySystem):
    """One backdoor-capable RAM per contiguous guest range, including high RAM."""

    def __init__(self, size):
        super().__init__()
        self._size = size

    def get_size(self):
        return self._size

    def set_memory_range(self, ranges):
        self.ram = [SimpleMemory(range=r, latency="0ns") for r in ranges]

    def get_uninterleaved_range(self):
        return [m.range for m in self.ram]

    def get_mem_interfaces(self):
        return self.ram

    def get_memory_controllers(self):
        return self.ram

    def get_mem_ports(self):
        return [(m.range, m.port) for m in self.ram]

    def incorporate_memory(self, board):
        pass


def build_model(run):
    platform = run.model["platform"]
    guest = platform["guest"]
    clock = platform["core_frequency"]
    defaults = load_yaml(run.tables / "microarchitecture.yaml")
    isa = guest_isa(platform, defaults["isa"])
    isa["tsc_frequency"] = platform["tsc_hz"]
    cores = []
    for index in range(run.num_cores):
        cpu = X86NonCachingSimpleCPU(
            cpu_id=index, width=1, simulate_inst_stalls=False,
            simulate_data_stalls=False,
        )
        # REP selects bulk accesses from resident translations. Keep the
        # functional geometry stable across changes to O3 timing parameters.
        cpu.mmu = make_x86_mmu({
            "itb": {"size": 256, "itlb_4k_ways": 8},
            "dtb": {"size": 96, "dtlb_4k_ways": 6},
            "stlb": {"size": 2048},
        })
        cores.append(BaseCPUCore(core=cpu, isa=ISA.X86))
    processor = HandoffProcessor(cores, clock)
    for core in processor._all_cores():
        cpu = core.get_simobject()
        if core.is_kvm_core():
            apply_parameters(cpu, defaults["kvm"])
        for thread_isa in cpu.isa:
            apply_parameters(thread_isa, isa)
    board = PayloadX86Board(
        extra_kernel_args=guest["kernel_args"], clk_freq=clock,
        processor=processor, memory=FunctionalRam(guest["memory_mib"] << 20),
        cache_hierarchy=NoCache(),
    )
    board.cache_line_size = defaults["system"]["cacheline_size"]
    board._run_inputs = run
    board._roi_controllers = []
    return board


def configure_observations(board, params):
    from m5 import options
    from m5.objects import FstCapture
    from m5.ftc_linux import scheduler_profile

    if (params.workflow != "kernel" or not params.restore_marker_handoff
            or params.takeover != "handoff" or params.capture_stats
            or params.stats_identity.get("window_scope") == "coordinator"):
        raise ValueError("FTC requires the v26 per-workload-core Marker HANDOFF")
    wrappers = board.get_processor()._switchable_cores["switch"]
    directory = Path(options.outdir).resolve() / "tao_trace"
    directory.mkdir(parents=True)
    profile = scheduler_profile(params.fs_kernel, str(board.workload.command_line))
    probes = board._roi_controllers
    for wrapper in wrappers:
        cpu = wrapper.get_simobject()
        cpu.ftc_probe = FstCapture(
            cpu=cpu, stage=params.ftc_stage, participant_count=len(wrappers) - 1,
            marker_start_pc=params.marker_start_pc,
            marker_end_pc=params.marker_end_pc,
            marker_complete_pc=params.marker_complete_pc,
            marker_exec_pc=params.marker_exec_pc,
            marker_copies=params.marker_copies,
            output_dir=str(directory), scheduler=profile,
        )
        probes.append(cpu.ftc_probe)

    def start(_controllers):
        for probe in probes:
            probe.startCapture()

    def complete(_controllers):
        if params.ftc_stage == "capture" and not (directory / "capture.journal").is_file():
            raise RuntimeError("CPU completed without sealing all FTC streams")

    return start, complete
