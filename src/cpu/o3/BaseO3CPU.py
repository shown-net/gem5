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
from m5.objects.IQUnit import *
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
    committedStoreLineCapacity = Param.Unsigned(
        0, "Independent committed store line entries; zero shares SQ credits"
    )
    storeAdmissionCountsCommittedLogical = Param.Bool(
        False, "Retain logical SQ admission credits until committed write response"
    )
    earlyStoreAddressDisambiguation = Param.Bool(
        False, "Exclude qualified disjoint page-offset store/load byte ranges"
    )
    ntPartialDrain = Param.Cycles(
        0, "Partial-line MOVNTI drain after the last covered byte (0 disables)"
    )
    ntFullDrain = Param.Cycles(0, "Full-line MOVNTI drain after the last byte")
    ntLineInterval = Param.Cycles(0, "Minimum spacing of new MOVNTI line groups")
    storeDrainLineCredits = Param.Unsigned(
        4, "Distinct in-flight committed write lines; zero removes this limit"
    )
    earlyStorePrepare = Param.Bool(
        False, "Speculatively prepare translated ordinary stores before retirement"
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
    renameOffsetMergeLimit = Param.Unsigned(
        0, "Signed range [-N,N) when combining two rename offsets. "
        "Zero uses only the total offset budget"
    )
    materializeImmediateFlags = Param.Bool(
        False, "Execute an immediate update if an already delivered "
        "consumer needs its flags before the next non-NOP instruction"
    )
    renameDirectJumps = Param.Bool(
        False, "Compute single-member x86 relative JMP targets at rename "
        "while retaining their ROB entries and branch checkpoints"
    )
    pauseServiceCycles = Param.Cycles(
        0, "Active edges per x86 PAUSE after startup, zero disables the hold"
    )
    retiredStorePrepare = Param.Bool(
        True, "Allow prepare hints for stores eligible for post-retirement writeback"
    )
    fullFenceServiceCycles = Param.Cycles(
        0, "Additional service for an architectural x86 MFENCE"
    )
    lfenceServiceCycles = Param.Cycles(
        0, "Additional ROB-head service for an architectural x86 LFENCE"
    )
    expandOrderingInstructions = Param.Bool(
        False, "Time source-specific fence and RDTSCP delivery and internal work"
    )
    orderedTimestampServiceCycles = Param.Cycles(
        0, "ROB-head service before x86 RDTSCP samples the counter"
    )
    rdpmcLatency = Param.Cycles(
        1, "x86 RDPMC issue-to-result cycles (set by the calibration profile)"
    )
    rdpmcIssueInterval = Param.Cycles(
        1, "Minimum cycles between x86 RDPMC grants on one O3 core"
    )
    clflushMinCycles = Param.Cycles(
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
    loadCompletionWidth = Param.Unsigned(
        0, "Shared load result deliveries per cycle; zero disables the limit"
    )
    loadWakeupPredictionCycles = Param.Cycles(
        4, "First issue edge for direct consumers after demand Load acceptance"
    )

    storeForwardingLatency = Param.Cycles(
        0, "Service delay for complete ordinary store-to-load forwarding"
    )
    storeAddressForwardLatency = Param.Cycles(
        0, "Earliest complete forwarding from an observed store address"
    )
    blockedLoadReturnExtraLatency = Param.Cycles(
        0, "Additional cache-return service for a load blocked by older overlapping stores"
    )
    halfWidthPartialMergeLatency = Param.Cycles(
        0,
        "Enable single-producer same-start half-width merging and delay "
        "load completion by these cycles after the cache response",
    )
    splitLoadExtraLatency = Param.Cycles(
        0, "Candidate post-response assembly latency for split demand loads"
    )
    splitLoadAssemblyWidth = Param.Unsigned(
        0, "Candidate split-load assembly admissions per cycle; zero disables"
    )
    splitLoadResources = Param.Unsigned(
        0, "Candidate split demand-load credits; zero disables"
    )
    containedForwardingExtraLatency = Param.Cycles(
        0, "Additional service delay for a contained load at a different offset"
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
    targetRevisitBytes = Param.Unsigned(
        0, "Aligned BAC region for same-region taken target feedback, 0 disables"
    )
    targetRevisitCycles = Param.Cycles(
        0, "Minimum next lookup interval for a taken target in that region"
    )
    maxDsbTakenPerCycle = Param.Unsigned(
        1, "Max number of taken targets consumed by DSB per cycle"
    )
    branchCheckpoints = Param.Unsigned(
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
