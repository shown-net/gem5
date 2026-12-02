# Copyright 2021 Google, Inc.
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

from m5.objects.BaseAtomicSimpleCPU import BaseAtomicSimpleCPU
from m5.objects.BaseMinorCPU import BaseMinorCPU
from m5.objects.BaseNonCachingSimpleCPU import BaseNonCachingSimpleCPU
from m5.objects.BaseO3CPU import BaseO3CPU
from m5.objects.BaseTimingSimpleCPU import BaseTimingSimpleCPU
from m5.objects.BranchPredictor import (
    BranchPredictor, MultiLevelBTB, GoldenCoveBP,
    GoldenCoveIndirectPredictor, ReturnAddrStack,
)
from m5.objects.FuncUnit import FUDesc
from m5.objects.FUPool import FUPool, InstructionService
from m5.objects.IQUnit import IQUnit
from m5.objects.ZeroIdiom import ZeroIdiom
from m5.objects.StackEngine import StackEngine
from m5.objects.Frontend import FrontendCoordinator, InstructionBytes
from m5.objects.IntExecution import (
    ExecutionPorts,
    IntegerALU,
    IntegerDivider,
    IntExecutionResource,
    ResultForwarding,
)
from m5.objects.X86Decoder import X86Decoder
from m5.objects.X86ISA import X86ISA
from m5.objects.X86LocalApic import X86LocalApic
from m5.objects.X86MMU import X86MMU
from m5.objects.X86TLB import X86TLB, X86PagingStructureCache
from m5.proxy import Self


class X86CPU:
    ArchDecoder = X86Decoder
    ArchMMU = X86MMU
    ArchInterrupts = X86LocalApic
    ArchISA = X86ISA


class X86AtomicSimpleCPU(BaseAtomicSimpleCPU, X86CPU):
    mmu = X86MMU()


class X86NonCachingSimpleCPU(BaseNonCachingSimpleCPU, X86CPU):
    mmu = X86MMU()


class X86TimingSimpleCPU(BaseTimingSimpleCPU, X86CPU):
    mmu = X86MMU()


def default_x86_fu_pool():
    """Connect the x86 action services to the shared issue ports."""
    definitions = {
        "integer_alu": ([0, 1, 5, 6, 11], 1),
        "integer_multiply": ([1, 5], 3),
        "integer_divide_step": ([1], 1, 1, False),
        "branch": ([0, 6], 1),
        "integer_shift": ([0, 6], 1),
        "integer_slow": ([1], 3),
        "integer_select": ([0, 6], 1),
        "integer_bit_operation": ([1, 5, 11], 1),
        "integer_bit_mask": ([1], 1),
        "complex_address": ([0, 1, 5, 6, 11], 2),
        "integer_divide_prepare": ([0, 1, 5, 6, 11], 1),
        "load": ([2, 3, 10], 1),
        "store": ([7, 8], 1),
        "store_address": ([7, 8], 1),
        "store_data": ([4, 9], 1),
        "fp_add": ([1, 5], 3),
        "fp_multiply": ([0, 1], 4),
        "fp_multiply_accumulate": ([0, 1], 4),
        "fp_divide64": ([0], 14, 4),
        "fp_divide32": ([0], 11, 3),
        "fp_sqrt64": ([0], 18, 6),
        "fp_sqrt32": ([0], 12, 3),
        "fp_long": ([0], 24, 1, False),
        "fp_compare": ([0, 1, 5], 2),
        "fp_convert": ([0, 1, 5], 2),
        "fp_move": ([0, 1, 5], 1),
        "vector_alu": ([0, 1, 5], 1),
        "vector_add": ([0, 1, 5], 1),
        "vector_compare": ([0, 1], 1),
        "vector_shift": ([0, 1], 1),
        "vector_misc": ([1, 5], 1),
        "vector_multiply": ([0, 1], 3),
        "vector_multiply_accumulate": ([0, 1], 5),
        "vector_pack": ([5], 3),
        "vector_insert": ([5], 1),
        "vector_extract": ([0], 3),
        "vector_long": ([0], 1),
    }

    def bind(name, ports, latency, interval=1, pipelined=True):
        return InstructionService(
            service=name, ports=ports, latency=latency, interval=interval,
            pipelined=pipelined,
        )

    return FUPool(
        FUList=[FUDesc(opList=[], count=1) for _ in range(12)],
        instructionServices=[bind(name, *spec) for name, spec in definitions.items()],
        storeDataPorts=[4, 9],
        fpDiv64ActiveCycles=8, fpDiv32ActiveCycles=5,
        fpDiv64PowerOfTwoLatency=13, fpDiv64PowerOfTwoActiveCycles=7,
    )


