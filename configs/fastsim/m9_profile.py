# SPDX-License-Identifier: BSD-3-Clause
"""Export the instantiated v26 SPR source geometry and timing for M9."""

import hashlib
import json
from pathlib import Path


def _uniform(objects, convert, label):
    values = [convert(obj) for obj in objects]
    if not values or any(value != values[0] for value in values[1:]):
        raise ValueError(f"missing or heterogeneous SPR {label}")
    return values[0]


def _ints(obj, names):
    return {name: int(getattr(obj, name)) for name in names.split()}


def _clock_period(domain):
    if domain.type == "DerivedClockDomain":
        return int(domain.clk_divider) * _clock_period(domain.clk_domain)
    if domain.type != "SrcClockDomain" or len(domain.clock) != 1:
        raise ValueError(f"unsupported SPR clock domain: {domain.path()}")
    return domain.clock[0].getValue()


def _cache_row(array, line_bytes):
    capacity, ways = int(array.size), int(array.assoc)
    if capacity <= 0 or ways <= 0 or capacity % (ways * line_bytes):
        raise ValueError(f"invalid SPR cache capacity: {array.path()}")
    policy = array.replacement_policy
    if policy.type == "QLRUH00M1R0U1RP":
        name = "qlru_h00_m1_r0_u1"
        if bool(policy.last_invalid):
            name += "_last_invalid"
    elif policy.type == "LRURP":
        name = "lru"
    elif policy.type == "TreePLRURP":
        name = "tree_plru"
    else:
        raise ValueError(f"unsupported SPR cache replacement policy: {policy.type}")
    return dict(
        size_b=capacity,
        assoc=ways,
        line_b=line_bytes,
        sets=capacity // (ways * line_bytes),
        policy=name,
        **_ints(
            array,
            "start_index_bit index_divisor index_xor_shift1 index_xor_shift2",
        ),
    )


def _bounds(address_range):
    return (int(address_range.start), int(address_range.end))


def _power_of_two(value):
    return value > 0 and not value & (value - 1)


def _memory_row(controller):
    dram = controller.dram
    burst_bits = (
        int(dram.burst_length)
        * int(dram.device_bus_width)
        * int(dram.devices_per_rank)
    )
    if burst_bits <= 0 or burst_bits % 8:
        raise ValueError(f"invalid SPR DRAM burst: {controller.path()}")
    timing = (
        "tCK tRCD tRCD_WR tCL tCWL tRP tRAS tBURST tBURST_MIN tBURST_MAX "
        "tWR tRTP tWTR tWTR_L tRTW tRRD tRRD_L tCCD_L tCCD_L_WR "
        "tRFC tREFI tXAW tCS"
    )
    return dict(
        model=dram.type,
        banks_per_channel=int(dram.banks_per_rank) * int(dram.ranks_per_channel),
        row_size_b=int(dram.device_rowbuffer_size) * int(dram.devices_per_rank),
        burst_b=burst_bits // 8,
        queue_window=int(dram.read_buffer_size),
        addr_mapping=str(dram.addr_mapping),
        page_policy=str(dram.page_policy),
        mem_sched_policy=str(controller.mem_sched_policy),
        timing_ticks={name: getattr(dram, name).getValue() for name in timing.split()},
        static_frontend_latency_ticks=controller.static_frontend_latency.getValue(),
        static_backend_latency_ticks=controller.static_backend_latency.getValue(),
        **_ints(
            dram,
            "banks_per_rank ranks_per_channel bank_groups_per_rank "
            "read_buffer_size write_buffer_size activation_limit max_accesses_per_row",
        ),
        **_ints(
            controller,
            "write_high_thresh_perc write_low_thresh_perc "
            "min_reads_per_switch min_writes_per_switch",
        ),
    )


def _memory(memory, line_bytes):
    if type(memory).__name__ != "DDR5SubchannelMemory":
        raise ValueError("M9 requires SPR DDR5 subchannels")
    controllers = list(memory.get_memory_controllers())
    row = _uniform(controllers, _memory_row, "DDR5 controllers")
    ranges = [_bounds(region) for region in memory.get_uninterleaved_range()]
    count = len(controllers)
    mask_bits = (count - 1).bit_length()
    if not ranges or count != 1 << mask_bits:
        raise ValueError("unsupported SPR DDR5 range or channel population")
    masks = [line_bytes << bit for bit in range(mask_bits)]
    for channel, controller in enumerate(controllers):
        parts = controller.dram.channel_ranges
        if ([_bounds(part) for part in parts] != ranges
                or any(part.intlvMatch != channel or part.masks != masks
                       for part in parts)):
            raise ValueError(f"unsupported SPR DDR5 channel map at channel {channel}")
    size = int(memory.get_size())
    if sum(end - start for start, end in ranges) != size:
        raise ValueError("SPR DDR5 ranges do not cover configured RAM")
    gib = 1 << 30
    memory_layout = None
    if ranges == [(0, size)]:
        memory_layout = "contiguous"
    elif ranges == [(0, 3 * gib), (4 * gib, size + gib)]:
        memory_layout = "x86-low3g-high4g-shared-v1"
    return dict(
        row,
        size_b=size,
        num_channels=count,
        memory_layout=memory_layout,
        interleaving_size_b=line_bytes,
        channel_interleave_masks=masks,
        physical_ranges=[dict(start=start, size=end - start) for start, end in ranges],
        controllers_shared_across_ranges=len(ranges) > 1,
    )


