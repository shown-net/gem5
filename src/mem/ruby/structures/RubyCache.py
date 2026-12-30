# -*- mode:python -*-

# Copyright (c) 2026 Arm Limited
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
# Copyright (c) 2009 Advanced Micro Devices, Inc.
# All rights reserved.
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

from m5.objects.ReplacementPolicies import *
from m5.params import *
from m5.proxy import *
from m5.SimObject import SimObject
from m5.util.pybind import PyBindMethod


class RubyCache(SimObject):
    type = "RubyCache"
    cxx_class = "gem5::ruby::CacheMemory"
    cxx_header = "mem/ruby/structures/CacheMemory.hh"

    cxx_exports = [
        PyBindMethod("flushEntries"),
    ]

    size = Param.MemorySize("capacity in bytes")
    assoc = Param.Int("")
    replacement_policy = Param.BaseReplacementPolicy(TreePLRURP(), "")
    start_index_bit = Param.Int(6, "index start, default 6 for 64-byte line")
    index_divisor = Param.Unsigned(
        1, "Divide the line address by the slice count"
    )
    index_xor_shift1 = Param.Unsigned(0, "First line-address XOR shift; zero disables")
    index_xor_shift2 = Param.Unsigned(0, "Second line-address XOR shift; zero disables")
    sf_num_sets = Param.Unsigned(
        0, "Bounded snoop-filter sets; zero disables the optional filter"
    )
    sf_assoc = Param.Unsigned(
        0, "Bounded snoop-filter ways per set; zero disables the optional filter"
    )
    llc_requestor_count = Param.Unsigned(
        0, "Private-cache requestors tracked by shared LLC lookup statistics"
    )
    home_local_ddr = Param.Bool(
        False, "Home routes cacheable memory requests exclusively to local DDR"
    )
    is_icache = Param.Bool(False, "is instruction only cache")
    block_size = Param.MemorySize(
        "0B", "block size in bytes. 0 means default RubyBlockSize"
    )
    fill_capacity = Param.Unsigned(
        0, "Maximum outstanding fill credits, zero disables the limit"
    )
    ordered_read_capacity = Param.Unsigned(
        7, "Private L2 demand read positions per line parity"
    )
    read_reclaim_cycles = Param.Unsigned(
        1, "Core cycles to reclaim an out-of-order response position"
    )
    write_fill_capacity = Param.Unsigned(
        0, "Candidate bound on write-initiated L0 fills; zero disables it"
    )
    read_fill_bank_capacity = Param.Unsigned(
        0, "MESIF read-initiated fill credits per line parity, zero disables"
    )
    ordered_fill_reuse = Param.Bool(
        False, "Return read fill positions in allocation order within each bank"
    )
    fill_reclaim_cycles = Param.Unsigned(
        0, "Reclaim returned read slots after N core cycles (0: in order)"
    )
    fill_reuse_cycles = Param.Unsigned(
        0, "Core cycles before an off-core read slot can be reused"
    )
    request_queue = Param.MessageBuffer(
        NULL, "Optional private controller request queue for core-clock occupancy"
    )
    fill_stats_clock = Param.ClockDomain(
        NULL, "Optional core clock domain for data-fill occupancy statistics"
    )
    speculative_l1_lookup = Param.Bool(
        False, "Capture L1 candidate data alongside address translation"
    )
    instruction_return_interval = Param.Cycles(
        0, "Core cycles per line returned to L1I by the private data array"
    )
    private_read_bank_interval = Param.Cycles(
        0, "Admission interval per line parity for private L2 data reads"
    )
    private_read_queue_cycles = Param.Cycles(
        0, "Maximum advance reservation of a private L2 bank, in core cycles"
    )
    private_read_burst = Param.Unsigned(
        0, "Private read grants per turnaround without interleaving"
    )
    private_read_overlap_slots = Param.Unsigned(
        0, "Other-half reads for full overlap in a parity bank (0 disables)"
    )
    dirty_writeback_cycles = Param.Cycles(
        0, "L1 refill service occupied per dirty capacity copy to private L2"
    )
    fill_install_bytes_per_cycle = Param.Unsigned(
        64, "L1 data refill bytes accepted per fill_stats_clock cycle"
    )

    # Atomic parameters only applicable to GPU atomics
    # Zero atomic latency corresponds to instantanous atomic ALU operations
    atomicLatency = Param.Cycles(0, "Cycles for an atomic ALU operation")
    atomicALUs = Param.Int(64, "Number of atomic ALUs")

    dataArrayBanks = Param.Int(1, "Number of banks for the data array")
    tagArrayBanks = Param.Int(1, "Number of banks for the tag array")
    dataAccessLatency = Param.Cycles(1, "cycles for a data array access")
    tagAccessLatency = Param.Cycles(1, "cycles for a tag array access")
    resourceStalls = Param.Bool(False, "stall if there is a resource failure")
