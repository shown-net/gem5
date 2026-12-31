# Copyright (c) 2016, 2019, 2025 Arm Limited
# Copyright (c) 2022-2023 The University of Edinburgh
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
# Copyright (c) 2005-2007 The Regents of The University of Michigan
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

from m5.citations import add_citation
from m5.defines import buildEnv
from m5.objects.BaseCPU import BaseCPU

# from m5.objects.O3Checker import O3Checker
from m5.objects.BranchPredictor import *
from m5.objects.FUPool import *
from m5.objects.Frontend import FrontendCoordinator
from m5.objects.IntExecution import ExecutionPorts, ResultForwarding
from m5.objects.ZeroIdiom import ZeroIdiom
from m5.objects.StackEngine import StackEngine
from m5.objects.IQUnit import *
from m5.params import *
from m5.proxy import *
from m5.SimObject import *


# Stage objects own the physical parameters and their statistics.
class O3BAC(SimObject):
    type = "O3BAC"
    cxx_class = "gem5::o3::O3BAC"
    cxx_header = "cpu/o3/stage_params.hh"
    fetchTargetWidth = Param.Unsigned(64, "Target search width in bytes")
    numFTQEntries = Param.Unsigned(24, "Unconsumed fetch targets")
    minInstSize = Param.Unsigned(1, "Instruction search stride in bytes")
    maxFTPerCycle = Param.Unsigned(4, "Fetch targets created per cycle")
    targetRevisitBytes = Param.Unsigned(
        0, "Aligned BAC region for same-region taken target feedback, 0 disables"
    )
    targetRevisitCycles = Param.Cycles(
        0, "Minimum next lookup interval for a taken target in that region"
    )
    untrackedRedirectCycles = Param.Cycles(
        0, "Additional cycles to restart target lookup after a decoded "
        "branch redirects without a supplying predictor history"
    )
    fromFetch = Param.Cycles(1, "Fetch to Branch address calc. delay")


class O3Fetch(SimObject):
    type = "O3Fetch"
    cxx_class = "gem5::o3::O3Fetch"
    cxx_header = "cpu/o3/stage_params.hh"
    fromRename = Param.Cycles(1, "Rename to fetch delay")


class O3Rename(SimObject):
    type = "O3Rename"
    cxx_class = "gem5::o3::O3Rename"
    cxx_header = "cpu/o3/stage_params.hh"
    width = Param.Unsigned(6, "Rename width")
    fromIEW = Param.Cycles(
        1, "Issue/Execute/Writeback to rename delay"
    )
    mapRestoreCycles = Param.Cycles(
        5, "Rename-map availability after a speculative clear, overlapping IEW"
    )
    branchCheckpoints = Param.Unsigned(
        48, "Unresolved branch checkpoints"
    )
    numPhysIntRegEntries = Param.Unsigned(
        0, "Integer value allocation entries, separate from functional storage; zero uses storage count"
    )
    offsetFlagEntries = Param.Unsigned(
        0, "Additional capacity for flags of projected integer updates"
    )
    numPhysFloatRegEntries = Param.Unsigned(
        0, "FP allocation entries shared by data fragments; 0 uses only the "
        "physical data-register limit"
    )
    numPhysFloatWideEntries = Param.Unsigned(
        0, "512-bit capable subset of shared FP entries; zero disables this "
        "additional limit. Requires explicit ISA width demand."
    )
    simpleLeaMinOffsetBytes = Param.Int(
        -4096, "Minimum accumulated byte offset for simple LEA rename"
    )
    simpleLeaMaxOffsetBytes = Param.Int(
        4095, "Maximum accumulated byte offset for simple LEA rename"
    )
    renameImmediateLimit = Param.Unsigned(
        0, "Signed ADD/SUB immediate and LEA displacement range [-N,N). "
        "Zero keeps only the narrow base LEA path"
    )


class O3ROB(SimObject):
    type = "O3ROB"
    cxx_class = "gem5::o3::O3ROB"
    cxx_header = "cpu/o3/stage_params.hh"
    numEntries = Param.Unsigned(512, "Number of reorder buffer entries")
    fromRename = Param.Cycles(1, "Rename to reorder buffer delay")


class O3IEW(SimObject):
    type = "O3IEW"
    cxx_class = "gem5::o3::O3IEW"
    cxx_header = "cpu/o3/stage_params.hh"
    dispatchWidth = Param.Unsigned(6, "Dispatch width")
    issueWidth = Param.Unsigned(12, "Issue width")
    fromRename = Param.Cycles(
        2, "Rename to Issue/Execute/Writeback delay"
    )
    fromCommit = Param.Cycles(
        1, "Commit to Issue/Execute/Writeback delay"
    )
    dispatchToSelect = Param.Cycles(
        0, "Minimum time from scheduler delivery to first port selection"
    )
    issueToExecuteDelay = Param.Cycles(
        1, "Issue to execute delay (internal to the IEW stage)"
    )


