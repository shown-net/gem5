# Copyright (c) 2007 The Hewlett-Packard Development Company
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

from m5.objects.BaseTLB import BaseTLB
from m5.objects.ClockedObject import ClockedObject
from m5.SimObject import SimObject
from m5.params import *
from m5.proxy import *


class X86PagingStructureCache(SimObject):
    type = "X86PagingStructureCache"
    cxx_class = "gem5::X86ISA::PagingStructureCache"
    cxx_header = "arch/x86/paging_structure_cache.hh"


class X86PagetableWalker(ClockedObject):
    type = "X86PagetableWalker"
    cxx_class = "gem5::X86ISA::Walker"
    cxx_header = "arch/x86/pagetable_walker.hh"

    port = RequestPort("Port for the hardware table walker")
    system = Param.System(Parent.any, "system object")
    num_squash_per_cycle = Param.Unsigned(
        4, "Number of outstanding walks that can be squashed per cycle"
    )
    max_active_walks = Param.Unsigned(1, "Concurrent timing page walks")
    slot_reuse_latency = Param.Cycles(
        0, "Delay from timing walk completion to accepting another leader"
    )
    adjacent_issue_cycles = Param.Cycles(
        0, "Delay before an adjacent probe can claim a walk slot"
    )
    adjacent_fill_cycles = Param.Cycles(
        0, "Delay from an adjacent walk's shared fill to the data TLB"
    )
    paging_structure_cache = Param.X86PagingStructureCache(NULL, "Optional shared virtual-prefix cache")
    prefix_hit_latency = Param.Cycles(1, "Upper-prefix hit service latency")
    prefix_replay_width = Param.Unsigned(
        0, "Demand translations checked per cycle by prefix replay, zero disables"
    )
    pte_response_latency = Param.Cycles(
        0, "PTE read response processing before the next walk step"
    )
    root_response_latency = Param.Cycles(
        0, "Extra processing at a memory PML4 response after a prefix miss"
    )
    accessed_assist_cycles = Param.Cycles(
        0, "Serialized microcode service for a clear data leaf Accessed bit"
    )
    confirm_data_fault = Param.Bool(
        False, "Recheck a non-present user data translation at the ROB head"
    )
    entry_check_cycles = Param.Cycles(
        0, "Service per serialized privilege-entry write check, zero disables"
    )
    page_fault_guard_cycles = Param.Cycles(
        0, "Additional first check occupancy on page-fault entry"
    )


class X86TLB(BaseTLB):
    type = "X86TLB"
    cxx_class = "gem5::X86ISA::TLB"
    cxx_header = "arch/x86/tlb.hh"

    size = Param.Unsigned(64, "TLB size")
    itlb_4k_ways = Param.Unsigned(0, "4K instruction TLB ways; zero uses fully associative replacement")
    itlb_4k_reuse_cycles = Param.Cycles(
        0, "Additional STLB hit delay when all ITLB ways are protected"
    )
    dtlb_4k_ways = Param.Unsigned(0, "4K data TLB ways; zero uses fully associative replacement")
    shared_domains = Param.Bool(False, "SPR shared TLB with folded 4 KiB sets")
    split_l1 = Param.Bool(False, "First-level page-size and data-access replacement domains")
    store_4k_extra_cycles = Param.Cycles(
        0, "Additional delay until a 4 KiB demand-write STLB fill is reusable"
    )
    store_4k_forward_cycles = Param.Cycles(
        0, "Lead of the original 4 KiB write response over store TLB reuse"
    )
    adjacent_entries = Param.Unsigned(
        0, "Directional 4 KiB translation probe entries (0 disables)"
    )
    adjacent_observations = Param.Unsigned(
        0, "Per-cycle bounds for adjacent probes and live evictions (0 unlimited)"
    )
    adjacent_pair_cycles = Param.Cycles(
        0, "Minimum cycles from the first line to a match for ungrouped reads"
    )
    load_walk_tail = Param.Cycles(
        0, "Cycles a new read probe can observe a concurrent 4 KiB fill"
    )
    stlb_read_probes = Param.Unsigned(
        0, "Independent same-page read probes per edge (0 unlimited)"
    )
    next_level_hit_latency = Param.Cycles(7, "Modeled next-level TLB hit latency")
    next_level_miss_latency = Param.Cycles(
        0, "Modeled next-level TLB miss determination before starting a walk"
    )
    system = Param.System(Parent.any, "system object")
    walker = Param.X86PagetableWalker(
        X86PagetableWalker(), "page table walker"
    )
