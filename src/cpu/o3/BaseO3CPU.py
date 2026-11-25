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
from m5.objects.IntExecution import ExecutionPorts, IntExecutionResource, IntegerALU, IntegerDivider, ResultForwarding
from m5.objects.ZeroIdiom import ZeroIdiom
from m5.objects.StackEngine import StackEngine
from m5.objects.IndexingPolicies import *
from m5.objects.IQUnit import *
from m5.objects.ReplacementPolicies import *
from m5.objects.SMT import *
from m5.params import *
from m5.proxy import *
from m5.SimObject import *


class BaseO3CPU(BaseCPU):
    type = "BaseO3CPU"
    cxx_class = "gem5::o3::CPU"
    cxx_header = "cpu/o3/cpu.hh"
    executionPorts = Param.ExecutionPorts(NULL, "Shared integer execution ports")
    resultForwarding = Param.ResultForwarding(NULL, "Versioned result paths")
    zeroIdiom = Param.ZeroIdiom(NULL, "Rename-time constant result formation")
    stackEngine = Param.StackEngine(NULL, "Speculative x86 stack-pointer tracking")
    frontend = Param.FrontendCoordinator(NULL, "Component-owned frontend supply")
    intALU = Param.IntExecutionResource(NULL, "ALU execution family")
    intALUs = VectorParam.IntegerALU([], "Individual integer ALU instances")
    intSHFT = Param.IntExecutionResource(NULL, "Shift/carry execution family")
    intSlow = Param.IntExecutionResource(NULL, "Slow integer execution family")
    intBM = Param.IntExecutionResource(NULL, "Bit-manipulation execution family")
    intBranch = Param.IntExecutionResource(NULL, "Branch resolution execution family")
    intDivider = Param.IntegerDivider(NULL, "Shared integer divider and output actions")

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
    cacheStorePorts = Param.Unsigned(
        200, "Cache Ports. Constrains stores only."
    )
    cacheLoadPorts = Param.Unsigned(200, "Cache Ports. Constrains loads only.")
    sprStoreBuffer = Param.Bool(
        False, "Use a committed store buffer for x86 TSO"
    )
    sprCommittedStoreLineCapacity = Param.Unsigned(
        0, "Independent committed store line entries; zero shares SQ credits"
    )
    sprOrderedStore = Param.Bool(
        True, "Allow concurrent ordered TSO stores with Ruby MESI"
    )
    sprStoreDrainLineCredits = Param.Unsigned(
        4, "Distinct in-flight committed write lines; zero removes this limit"
    )
    sprEarlyStorePrepare = Param.Bool(
        False, "Speculatively prepare translated ordinary stores before retirement"
    )
    sprSimpleLeaRename = Param.Bool(
        False, "Model a small-offset x86 64-bit LEA rename candidate"
    )
    sprRetiredStorePrepare = Param.Bool(
        True, "Allow prepare hints for stores eligible for post-retirement writeback"
    )
    sprFullFenceServiceCycles = Param.Cycles(
        0, "Additional service for an architectural x86 MFENCE"
    )
    sprFullFenceOverlapStoreDrain = Param.Bool(
        False, "Allow ROB-head MFENCE service to overlap draining older stores"
    )
    sprClflushMinCycles = Param.Cycles(
        0, "Minimum architectural CLFLUSH issue-to-completion service"
    )

    # Backward pipeline delays
    fetchToBacDelay = Param.Cycles(1, "Fetch to Branch address calc. delay")
    decodeToFetchDelay = Param.Cycles(1, "Decode to fetch delay")
    renameToFetchDelay = Param.Cycles(1, "Rename to fetch delay")
    iewToFetchDelay = Param.Cycles(1, "Issue/Execute/Writeback to fetch delay")
    commitToFetchDelay = Param.Cycles(1, "Commit to fetch delay")
    fetchWidth = Param.Unsigned(8, "Fetch width")
    fetchBufferSize = Param.Unsigned(64, "Fetch buffer size in bytes")
    fetchQueueSize = Param.Unsigned(
        32, "Fetch queue size in micro-ops per-thread"
    )

    renameToDecodeDelay = Param.Cycles(1, "Rename to decode delay")
    iewToDecodeDelay = Param.Cycles(
        1, "Issue/Execute/Writeback to decode delay"
    )
    commitToDecodeDelay = Param.Cycles(1, "Commit to decode delay")

    # Forward pipeline delays
    bacToFetchDelay = Param.Cycles(1, "Branch address calc. to fetch delay")
    fetchToDecodeDelay = Param.Cycles(1, "Fetch to decode delay")
    decodeWidth = Param.Unsigned(8, "Decode width")

    iewToRenameDelay = Param.Cycles(
        1, "Issue/Execute/Writeback to rename delay"
    )
    commitToRenameDelay = Param.Cycles(1, "Commit to rename delay")
    decodeToRenameDelay = Param.Cycles(1, "Decode to rename delay")
    renameWidth = Param.Unsigned(8, "Rename width")

    commitToIEWDelay = Param.Cycles(
        1, "Commit to Issue/Execute/Writeback delay"
    )
    renameToIEWDelay = Param.Cycles(
        2, "Rename to Issue/Execute/Writeback delay"
    )
    issueToExecuteDelay = Param.Cycles(
        1, "Issue to execute delay (internal to the IEW stage)"
    )
    dispatchWidth = Param.Unsigned(8, "Dispatch width")
    issueWidth = Param.Unsigned(8, "Issue width")

    iewToCommitDelay = Param.Cycles(
        1, "Issue/Execute/Writeback to commit delay"
    )
    renameToROBDelay = Param.Cycles(1, "Rename to reorder buffer delay")
    commitWidth = Param.Unsigned(8, "Commit width")
    squashWidth = OptionalParam.Unsigned(
        "Squash width. If unspecified all instructions are "
        "squashed instantly within one cycle.",
    )
    trapLatency = Param.Cycles(13, "Trap latency")
    fetchTrapLatency = Param.Cycles(1, "Fetch trap latency")

    backComSize = Param.Unsigned(
        5, "Time buffer size for backwards communication"
    )
    forwardComSize = Param.Unsigned(
        5, "Time buffer size for forward communication"
    )

    LQEntries = Param.Unsigned(32, "Number of load queue entries")
    SQEntries = Param.Unsigned(32, "Number of store queue entries")
    LSQDepCheckShift = Param.Unsigned(
        4, "Number of places to shift addr before check"
    )
    LSQCheckLoads = Param.Bool(
        True,
        "Should dependency violations be checked for "
        "loads & stores or just stores",
    )
    store_set_clear_period = Param.Unsigned(
        250000,
        "Number of load/store insts before the dep predictor "
        "should be invalidated",
    )
    LFSTSize = Param.Unsigned(1024, "Last fetched store table size")
    SSITSize = Param.MemorySize("1024", "Store set ID table size")
    SSITAssoc = Param.Unsigned(1, "SSIT table associativity")
    SSITReplPolicy = Param.BaseReplacementPolicy(
        LRURP(), "SSIT replacement policy"
    )
    SSITIndexingPolicy = Param.BaseIndexingPolicy(
        SetAssociative(
            size=Parent.SSITSize * 4,
            assoc=Parent.SSITAssoc,
            entry_size=4,
        ),
        "SSIT indexing policy",
    )

    numRobs = Param.Unsigned(1, "Number of Reorder Buffers")

    numPhysIntRegs = Param.Unsigned(
        256, "Number of physical integer registers"
    )
    numPhysIntRegEntries = Param.Unsigned(
        0, "Integer value allocation entries, separate from functional storage; zero uses storage count"
    )
    numPhysFloatRegs = Param.Unsigned(
        256, "Number of physical floating point registers"
    )
    numPhysFloatRegEntries = Param.Unsigned(
        0, "FP allocation entries shared by data fragments; 0 uses only the "
        "physical data-register limit"
    )
    numPhysFloatWideEntries = Param.Unsigned(
        0, "512-bit capable subset of shared FP entries; zero disables this "
        "additional limit. Requires explicit ISA width demand."
    )
    numPhysVecRegs = Param.Unsigned(256, "Number of physical vector registers")
    numPhysVecPredRegs = Param.Unsigned(
        32, "Number of physical predicate registers"
    )
    numPhysMatRegs = Param.Unsigned(2, "Number of physical matrix registers")
    # most ISAs don't use condition-code regs, so default is 0
    numPhysCCRegs = Param.Unsigned(0, "Number of physical cc registers")
    instQueues = VectorParam.IQUnit(IQUnit(), "Vector of IQs")
    iqInsertionPolicy = Param.IQInsertionPolicy(
        "FirstMatch", "Policy for inserting instructions to IQs"
    )
    numROBEntries = Param.Unsigned(192, "Number of reorder buffer entries")

    smtNumFetchingThreads = Param.Unsigned(1, "SMT Number of Fetching Threads")
    smtFetchPolicy = Param.SMTFetchPolicy("RoundRobin", "SMT Fetch policy")
    smtLSQPolicy = Param.SMTQueuePolicy(
        "Partitioned", "SMT LSQ Sharing Policy"
    )
    smtLSQThreshold = Param.Int(100, "SMT LSQ Threshold Sharing Parameter")
    smtROBPolicy = Param.SMTQueuePolicy(
        "Partitioned", "SMT ROB Sharing Policy"
    )
    smtROBThreshold = Param.Int(100, "SMT ROB Threshold Sharing Parameter")
    smtCommitPolicy = Param.CommitPolicy("RoundRobin", "SMT Commit Policy")

    branchPred = Param.BranchPredictor(
        BranchPredictor(
            conditionalBranchPred=TournamentBP(numThreads=Parent.numThreads)
        ),
        "Branch Predictor",
    )
    needsTSO = Param.Bool(False, "Enable TSO Memory model")

    recvRespThrottling = Param.Bool(
        False, "Enable load receive response throttling in the LSQ"
    )
    loadCompletionWidth = Param.Unsigned(
        0, "Shared load result deliveries per cycle; zero disables the limit"
    )
    loadWakeupPredictionCycles = Param.Cycles(
        0, "Probe direct p1 reservations at this delay after demand Load acceptance"
    )
    loadWakeupPredictionDepth = Param.Unsigned(
        1, "Maximum scheduler dependency depth for Load wakeup reservations"
    )

    sprMemoryDependence = Param.Bool(False, "Use SPR load/store ordering semantics")
    sprFastStoreForwarding = Param.Bool(False, "Use the tagged load/store-PC forwarding proxy")
    sprStoreForwardingLatency = Param.Cycles(
        0, "Service delay for complete ordinary store-to-load forwarding"
    )
    sprStoreAddressForwardLatency = Param.Cycles(
        0, "Earliest complete forwarding from an observed store address"
    )
    sprReplayBlockedLoads = Param.Bool(
        False, "Reissue overlapping loads after a committed-store buffer wait"
    )
    sprStoreAddressRecheckWidth = Param.Unsigned(
        0, "Retained load rechecks per edge after resolving an older store"
    )
    sprReissueStoreAddressWaits = Param.Bool(
        False, "Reissue retained loads after an older store address resolves"
    )
    sprBlockedLoadReturnExtraLatency = Param.Cycles(
        0, "Additional cache-return service for a load blocked by older overlapping stores"
    )
    sprSplitLoadExtraLatency = Param.Cycles(
        0, "Candidate post-response assembly latency for split demand loads"
    )
    sprSplitLoadAssemblyWidth = Param.Unsigned(
        0, "Candidate split-load assembly admissions per cycle; zero disables"
    )
    sprSplitLoadResources = Param.Unsigned(
        0, "Candidate split demand-load credits; zero disables"
    )
    sprSplitLoadReleaseOnAssembly = Param.Bool(
        False, "Release split-load credit when the assembled result is ready"
    )
    sprMultiStoreForwarding = Param.Bool(
        True, "Allow several older stores to supply one load"
    )
    sprContainedForwardingExtraLatency = Param.Cycles(
        0, "Additional service delay for a contained load at a different offset"
    )
    sprL1WidthService = Param.Bool(
        False, "Use SPR L1 load/store width and load-bank service budgets"
    )
    recvRespMaxCachelines = Param.Unsigned(
        1,
        "Maximum number of different receive response cachelines per cycle",
    )
    recvRespBufferSize = Param.Unsigned(
        64, "Maximum number of receive response bytes per cycle"
    )

    ## Parameters for decoupled front-end
    decoupledFrontEnd = Param.Bool(False, "Enables the decoupled front-end")
    numFTQEntries = Param.Unsigned(
        8,
        "Number of entries in the Fetch target queue. (only used for "
        "decoupled front-end)",
    )
    minInstSize = Param.Unsigned(
        1,
        "Minimum instruction size (bytes). Determines the granularity "
        "of the instruction minimum search width per cycle",
    )
    fetchTargetWidth = Param.Unsigned(
        32,
        "Max width (bytes) of Fetch target. "
        "Determines the maximum search width per cycle",
    )
    maxFTPerCycle = Param.Unsigned(4, "Max number of FT created per cycle")
    maxTakenPredPerCycle = Param.Unsigned(
        1, "Max number of taken predictions per cycle"
    )
    maxDsbTakenPerCycle = Param.Unsigned(
        1, "Max number of taken targets consumed by DSB per cycle"
    )
    sprBranchCheckpoints = Param.Unsigned(
        0, "Logical unresolved branch checkpoints; zero disables the limit"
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