class X86O3CPU(BaseO3CPU, X86CPU):
    mmu = X86MMU()
    needsTSO = True
    fetchWidth = 8
    fetchBufferSize = 64
    fetchQueueSize = 144
    decodeWidth = 6
    renameWidth = 6
    dispatchWidth = 6
    issueWidth = 12
    commitWidth = 8
    numROBEntries = 512
    LQEntries = 240
    SQEntries = 112
    cacheLoadPorts = 3
    cacheStorePorts = 2
    loadCompletionWidth = 3
    # Storage covers the bounded O3 record window and functional results;
    # hardware allocation credits remain independent of that representation.
    numPhysIntRegEntries = 288
    numPhysIntRegs = numPhysIntRegEntries + numROBEntries * 16 * 4
    numPhysFloatRegEntries = 320
    numPhysFloatRegs = numPhysFloatRegEntries * 8 + numROBEntries * 16 * 2
    numPhysFloatWideEntries = 220
    modeledMemoryDependence = True
    multiStoreForwarding = False
    l1WidthService = True
    storeBuffer = True
    earlyStorePrepare = True
    # Native 8457C fence controls distinguish architectural MFENCE service
    # from SFENCE and from the embedded fences of locked microcode.
    fullFenceServiceCycles = 34
    branchPred = BranchPredictor(
        requiresBTBHit=True,
        conditionalBranchPred=GoldenCoveBP(), btb=MultiLevelBTB(),
        indirectBranchPred=GoldenCoveIndirectPredictor(),
        ras=ReturnAddrStack(numEntries=16),
    )
    decoupledFrontEnd = True
    # One target range covers the resident 64-byte refill; MITE still receives
    # at most 32 bytes per cycle from InstructionBytes.
    fetchTargetWidth = 64
    maxTakenPredPerCycle = 2
    maxDsbTakenPerCycle = 2

    # Development measurements always use the implemented integer structure.
    # SimObject cloning preserves shared port references within each core.
    executionPorts = ExecutionPorts()
    intALUs = [
        IntegerALU(port=port)
        for port in executionPorts.ports
        if int(port.number) in (0, 1, 5, 6, 11)
    ]
    resultForwarding = ResultForwarding()
    zeroIdiom = ZeroIdiom()
    stackEngine = StackEngine(enabled=True)
    frontend = FrontendCoordinator(
        instructionBytes=InstructionBytes(residentBlocks=16, requestDepth=8),
    )
    intSHFT = IntExecutionResource(family=2)
    intSlow = IntExecutionResource(family=3)
    intBM = IntExecutionResource(family=4)
    intBranch = IntExecutionResource(family=5)
    intDivider = IntegerDivider(quotientLatency32=[12, 11, 10],
                                quotientLatency64=[14, 14, 14])

    # For x86, each CC reg is used to hold only a subset of the
    # flags, so we need 4-5 times the number of CC regs as
    # physical integer regs to be sure we don't run out.  In
    # typical real machines, CC regs are not explicitly renamed
    # (it's a side effect of int reg renaming), so they should
    # never be the bottleneck here.
    numPhysCCRegs = (numPhysIntRegEntries + numROBEntries * 16) * 5

    # Shared scheduler capacity; no hard EU/MEM/STD partition is assumed.
    executionFUPool = default_x86_fu_pool()
    sharedIQ = IQUnit(numEntries=248, fuPool=executionFUPool)
    instQueues = [sharedIQ]


class X86MinorCPU(BaseMinorCPU, X86CPU):
    mmu = X86MMU()
