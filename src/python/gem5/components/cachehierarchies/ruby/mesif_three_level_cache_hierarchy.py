"""Three cache levels with one MESIF participant per core and a Garnet mesh."""

import math

from m5.objects import (
    BIPRP, DMASequencer, MessageBuffer, RubyCache, LRU3PLRU4RP, LRURP,
    QLRUH00M1R0U1RP, TreePLRURP,
    RubyDirectoryMemory, RubyPortProxy, RubySequencer, RubySystem,
    MemoryCommandScheduler,
    MESIF_Three_Level_Directory_Controller, MESIF_Three_Level_DMA_Controller,
    MESIF_Three_Level_L1Cache_Controller, MESIF_Three_Level_L2Cache_Controller,
    SrcClockDomain,
)

from ....coherence_protocol import CoherenceProtocol
from ....isas import ISA
from ...memory.ddr5_subchannel_memory import DDR5SubchannelMemory
from .abstract_ruby_cache_hierarchy import AbstractRubyCacheHierarchy
from ..abstract_three_level_cache_hierarchy import AbstractThreeLevelCacheHierarchy
from .topologies.four_router_tile_mesh import FourRouterTileMesh


class MESIFThreeLevelCacheHierarchy(AbstractRubyCacheHierarchy, AbstractThreeLevelCacheHierarchy):
    """One private participant per core and one shared participant per home."""

    def __init__(self, *, geometry, cache, network_parameters, uncore_clock):
        AbstractRubyCacheHierarchy.__init__(self)
        AbstractThreeLevelCacheHierarchy.__init__(
            self, **geometry, l3_size=cache["l3_size"], l3_assoc=cache["l3_assoc"]
        )
        self._cache = cache
        self._network_parameters = network_parameters
        self._uncore_clock = uncore_clock

    def get_coherence_protocol(self):
        return CoherenceProtocol.MESIF_THREE_LEVEL

    def _reset_version_numbers(self):
        # Versions are assigned from each local controller list below.
        pass

    def incorporate_cache(self, board):
        AbstractRubyCacheHierarchy.incorporate_cache(self, board)
        line_size = int(board.get_cache_line_size())
        index_bit = int(math.log2(line_size))
        if 1 << index_bit != line_size:
            raise ValueError("Cache line size must be a power of two")

        system = self.ruby_system = RubySystem()
        system.clk_domain = SrcClockDomain(
            clock=self._uncore_clock,
            voltage_domain=board.get_clock_domain().voltage_domain,
        )
        # Three MESIF traffic classes on each of two physical planes.
        system.number_of_virtual_networks = 6
        system.network = FourRouterTileMesh(system, self._network_parameters)
        network = system.network
        cache = self._cache
        system.track_offcore_lines = cache["track_offcore_lines"]
        tail = cache["l2_return_cycles"]
        if not 0 <= tail < cache["l2_data_response_cycles"]:
            raise ValueError("L2 return must be within the read latency")
        if cache["l2_instruction_response_cycles"] < 1:
            raise ValueError("Instruction responses need a positive latency")
        instruction_policy = {
            "lru": LRURP, "plru": TreePLRURP, "bip": BIPRP,
        }[cache["l1i_replacement"]]
        cores = board.get_processor().get_cores()
        core_clock = board.get_processor().get_clock_domain()
        self._l1_controllers = []

        for index, core in enumerate(cores):
            private = MESIF_Three_Level_L1Cache_Controller(
                version=index, ruby_system=system, clk_domain=core_clock,
                cluster_id=0, l2_select_num_banks=cache["num_l3_banks"],
                send_evictions=core.requires_send_evicts(),
                transitions_per_cycle=cache["private_transitions_per_cycle"],
                number_of_TBEs=cache["l1_tbe_capacity"],
                index_xor_shift1=cache["index_xor_shift1"],
                index_xor_shift2=cache["index_xor_shift2"],
                l2_data_latency=cache["l2_data_response_cycles"],
                l2_instruction_latency=cache["l2_instruction_response_cycles"],
                l2_return_latency=tail,
                l2_demand_miss_latency=cache["l2_demand_miss_cycles"],
                locked_refill_extra_latency=cache[
                    "locked_refill_extra_cycles"
                ],
                locked_upgrade_restart=cache["locked_upgrade_restart"],
                locked_acquire_restart=cache["locked_acquire_restart"],
                peer_read_data_extra_latency=cache[
                    "peer_read_data_extra_cycles"
                ],
                peer_instruction_extra_latency=cache[
                    "peer_instruction_extra_cycles"
                ],
                dirty_peer_data_extra_latency=cache[
                    "dirty_peer_data_extra_cycles"
                ],
                dirty_l1_read_response_interval=cache[
                    "dirty_l1_read_response_interval"
                ],
                clean_owner_read_ack_extra_latency=cache[
                    "clean_owner_read_ack_extra_cycles"
                ],
                peer_ownership_extra_latency=cache[
                    "peer_ownership_extra_cycles"
                ],
                memory_ownership_extra_latency=cache[
                    "memory_ownership_extra_cycles"
                ],
                clean_owner_forward_interval=cache[
                    "clean_owner_forward_interval"
                ],
                dirty_owner_forward_interval=cache[
                    "dirty_owner_forward_interval"
                ],
                ownership_response_burst=cache["ownership_response_burst"],
                memory_ownership_credits=cache["memory_ownership_credits"],
                memory_ownership_refill=cache["memory_ownership_refill"],
                memory_ownership_response_interval=cache[
                    "memory_ownership_response_interval"
                ],
                combined_ownership_response_interval=cache[
                    "combined_ownership_response_interval"
                ],
                resident_ownership_response_interval=cache[
                    "resident_ownership_response_interval"
                ],
                clean_ownership_response_interval=cache[
                    "clean_ownership_response_interval"
                ],
                dirty_ownership_response_interval=cache[
                    "dirty_ownership_response_interval"
                ],
            )
            private.Icache = RubyCache(
                size=self._l1i_size, assoc=self._l1i_assoc,
                start_index_bit=index_bit, is_icache=True,
                dataAccessLatency=cache["l1i_data_access_cycles"],
                instruction_return_interval=cache["l1i_return_interval"],
                replacement_policy=instruction_policy(),
                fill_stats_clock=core_clock, speculative_l1_lookup=True,
            )
            private.Dcache = RubyCache(
                size=self._l1d_size, assoc=self._l1d_assoc,
                start_index_bit=index_bit, dataAccessLatency=cache["l1d_data_access_cycles"],
                fill_capacity=cache["l1_fill_capacity"],
                read_fill_bank_capacity=cache["l1_read_fill_bank_capacity"],
                ordered_fill_reuse=cache["ordered_fill_reuse"],
                fill_reclaim_cycles=cache["fill_reclaim_cycles"],
                fill_reuse_cycles=cache["fill_reuse_cycles"],
                dirty_writeback_cycles=cache["l1_dirty_writeback_cycles"],
                private_read_bank_interval=cache["private_read_bank_interval"],
                private_read_queue_cycles=cache["private_read_queue_cycles"],
                private_read_burst=cache["private_read_burst"],
                private_read_overlap_slots=cache["private_read_overlap_slots"],
                fill_install_bytes_per_cycle=cache["l1_refill_bytes_per_cycle"],
                fill_stats_clock=core_clock, speculative_l1_lookup=True,
                replacement_policy=LRU3PLRU4RP(),
            )
            private.L2cache = RubyCache(
                size=self._l2_size, assoc=self._l2_assoc,
                start_index_bit=index_bit, fill_capacity=cache["l2_fill_capacity"],
                ordered_read_capacity=cache["ordered_offcore_read_capacity"],
                read_reclaim_cycles=cache["offcore_read_reclaim_cycles"],
                fill_stats_clock=core_clock,
                replacement_policy=QLRUH00M1R0U1RP(),
            )
            private.sequencer = RubySequencer(
                ip_prefetch_depth=cache["ip_prefetch_depth"],
                stream_prefetch_depth=cache["stream_prefetch_depth"],
                dcu_prefetch=cache["dcu_prefetch"],
                adjacent_prefetch=cache["adjacent_prefetch"],
                version=index, dcache=private.Dcache, icache=private.Icache,
                clk_domain=core_clock,
                ruby_system=system, data_fill_response_width=cache["l1_fill_response_width"],
                data_request_return_width=cache["l1_request_return_width"],
                max_outstanding_requests=cache["sequencer_max_outstanding_requests"],
            )
            if board.has_io_bus():
                private.sequencer.connectIOPorts(board.get_io_bus())
            core.connect_icache(private.sequencer.in_ports)
            core.connect_dcache(private.sequencer.in_ports)
            core.connect_walker_ports(private.sequencer.in_ports, private.sequencer.in_ports)
            if board.get_processor().get_isa() == ISA.X86:
                core.connect_interrupt(private.sequencer.interrupt_out_port,
                                       private.sequencer.in_ports)
            else:
                core.connect_interrupt()
            private.mandatoryQueue = MessageBuffer()
            for name in ("requestToL2", "responseToL2", "unblockToL2"):
                buffer = MessageBuffer()
                if name == "requestToL2":
                    buffer.buffer_size = cache["request_queue_entries"]
                buffer.out_port = network.in_port
                setattr(private, name, buffer)
            private.L2cache.request_queue = private.requestToL2
            for name in ("requestFromL2", "responseFromL2"):
                buffer = MessageBuffer()
                buffer.in_port = network.out_port
                setattr(private, name, buffer)
            self._l1_controllers.append(private)

        self._l3_controllers = []
        # Bimodal insertion protects resident lines from one-touch scans.
        insertion = cache["l3_mru_insertion_pct"]
        for index in range(cache["num_l3_banks"]):
            home = MESIF_Three_Level_L2Cache_Controller(
                version=index, ruby_system=system, clk_domain=system.clk_domain,
                cluster_id=0, transitions_per_cycle=cache["home_transitions_per_cycle"],
                number_of_TBEs=cache["l2_tbe_capacity"],
                resident_data_extra_latency=cache[
                    "l3_resident_data_extra_cycles"
                ],
                demand_miss_latency=cache["l3_demand_miss_cycles"],
                prefetch_return_extra_latency=cache["l2_prefetch_return_extra_cycles"],
                victim_return_latency=cache["victim_return_cycles"],
                victim_bypass=True,
                insertion_pct=insertion,
                memory_getx_return_latency=cache["memory_getx_return_cycles"],
                absent_flush_extra_latency=cache[
                    "absent_flush_extra_cycles"
                ],
                flush_reply_latency=cache["flush_reply_cycles"],
                dirty_flush_upload_latency=cache["dirty_flush_upload_cycles"],
                stream_full_credit_latency=cache["stream_full_credit_cycles"],
                stream_partial_credit_latency=cache["stream_partial_credit_cycles"],
                stream_full_upload_latency=cache["stream_full_upload_cycles"],
                stream_partial_upload_latency=cache["stream_partial_upload_cycles"],
                stream_fence_return_latency=cache["stream_fence_return_cycles"],
            )
            home.L2cache = RubyCache(
                size=self._l3_size, assoc=self._l3_assoc, start_index_bit=index_bit,
                index_divisor=cache["num_l3_banks"],
                index_xor_shift1=cache["index_xor_shift1"],
                index_xor_shift2=cache["index_xor_shift2"],
                replacement_policy=BIPRP(btp=insertion),
                sf_num_sets=cache["sf_num_sets"], sf_assoc=cache["sf_assoc"],
                llc_requestor_count=len(cores),
                home_local_ddr=isinstance(board.get_memory(), DDR5SubchannelMemory),
            )
            home.writebackReady = MessageBuffer(buffer_size=cache["l2_tbe_capacity"])
            for name in ("DirRequestFromL2Cache", "L1RequestFromL2Cache",
                         "responseFromL2Cache"):
                buffer = MessageBuffer()
                buffer.out_port = network.in_port
                setattr(home, name, buffer)
            for name in ("unblockToL2Cache", "L1RequestToL2Cache", "responseToL2Cache"):
                buffer = MessageBuffer()
                buffer.in_port = network.out_port
                setattr(home, name, buffer)
            self._l3_controllers.append(home)

        # Multiple ranges can terminate at one physical port. Give that
        # port one lane, irrespective of the number of holes in memory.
        interface = cache["memory_interface"]
        channels = board.get_memory()._num_channels
        width = interface["channels"]
        if width < 1 or channels % width:
            raise ValueError("sharing groups must divide the memory ports")
        system.memory_interfaces = [
            MemoryCommandScheduler(
                channels=width, interval=interface["interval"],
                response_cycles=interface["response_cycles"],
                clk_domain=system.clk_domain,
            )
            for _ in range(channels // width)
        ]
        directories = {}
        for mem_range, port in board.get_mem_ports():
            key = id(port)
            if key in directories:
                directories[key].addr_ranges = [*directories[key].addr_ranges, mem_range]
                continue
            directory = MESIF_Three_Level_Directory_Controller(
                version=len(directories), ruby_system=system, clk_domain=system.clk_domain,
                addr_ranges=[mem_range], directory=RubyDirectoryMemory(block_size=line_size),
                memory_out_port=port,
                memory_scheduler=system.memory_interfaces[len(directories) // width],
            )
            for name in ("requestToDir", "responseToDir"):
                buffer = MessageBuffer()
                buffer.in_port = network.out_port
                setattr(directory, name, buffer)
            directory.responseFromDir = MessageBuffer()
            directory.responseFromDir.out_port = network.in_port
            directory.requestToMemory = MessageBuffer(
                buffer_size=interface["request_depth"]
            )
            directory.responseFromMemory = MessageBuffer(
                buffer_size=interface["response_depth"]
            )
            directories[key] = directory
        if len(directories) != channels:
            raise ValueError("one directory per physical memory port required")
        self._directory_controllers = list(directories.values())

        self._dma_controllers = []
        for index, port in enumerate(board.get_dma_ports() if board.has_dma_ports() else []):
            dma = MESIF_Three_Level_DMA_Controller(
                version=index, ruby_system=system, clk_domain=system.clk_domain,
                dma_sequencer=DMASequencer(version=index, in_ports=port, ruby_system=system),
            )
            dma.mandatoryQueue = MessageBuffer()
            dma.responseFromDir = MessageBuffer(ordered=True)
            dma.responseFromDir.in_port = network.out_port
            dma.requestToDir = MessageBuffer()
            dma.requestToDir.out_port = network.in_port
            self._dma_controllers.append(dma)

        system.num_of_sequencers = len(cores) + len(self._dma_controllers)
        system.l1_controllers = self._l1_controllers
        system.l3_controllers = self._l3_controllers
        system.directory_controllers = self._directory_controllers
        if self._dma_controllers:
            system.dma_controllers = self._dma_controllers
        network.connectControllers([self._l1_controllers], self._l3_controllers,
                                   self._directory_controllers, self._dma_controllers,
                                   channels=board.get_memory()._num_channels)
        network.setup_buffers()
        system.sys_port_proxy = RubyPortProxy(ruby_system=system)
        board.connect_system_port(system.sys_port_proxy.in_ports)