def _fastsim_geometry(cache, memory):
    unsupported = []
    config = {}
    for level, row in cache.items():
        prefix = "cache." + ("llc" if level == "l3" else level)
        config.update({
            f"{prefix}.size": row["size_b"],
            f"{prefix}.associativity": row["assoc"],
            f"{prefix}.line_size": row["line_b"],
        })
        shifts = [row[f"index_xor_shift{index}"] for index in (1, 2)]
        if level == "l3":
            config.update({
                f"{prefix}.indexing": "spr-xor-modulo-v1",
                f"{prefix}.index_xor_shift1": shifts[0],
                f"{prefix}.index_xor_shift2": shifts[1],
                "uncore.cha_count": row["num_banks"],
                "uncore.cha_xor_hash": False,
            })
        elif any(shifts):
            unsupported.append(f"{level}_xor_indexing")
    if memory["memory_layout"] is None:
        unsupported.append("dram_physical_ranges")
    if memory["addr_mapping"] != "RoRaBaCoCh":
        unsupported.append("dram_address_mapping")
    if memory["burst_b"] != memory["interleaving_size_b"]:
        unsupported.append("dram_burst_to_cache_line_geometry")
    ranks, banks, groups, row_bytes = (
        memory[name] for name in (
            "ranks_per_channel", "banks_per_rank", "bank_groups_per_rank", "row_size_b"
        )
    )
    if (not all(_power_of_two(value) for value in (ranks, banks, groups, row_bytes))
            or groups > banks or row_bytes < memory["burst_b"]):
        unsupported.append("dram_row_rank_bank_geometry")
    config.update({
        "dram.memory_layout": memory["memory_layout"],
        "dram.size": memory["size_b"],
        "dram.channels": memory["num_channels"],
        # The established FastSim setting names the banks in each rank.
        "dram.banks_per_channel": banks,
        "dram.ranks_per_channel": ranks,
        "dram.bank_groups_per_rank": groups,
        "dram.row_bytes": row_bytes,
    })
    return dict(
        representable=not unsupported,
        unsupported=unsupported,
        scope="cache and DRAM addressing",
        config=config if not unsupported else None,
    )


def _tlbs(cpu):
    mmu = cpu.mmu
    return dict(
        itlb=dict(
            entries=int(mmu.itb.size),
            assoc=int(mmu.itb.itlb_4k_ways) or int(mmu.itb.size),
            next_level_hit_latency=int(mmu.itb.next_level_hit_latency),
        ),
        dtlb=dict(
            entries=int(mmu.dtb.size),
            assoc=int(mmu.dtb.dtlb_4k_ways) or int(mmu.dtb.size),
            split_l1=bool(mmu.dtb.split_l1),
            pair_replacement=bool(mmu.dtb.dtlb_4k_pair_replacement),
            next_level_hit_latency=int(mmu.dtb.next_level_hit_latency),
        ),
        stlb=dict(
            entries=int(mmu.stlb.size),
            assoc=8 if bool(mmu.stlb.shared_domains) else int(mmu.stlb.size),
            shared_domains=bool(mmu.stlb.shared_domains),
        ),
    )


def _cpu(cpu):
    return dict(
        _ints(
            cpu,
            "fetchWidth decodeWidth renameWidth dispatchWidth issueWidth commitWidth "
            "numROBEntries LQEntries SQEntries numThreads numPhysIntRegEntries "
            "numPhysFloatRegEntries numPhysFloatWideEntries cacheLoadPorts "
            "cacheStorePorts loadCompletionWidth committedStoreLineCapacity",
        ),
        shared_iq=_ints(
            cpu.sharedIQ, "numEntries vectorEntries loadEntries storeDataEntries"
        ),
        early_store_prepare=bool(cpu.earlyStorePrepare),
        retired_store_prepare=bool(cpu.retiredStorePrepare),
        clock_period_ticks=_clock_period(cpu.clk_domain),
    )