class O3LSQ(SimObject):
    type = "O3LSQ"
    cxx_class = "gem5::o3::O3LSQ"
    cxx_header = "cpu/o3/stage_params.hh"
    LQEntries = Param.Unsigned(192, "Number of load queue entries")
    SQEntries = Param.Unsigned(112, "Number of store queue entries")
    cacheLoadPorts = Param.Unsigned(3, "Cache Ports. Constrains loads only.")
    cacheStorePorts = Param.Unsigned(
        2, "Cache Ports. Constrains stores only."
    )
    loadCompletionWidth = Param.Unsigned(
        0, "Shared load result deliveries per cycle; zero disables the limit"
    )
    loadWakeupPredictionCycles = Param.Cycles(
        4, "First probe offset from load acceptance or forwarding wait start"
    )
    loadWakeupSelections = Param.Unsigned(
        2, "Ordinary load selections (0-2), independent of forwarding probes"
    )
    addressWaitReadCredits = Param.Unsigned(
        10, "Per-core capacity for cache-only reads including lock probes"
    )
    addressBankCredits = Param.Unsigned(
        5, "Cache-only reads per line parity for ordinary load admission"
    )
    storeAddressVisibilityCycles = Param.Cycles(
        0, "SSBD check latency after simultaneous older SQ address grants"
    )
    storeAliasCompareCycles = Param.Cycles(
        0, "Full SQ check latency for overlapping 4 KiB byte offsets"
    )
    splitLoadExtraLatency = Param.Cycles(
        0, "Candidate post-response assembly latency for split demand loads"
    )
    splitLoadAssemblyWidth = Param.Unsigned(
        0, "Candidate split-load assembly admissions per cycle; zero disables"
    )
    splitLoadStartWidth = Param.Unsigned(
        0, "Split-load slot probes per cycle; zero leaves the input unbounded"
    )
    splitLoadResources = Param.Unsigned(
        0, "Candidate split demand-load credits; zero disables"
    )
    storeForwardingLatency = Param.Cycles(
        0, "Service delay for complete ordinary store-to-load forwarding"
    )
    storeCompletionCycles = Param.Cycles(
        0, "From regular WB store execution to IEW completion notification"
    )
    storeAddressForwardLatency = Param.Cycles(
        0, "Earliest complete forwarding from an observed store address"
    )
    blockedLoadReturnExtraLatency = Param.Cycles(
        0, "Additional cache-return service for a load blocked by older overlapping stores"
    )
    halfWidthPartialMergeLatency = Param.Cycles(
        0, "Extra cycles after a cache reply for a low-half load merge"
    )
    committedStoreLineCapacity = Param.Unsigned(
        0, "Independent committed store line entries; zero shares SQ credits"
    )
    splitStorePageLatency = Param.Cycles(
        0, "Extra publication cycles for a user WB store crossing 4 KiB"
    )
    ntCombineSlots = Param.Unsigned(
        16, "WC slots split by PA[6]. Partial writes hold through reply."
    )
    ntOutstandingLimit = Param.Unsigned(
        16, "NT groups accepted by Ruby and awaiting publication"
    )
    ntMaxResidence = Param.Cycles(
        65536, "Progress bound from the first NT byte to sealing its line"
    )
    ntReturnCycles = Param.Cycles(
        0, "Core-side return of a posting credit or a write completion"
    )
    storePrepareLookahead = Param.Unsigned(
        0, "Oldest SQ positions eligible for ownership preparation (0: entire SQ)"
    )
    storePrepareLineLimit = Param.Unsigned(
        0, "Oldest line runs eligible for private data (0: full ownership scan)"
    )
    storePrepareSetLimit = Param.Unsigned(
        0, "Private store refills per L1 set in the lookahead (0: unlimited)"
    )
    prepareWhileReadPending = Param.Bool(
        False, "Allow ownership hints ahead of unissued same-byte reads"
    )
    storePrepareCycles = Param.Cycles(
        0, "Address issue to speculative ownership request, overlapping translation"
    )
    lockedPrepareBarrierLimit = Param.Unsigned(
        0, "Allow ownership probes past up to N internal locked barriers"
    )
    lockedReadBarrierLimit = Param.Unsigned(
        0, "Allow early load probes past up to N internal locked barriers"
    )
    lockedStoreBarrierLimit = Param.Unsigned(
        0, "Allow ordinary store address generation past N internal locked barriers"
    )


