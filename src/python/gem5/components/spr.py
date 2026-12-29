# SPDX-License-Identifier: BSD-3-Clause
"""Install resolved Sapphire Rapids parameters on gem5 components."""

import re

from m5.objects import X86MMU, X86TLB, X86PagingStructureCache
from m5.proxy import Parent
from m5.util.convert import toFrequency

from gem5.components.cachehierarchies.ruby.mesif_three_level_cache_hierarchy import (
    MESIFThreeLevelCacheHierarchy,
)
from gem5.components.memory.memory import ChanneledMemory
from gem5.components.memory.ddr5_subchannel_memory import DDR5SubchannelMemory
from gem5.components.processors.cpu_types import CPUTypes
from m5 import spr_instructions


_UNITS = {
    "B": 1,
    "KiB": 1024,
    "MiB": 1024**2,
    "GiB": 1024**3,
}


def memory_size_bytes(value: str) -> int:
    match = re.fullmatch(r"([0-9]+)(B|KiB|MiB|GiB)", value)
    if match is None:
        raise ValueError(f"unsupported binary memory size: {value}")
    return int(match.group(1)) * _UNITS[match.group(2)]


def per_bank_l3_size(
    total_size: str, banks: int
) -> str:
    """Translate the validated aggregate capacity into a per-bank size."""
    return f"{memory_size_bytes(total_size) // banks}B"


def apply_parameters(obj, parameters):
    """Apply native SimObject field names while retaining object connections."""
    for name, value in parameters.items():
        if isinstance(value, dict):
            child = obj[int(name)] if isinstance(obj, list) else getattr(obj, name)
            apply_parameters(child, value)
        else:
            setattr(obj, name, value)


def apply_o3_parameters(cpu, parameters):
    """Build object-valued fields, then apply the connected O3 tree."""
    from m5.objects import ResultPathRule

    fields = dict(parameters)
    if "branchPred" in fields:
        apply_branch_parameters(cpu.branchPred, fields.pop("branchPred"))
    if "resultForwarding" in fields:
        forwarding = dict(fields["resultForwarding"])
        if "paths" in forwarding:
            forwarding["paths"] = [ResultPathRule(**rule) for rule in forwarding["paths"]]
        fields["resultForwarding"] = forwarding
    apply_parameters(cpu, fields)


def apply_branch_parameters(predictor, parameters):
    """Construct replacement policies for configured BTB levels."""
    from gem5.components.cachehierarchies.ruby.abstract_ruby_cache_hierarchy import (
        configured_replacement_policy,
    )

    fields = dict(parameters)
    if "btb" in fields:
        btb = dict(fields["btb"])
        if "levels" in btb:
            levels = {}
            for index, settings in btb["levels"].items():
                level = dict(settings)
                if "replacement_policy" in level:
                    policy = configured_replacement_policy(
                        level.pop("replacement_policy")
                    )
                    # Cache policies default to Parent.assoc. BTBLevel
                    # exposes its number of ways as associativity.
                    if hasattr(policy, "num_ways"):
                        policy.num_ways = Parent.associativity
                    level["replPolicy"] = policy
                levels[index] = level
            btb["levels"] = levels
        fields["btb"] = btb
    apply_parameters(predictor, fields)


def apply_execution_services(pool, services):
    """Bind the configured ports and timing to ISA action service names."""
    from m5.objects import InstructionService

    pool.instructionServices = [
        InstructionService(service=name, **values)
        for name, values in services.items()
    ]


def make_x86_mmu(parameters):
    mmu = X86MMU()
    mmu.stlb = X86TLB(entry_type="unified", shared_domains=True)
    mmu.pagingStructureCache = X86PagingStructureCache()
    for tlb in (mmu.itb, mmu.dtb):
        tlb.split_l1 = True
        tlb.next_level = mmu.stlb
        tlb.walker.paging_structure_cache = mmu.pagingStructureCache
    apply_parameters(mmu, parameters)
    mmu.dtb.walker.confirm_data_fault = True
    return mmu


def configure_cores(cores, values, isa_values):
    """Apply the same instruction bindings to all detailed CPUs."""
    services, actions = spr_instructions.resolve(
        values["execution"]["services"], values["families"], values["instructions"])
    detailed = []
    for core in cores:
        cpu = core.get_simobject()
        if not core.is_kvm_core():
            cpu.mmu = make_x86_mmu(values["mmu"])
        if core.get_type() == CPUTypes.O3:
            apply_o3_parameters(cpu, values["o3"])
            apply_execution_services(cpu.executionFUPool, services)
            detailed.append(cpu)
            # SPR learns a missing return site even on a correct RAS hit.
            cpu.branchPred.installRasSites = True
        if core.is_kvm_core():
            # KVM uses monotonic elapsed time with the host's dynamic frequency.
            apply_parameters(cpu, values["kvm"])
        for cpu_isa in cpu.isa:
            apply_parameters(cpu_isa, isa_values)
    if detailed:
        spr_instructions.install(detailed, actions)


def make_cache(values):
    cache_values = dict(values["cache"])
    geometry = cache_values.pop("geometry")
    # Only these private-controller delays use the core clock. Keep
    # turnaround and successive response reservations independent.
    hz = toFrequency(values["system"]["sys_clock"])
    for field in (
        "peer_read_data_extra_cycles",
        "peer_ownership_extra_cycles",
        "memory_ownership_extra_cycles",
        "clean_ownership_response_interval",
        "dirty_ownership_response_interval",
        "memory_ownership_response_interval",
    ):
        name = field.removesuffix("_cycles") + "_ps"
        fixed_ps = cache_values.pop(name, 0)
        if fixed_ps < 0:
            raise ValueError(f"{name} cannot be negative")
        if fixed_ps:
            cache_values[field] += round(fixed_ps * hz / 1e12)
    cache_values["l3_size"] = per_bank_l3_size(
        cache_values["l3_size"], cache_values["num_l3_banks"])
    return MESIFThreeLevelCacheHierarchy(
        geometry=geometry, cache=cache_values, uncore_clock=values["system"]["uncore_clock"],
        network_parameters=values["network"],
    )

def ruby_memory(params, parameters: dict) -> ChanneledMemory:
    memory = DDR5SubchannelMemory(
        params.memory_channels,
        params.memory_interleaving_size,
        size=params.mem_size,
    )
    offsets = parameters["refresh_offsets"]
    if len(offsets) != params.memory_channels:
        raise ValueError("Expected one refresh offset per subchannel")
    for channel, controller in enumerate(memory.get_memory_controllers()):
        apply_parameters(controller, parameters["mem_ctrl"])
        controller.dram.addr_mapping = "Spr8457C"
        controller.dram.page_policy = "close"
        controller.dram.refresh_offset = offsets[channel]
    return memory