def write_profile(path, board, capture_cores, *, config_ini=None):
    """Write a profile from the instantiated board before its capture starts."""
    from _m5.core import getClockFrequency

    hierarchy = board.get_cache_hierarchy()
    protocol = hierarchy.get_coherence_protocol().value
    if protocol != "MESIF_Three_Level":
        raise ValueError(f"M9 requires SPR MESIF, got {protocol}")
    cpus = [core.get_simobject() for core in capture_cores]
    ruby = hierarchy.ruby_system
    private, homes = list(ruby.l1_controllers), list(ruby.l3_controllers)
    cpu_ids = [int(cpu.cpu_id) for cpu in cpus]
    controller_ids = [int(obj.version) for obj in private]
    if (controller_ids != list(range(len(private))) or
            cpu_ids not in (controller_ids, controller_ids[1:])):
        raise ValueError("M9 requires a private MESIF controller for each participant CPU")
    private = [private[cpu_id] for cpu_id in cpu_ids]
    if [int(obj.version) for obj in homes] != list(range(len(homes))):
        raise ValueError("M9 requires dense LLC home IDs")
    line_bytes = int(board.get_cache_line_size())
    bank_bit = line_bytes.bit_length() - 1
    if line_bytes <= 0 or line_bytes != 1 << bank_bit:
        raise ValueError("SPR cache line size must be a power of two")

    banks = len(homes)
    select = _uniform(
        private,
        lambda ctrl: _ints(
            ctrl,
            "l2_select_num_banks cluster_id index_xor_shift1 index_xor_shift2",
        ),
        "LLC selectors",
    )
    cache = {
        level: _uniform(
            [getattr(controller, name) for controller in owners],
            lambda array: _cache_row(array, line_bytes),
            level,
        )
        for level, owners, name in (
            ("l1d", private, "Dcache"),
            ("l1i", private, "Icache"),
            ("l2", private, "L2cache"),
            ("l3", homes, "L2cache"),
        )
    }
    for level, row in cache.items():
        row["num_banks"] = banks if level == "l3" else 1
        if (row["start_index_bit"] != bank_bit
                or row["index_divisor"] != row["num_banks"]):
            raise ValueError(f"unsupported SPR index map at {level}")
    llc = cache["l3"]
    fold = [select[f"index_xor_shift{index}"] for index in (1, 2)]
    if (select["l2_select_num_banks"] != banks or select["cluster_id"] != 0
            or fold != [llc[f"index_xor_shift{index}"] for index in (1, 2)]):
        raise ValueError("SPR LLC routing and cache indexing maps disagree")
    llc["bank_size_b"] = llc["size_b"]
    llc["size_b"] *= banks
    llc["bank_mapping"] = dict(
        line_address_low_bit=bank_bit,
        xor_shifts=fold,
        bank_rule="folded_line % bank_count",
        set_rule="(folded_line // bank_count) % sets_per_bank",
    )

    memory = _memory(board.get_memory(), line_bytes)
    cpu = _uniform(cpus, _cpu, "detailed CPU geometry")
    tlb = _uniform(cpus, _tlbs, "TLB geometry")
    pwc = _uniform(
        cpus, lambda core: int(core.mmu.pagingStructureCache.entriesPerLevel),
        "paging structure cache",
    )
    ticks = getClockFrequency()
    profile = dict(
        schema_version=2,
        source="v26 SPR instantiated SimObjects",
        core=dict(
            isa="X86",
            num_cores=len(cpus),
            freq_ghz=ticks / cpu["clock_period_ticks"] / 1e9,
            ticks_per_second=ticks,
            sq_entries=cpu["SQEntries"],
        ),
        native_cpu=cpu,
        cache=cache,
        tlb=tlb,
        page_walker=dict(
            pwc_entries_per_level=pwc,
            itlb_max_active_walks=_uniform(
                cpus, lambda core: int(core.mmu.itb.walker.max_active_walks),
                "ITLB page walker",
            ),
            dtlb_max_active_walks=_uniform(
                cpus, lambda core: int(core.mmu.dtb.walker.max_active_walks),
                "DTLB page walker",
            ),
        ),
        mshr=dict(
            l1d_entries=_uniform(
                private,
                lambda ctrl: int(ctrl.Dcache.fill_capacity),
                "L1D fill capacity",
            ),
            l2_entries=_uniform(
                private,
                lambda ctrl: int(ctrl.L2cache.fill_capacity),
                "L2 fill capacity",
            ),
            l3_entries=_uniform(
                homes, lambda ctrl: int(ctrl.number_of_TBEs), "LLC TBE capacity"
            ),
        ),
        coherence=dict(
            protocol=protocol,
            uncore_clock_period_ticks=_clock_period(ruby.clk_domain),
            private=_uniform(
                private,
                lambda ctrl: _ints(
                    ctrl,
                    "request_latency response_latency l2_data_latency "
                    "transitions_per_cycle",
                ),
                "MESIF private service",
            ),
            home=_uniform(
                homes, lambda ctrl: _ints(ctrl, "transitions_per_cycle"), "MESIF home"
            ),
        ),
        dram=memory,
        fastsim_geometry=_fastsim_geometry(cache, memory),
    )
    if config_ini is not None:
        profile["source_config_sha256"] = hashlib.sha256(
            Path(config_ini).read_bytes()
        ).hexdigest()
    Path(path).write_text(
        json.dumps(profile, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