class O3Commit(SimObject):
    type = "O3Commit"
    cxx_class = "gem5::o3::O3Commit"
    cxx_header = "cpu/o3/stage_params.hh"
    width = Param.Unsigned(8, "Commit width")
    fromIEW = Param.Cycles(
        2, "Issue/Execute/Writeback to commit delay"
    )
    trapLatency = Param.Cycles(13, "Trap latency")
    userPageFaultLatency = Param.Cycles(
        0, "Accepted user page fault to redirect. Zero uses the normal trap latency"
    )
    pauseServiceCycles = Param.Cycles(
        0, "Active edges per x86 PAUSE after startup, zero disables the hold"
    )
    pauseOverlapCycles = Param.Cycles(
        0, "First PAUSE service edges allowed before retirement feedback"
    )
    orderedTimestampServiceCycles = Param.Cycles(
        0, "ROB-head service before x86 RDTSCP samples the counter"
    )
    lfenceServiceCycles = Param.Cycles(
        0, "Additional ROB-head service for an architectural x86 LFENCE"
    )
    fullFenceServiceCycles = Param.Cycles(
        0, "Additional service for an architectural x86 MFENCE"
    )


class BaseO3CPU(BaseCPU):
    type = "BaseO3CPU"
    cxx_class = "gem5::o3::CPU"
    cxx_header = "cpu/o3/cpu.hh"
    coreCrystalHz = Param.UInt64(0, "Unhalted core crystal reference in Hz")
    bac = Param.O3BAC(O3BAC(), "bac parameters and statistics")
    fetch = Param.O3Fetch(O3Fetch(), "fetch parameters and statistics")
    rename = Param.O3Rename(O3Rename(), "rename parameters and statistics")
    rob = Param.O3ROB(O3ROB(), "rob parameters and statistics")
    iew = Param.O3IEW(O3IEW(), "iew parameters and statistics")
    lsq = Param.O3LSQ(O3LSQ(), "lsq parameters and statistics")
    commit = Param.O3Commit(O3Commit(), "commit parameters and statistics")
    executionPorts = Param.ExecutionPorts("Shared integer execution ports")
    resultForwarding = Param.ResultForwarding("Versioned result paths")
    zeroIdiom = Param.ZeroIdiom("Rename-time constant result formation")
    stackEngine = Param.StackEngine(NULL, "Speculative x86 stack-pointer tracking")
    frontend = Param.FrontendCoordinator("Component-owned frontend supply")

    @classmethod
    def memory_mode(cls):
        return "timing"

    @classmethod
    def require_caches(cls):
        return True

    @classmethod
    def support_take_over(cls):
        return True

    activity = Param.Unsigned(0, "Initial count")
    rdpmcLatency = Param.Cycles(
        1, "x86 RDPMC issue-to-result cycles (set by the calibration profile)"
    )
    rdpmcIssueInterval = Param.Cycles(
        1, "Minimum cycles between x86 RDPMC grants on one O3 core"
    )

    squashWidth = OptionalParam.Unsigned(
        "Squash width. If unspecified all instructions are "
        "squashed instantly within one cycle.",
    )
    backComSize = Param.Unsigned(
        5, "Backward communication contribution to activity history length"
    )
    forwardComSize = Param.Unsigned(
        5, "Forward communication contribution to activity history length"
    )

    numPhysIntRegs = Param.Unsigned(
        256, "Number of physical integer registers"
    )
    numPhysFloatRegs = Param.Unsigned(
        256, "Number of physical floating point registers"
    )
    numPhysVecRegs = Param.Unsigned(256, "Number of physical vector registers")
    numPhysVecPredRegs = Param.Unsigned(
        32, "Number of physical predicate registers"
    )
    numPhysMatRegs = Param.Unsigned(2, "Number of physical matrix registers")
    # most ISAs don't use condition-code regs, so default is 0
    numPhysCCRegs = Param.Unsigned(0, "Number of physical cc registers")
    sharedIQ = Param.IQUnit("Shared scheduler and category budgets")

    branchPred = Param.BranchPredictor(
        BranchPredictor(
            conditionalBranchPred=TournamentBP(numThreads=Parent.numThreads)
        ),
        "Branch Predictor",
    )

add_citation(
    BaseO3CPU,
    """@inproceedings{10.1145/3613424.3614258,
  author    = {Schall, David and
               Sandberg, Andreas and
               Grot, Boris},
  title     = {Warming Up a Cold Front-End with Ignite},
  year      = {2023},
  publisher = {Association for Computing Machinery},
  address   = {Toronto, ON, Canada},
  doi       = {10.1145/3613424.3614258},
  booktitle = {Proceedings of the 56th Annual IEEE/ACM International Symposium on Microarchitecture (MICRO '23)},
  series    = {MICRO'23}
}
""",
)
