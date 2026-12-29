/*
 * Copyright (c) 2010-2012, 2014-2019, 2025 Arm Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2004-2006 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "cpu/o3/rename.hh"

#include <algorithm>
#include <iterator>
#include <list>

#include "base/bitfield.hh"
#include "base/intmath.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/fu_pool.hh"
#include "cpu/o3/limits.hh"
#include "cpu/reg_class.hh"
#include "debug/Activity.hh"
#include "debug/FrontendDelivery.hh"
#include "debug/Rename.hh"
#include "params/BaseO3CPU.hh"
#include "cpu/o3/zero_idiom.hh"
#include "cpu/o3/stack_engine.hh"
#include "cpu/o3/frontend_record.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/regs/ccr.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "debug/StackEngine.hh"

namespace gem5
{

namespace o3
{

namespace
{
bool
isInternalConstant(const DynInstPtr &inst)
{
    // A zero-slot immediate helper still must publish the actual value
    // into its temporary before the store-data action can consume it.
    if (inst->staticInst->microopRole() == MicroopRole::LoadImmediate &&
        inst->staticInst->memberDemand &&
        !inst->staticInst->memberDemand->encodedSlots)
        return true;
    const auto kind = nearStackControl(inst->macroop.get());
    const bool call = kind == NearStackControl::DirectCall ||
        kind == NearStackControl::RegisterCall ||
        kind == NearStackControl::MemoryCall;
    return (call && (inst->staticInst->microopRole() == MicroopRole::ReadIp ||
        (kind == NearStackControl::DirectCall && inst->isCall()))) ||
        (kind == NearStackControl::ReturnImmediate &&
         inst->staticInst->microopRole() == MicroopRole::LoadImmediate);
}

// Fetch has already checked the direct target. The architectural PC is
// still computed by jmprel using the real CS base. Never substitute a
// prediction for the result, even on the correctly predicted path.
bool
relativeJump(const DynInstPtr &inst)
{
    if (!inst->isDirectCtrl() || !inst->isUncondCtrl() ||
        inst->allocationGroup || inst->staticInst->isMicrocodeControl())
        return false;
    // A decoded relative target uses only this instruction's real PC
    // and CS operands. An older conditional branch may still be
    // unresolved; normal IEW resolution will cancel the wrong path.
    // Do not classify an unpredicted transfer or microcode branch here.
    if (!inst->readPredTaken())
        return false;
    const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    return macro && macro->functionalMicroops() == 1 &&
        macro->getExtMachInst().iclass == XED_ICLASS_JMP &&
        macro->boundOperands().dataSize == 8;
}

// Only the flag-free, implicit 64-bit PUSH register update is eligible.
// Keep the functional micro-op for other CPU models and the unready case.
bool
isImplicitPushUpdate(const DynInstPtr &inst)
{
    if (!inst->isLastMicroop() || inst->isSquashed() ||
        inst->getFault() != NoFault || inst->staticInst->microopRole() != MicroopRole::SubImmediate ||
        inst->numSrcRegs() != 1 || inst->numDestRegs() != 1)
        return false;
    auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    if (!macro || macro->macroopKind() != MacroopKind::PushRegister)
        return false;
    const auto &env = macro->boundOperands();
    if (env.stackSize != 8 || env.dataSize != 8)
        return false;
    auto *isa = inst->tcBase()->getIsaPtr();
    const auto rsp = X86ISA::int_reg::Rsp.flatten(*isa);
    return inst->srcRegIdx(0).flatten(*isa) == rsp &&
           inst->destRegIdx(0).flatten(*isa) == rsp;
}

// Only a non-RIP 64-bit LEA with one architectural GPR base. The
// stacked RSP update has its own owner and bounds.
bool
simpleLea(const DynInstPtr &inst, int64_t limit, RegId &base,
          int64_t &displacement)
{
    if (inst->isSquashed() || inst->getFault() != NoFault ||
        inst->allocationGroup || inst->staticInst->microopRole() != MicroopRole::Lea ||
        inst->numDestRegs() != 1)
        return false;
    const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    if (!macro || macro->macroopKind() != MacroopKind::Lea ||
        macro->functionalMicroops() != 1)
        return false;
    const auto &env = macro->boundOperands();
    if (env.dataSize != 8 || env.addressSize != 8 ||
        env.index != X86ISA::int_reg::T0 || env.base == X86ISA::int_reg::T0)
        return false;
    auto *isa = inst->tcBase()->getIsaPtr();
    base = env.base.flatten(*isa);
    const auto dest = inst->destRegIdx(0).flatten(*isa);
    const auto ordinary = [](const RegId &reg) {
        return reg.is(IntRegClass) && reg.index() < X86ISA::int_reg::NumArchRegs &&
            reg.index() != X86ISA::int_reg::_RspIdx;
    };
    displacement = int64_t(macro->displacement());
    return ordinary(base) && ordinary(dest) &&
        (limit ? fitsSignedOffset(displacement, limit) :
                 displacement >= -2 && displacement <= 2);
}

// Test the same bounded offset representation for a register-only update.
// No PRF alias or constant replacement: the original x86 operation computes
// all its declared results, including flag fragments and preserved carry.
bool
immediateUpdate(const DynInstPtr &inst, int64_t limit, RegId &base,
                int64_t &displacement)
{
    if (!limit || inst->isSquashed() || inst->getFault() != NoFault ||
        inst->allocationGroup || inst->isMemRef() || !inst->numDestRegs())
        return false;
    const auto role = inst->staticInst->microopRole();
    if (role != MicroopRole::AddImmediate && role != MicroopRole::SubImmediate)
        return false;
    const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    if (!macro || macro->functionalMicroops() != 1 ||
        macro->boundOperands().dataSize != 8)
        return false;
    const auto kind = macro->macroopKind();
    if (kind == MacroopKind::AddImmediate || kind == MacroopKind::SubImmediate) {
        const auto immediate = int64_t(macro->immediate());
        if (!fitsSignedOffset(immediate, limit))
            return false;
        displacement = kind == MacroopKind::AddImmediate ? immediate : -immediate;
    } else {
        const auto op = macro->getExtMachInst().iclass;
        if (op != XED_ICLASS_INC && op != XED_ICLASS_DEC)
            return false;
        displacement = op == XED_ICLASS_INC ? 1 : -1;
    }
    base = inst->destRegIdx(0).flatten(*inst->tcBase()->getIsaPtr());
    return base.is(IntRegClass) && base.index() < X86ISA::int_reg::NumArchRegs &&
        base.index() != X86ISA::int_reg::_RspIdx;
}

// A one-byte NOP has IsNop. The x86 multi-byte NOP is a macro with a
// NoFault micro-op, so the micro-op's flags alone are insufficient.
bool
visibleNop(const DynInstPtr &inst)
{
    if (inst->isNop())
        return true;
    const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    return macro && macro->functionalMicroops() == 1 &&
        macro->getExtMachInst().iclass == XED_ICLASS_NOP &&
        !macro->isMicrocodedHint();
}

enum class ImmediateFollower { Unknown, UsesFlags, Independent };

// Look only at work already handed to rename. Do not wait for a later
// packet or inspect bytes on the future path. A partial flag consumer
// must name a CC fragment actually defined by this update.
ImmediateFollower
immediateFollower(const std::deque<DynInstPtr> &delivered)
{
    const auto &update = delivered.front();
    auto *isa = update->tcBase()->getIsaPtr();
    for (size_t n = 1; n < delivered.size(); ++n) {
        const auto &user = delivered[n];
        if (user->isSquashed() || user->getFault() != NoFault)
            break;
        if (visibleNop(user))
            continue;
        for (unsigned i = 0; i < user->numSrcRegs(); ++i) {
            const auto src = user->srcRegIdx(i).flatten(*isa);
            if (!src.is(CCRegClass))
                continue;
            for (unsigned j = 0; j < update->numDestRegs(); ++j) {
                if (src == update->destRegIdx(j).flatten(*isa))
                    return ImmediateFollower::UsesFlags;
            }
        }
        return ImmediateFollower::Independent;
    }
    return ImmediateFollower::Unknown;
}

// A consumer reads before replacing flags. XED includes flags left
// undefined (e.g. ZAPS after IMUL) in a definite write. Conditional
// writes do not kill an older version. Never look through a gap.
bool
liveFlags(CPU *cpu, const std::deque<DynInstPtr> &queue,
          const std::deque<DynInstPtr> &incoming, unsigned width)
{
    const auto &update = queue.front();
    // immediateUpdate already proved the one-op, register-only form.
    const auto *op = static_cast<const X86ISA::MacroopBase *>(
        update->macroop.get());
    auto live = op->getExtMachInst().replacedFlags;
    if (!live)
        return true;
    auto previous = update->seqNum;
    unsigned slots = update->allocationSlots();
    const size_t staged = queue.size() +
        (&queue == &incoming ? 0 : incoming.size());
    for (size_t n = 1; live && slots < width; ++n) {
        const StaticInst *root;
        if (n < staged) {
            const auto &inst = n < queue.size() ? queue[n] :
                                                  incoming[n - queue.size()];
            if (inst->isSquashed() || inst->getFault() || inst->isControl())
                break;
            slots += inst->allocationSlots();
            if (slots > width)
                break;
            previous = inst->seqNum;
            root = inst->macroop.get();
        } else {
            // The decoder can expose flags before transferring the record.
            const auto *record = cpu->frontend->idq->previewSingle(
                n - staged, uint64_t(cpu->curCycle()));
            if (!record || record->thread != update->threadNumber ||
                record->sequence != previous + cpu->instSeqStride() ||
                record->instruction->isControl())
                break;
            ++slots;
            previous = record->sequence;
            root = record->macroop.get();
        }
        const auto *macro = dynamic_cast<const X86ISA::MacroopBase *>(root);
        if (!macro || !macro->getExtMachInst().rawIform)
            break;
        const auto &encoding = macro->getExtMachInst();
        if (live & encoding.readFlags)
            return true;
        live &= ~encoding.replacedFlags;
    }
    return live != 0;
}

}

// clang-format off
std::string Rename::RenameStats::statusStrings[ThreadStatusMax] = {
    "Running",
    "Idle",
    "StartSquash",
    "Squashing",
    "Blocked",
    "Unblocking",
    "SerializeStall",
};

std::string Rename::RenameStats::statusDefinitions[ThreadStatusMax] = {
    "Number of cycles rename is running",
    "Number of cycles rename is idle",
    "Not Used",
    "Number of cycles rename is squashing",
    "Number of cycles rename is blocking",
    "Number of cycles rename is unblocking",
    "Number of cycles rename stalled for serializing inst",
};
// clang-format on

Rename::Rename(CPU *_cpu, const BaseO3CPUParams &params)
    : cpu(_cpu),
      iewToRenameDelay(params.rename->params().fromIEW),
      decodeToRenameDelay(params.frontend ? Cycles(0) : params.decodeToRenameDelay),
      commitToRenameDelay(params.commitToRenameDelay),
      renameWidth(params.rename->params().width),
      simpleLeaMinOffsetBytes(params.rename->params().simpleLeaMinOffsetBytes),
      simpleLeaMaxOffsetBytes(params.rename->params().simpleLeaMaxOffsetBytes),
      renameImmediateLimit(params.rename->params().renameImmediateLimit),
      renameOffsetMergeLimit(params.rename->params().renameOffsetMergeLimit),
      renameOffsets(params.numPhysIntRegs),
      branchCheckpointCapacity(params.rename->params().branchCheckpoints),
      mapRestoreCycles(params.rename->params().mapRestoreCycles),
      numThreads(params.numThreads),
      resourceStallStats(_cpu),
      stats(params.rename)
{
    fatal_if(simpleLeaMinOffsetBytes > 0 || simpleLeaMaxOffsetBytes < 0,
             "Simple LEA offset range must include zero");
    if (renameWidth > MaxWidth)
        fatal("renameWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             renameWidth, static_cast<int>(MaxWidth));

    // @todo: Make into a parameter.
    skidBufferMax = (decodeToRenameDelay + 1) * params.decodeWidth;
    if (params.frontend)
        skidBufferMax = params.frontend->idq->handoffCapacity();
    for (uint32_t tid = 0; tid < MaxThreads; tid++) {
        renameStatus[tid] = Idle;
        renameMap[tid] = nullptr;
        instsInProgress[tid] = 0;
        loadsInProgress[tid] = 0;
        storesInProgress[tid] = 0;
        freeEntries[tid] = {0, 0, 0, 0};
        emptyROB[tid] = true;
        stalls[tid] = {false, false};
        serializeInst[tid] = nullptr;
        serializeOnNextInst[tid] = false;
    }
}

Rename::ResourceStallStats::ResourceStallStats(statistics::Group *parent)
    : statistics::Group(parent, "RESOURCE_STALLS"),
      ADD_STAT(SB, statistics::units::Cycle::get(),
               "Store allocation rejection or continued head store blockage"),
      ADD_STAT(sbUnavailable, statistics::units::Cycle::get(),
               "Complete head group short of store capacity"),
      ADD_STAT(sbOverlapROB, statistics::units::Cycle::get(),
               "Head store shortage coinciding with ROB rejection"),
      ADD_STAT(sbOverlapIQ, statistics::units::Cycle::get(),
               "Head store shortage coinciding with IQ rejection"),
      ADD_STAT(sbOverlapLQ, statistics::units::Cycle::get(),
               "Head store shortage coinciding with load shortage"),
      ADD_STAT(sbOverlapBarrier, statistics::units::Cycle::get(),
               "Store shortage behind a pending ROB head barrier"),
      ADD_STAT(advertisedSlots, statistics::units::Count::get(),
               "Capacity advertised by Rename before feedback delay"),
      ADD_STAT(returnedSQ, statistics::units::Count::get(),
               "Store dispatch credits received by Rename"),
      ADD_STAT(acceptedGroups, statistics::units::Count::get(),
               "Whole allocation groups reserved"),
      ADD_STAT(SCOREBOARD, statistics::units::Cycle::get(),
               "Allocation stalls from serialization, including fence and sequencer waits")
{}

std::string
Rename::name() const
{
    return cpu->name() + ".rename";
}

Rename::RenameStats::RenameStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(status, statistics::units::Cycle::get(),
               "Number of cycles spent in each rename state"),
      ADD_STAT(renamedInsts, statistics::units::Count::get(),
               "Number of instructions processed by rename"),
      ADD_STAT(allocationMemberWaitCycles, statistics::units::Cycle::get(),
               "Thread cycles waiting for the remaining allocation-group members"),
      ADD_STAT(recoveryFirstAllocations, statistics::units::Count::get(),
               "Commit redirects followed by a positive-cost allocation"),
      ADD_STAT(recoveryFirstAllocationCycles, statistics::units::Cycle::get(),
               "Cycles from last redirect at Rename to first allocation"),
      ADD_STAT(directionMisses, statistics::units::Count::get(),
               "Confirmed conditional direction redirects reaching Rename"),
      ADD_STAT(revokedGroups, statistics::units::Count::get(),
               "Allocation groups revoked by conditional direction misses"),
      ADD_STAT(iewWaitCycles, statistics::units::Cycle::get(),
               "Allocation held awaiting IEW cutoff confirmation"),
      ADD_STAT(mapRestoreWaitCycles, statistics::units::Cycle::get(),
               "Map visibility wait after IEW confirmed the cutoff"),
      ADD_STAT(shortBatchCycles, statistics::units::Cycle::get(),
               "Insufficient startup headroom"),
      ADD_STAT(pushUpdatesComputed, statistics::units::Count::get(),
               "Implicit 64-bit register PUSH updates computed at rename"),
      ADD_STAT(pushUpdatesDeferred, statistics::units::Count::get(),
               "Implicit 64-bit register PUSH updates sent to execution"),
      ADD_STAT(simpleLeaComputed, statistics::units::Count::get(),
               "Ready simple 64-bit LEA candidates computed at rename"),
      ADD_STAT(simpleLeaProjected, statistics::units::Count::get(),
               "Simple LEA candidates projected after an unready operand completes"),
      ADD_STAT(simpleLeaOffsetFull, statistics::units::Count::get(),
               "Simple LEA candidates sent to execution because the tracked offset is full"),
      ADD_STAT(immediateComputed, statistics::units::Count::get(),
               "Register immediate updates computed at rename"),
      ADD_STAT(immediateProjected, statistics::units::Count::get(),
               "Register immediate updates waiting for actual source values"),
      ADD_STAT(immediateOffsetFull, statistics::units::Count::get(),
               "Register immediate updates requiring execution at the offset limit"),
      ADD_STAT(immediateFlagUses, statistics::units::Count::get(),
               "Immediate updates executed for a visible flag consumer"),
      ADD_STAT(immediateUnknownFollower, statistics::units::Count::get(),
               "Immediate updates executed because their follower was not visible"),
      ADD_STAT(immediateFlagActions, statistics::units::Count::get(),
               "Projected updates retaining a separate flag action at admission"),
      ADD_STAT(directJumps, statistics::units::Count::get(),
               "Relative jumps computed at rename and resolved at dispatch"),
      ADD_STAT(squashedInsts, statistics::units::Count::get(),
               "Number of squashed instructions processed by rename"),
      ADD_STAT(ROBFullEvents, statistics::units::Count::get(),
               "Number of times rename has blocked due to ROB full"),
      ADD_STAT(IQFullEvents, statistics::units::Count::get(),
               "Number of times rename has blocked due to IQ full"),
      ADD_STAT(LQFullEvents, statistics::units::Count::get(),
               "Number of times rename has blocked due to LQ full"),
      ADD_STAT(SQFullEvents, statistics::units::Count::get(),
               "Number of times rename has blocked due to SQ full"),
      ADD_STAT(fullRegistersEvents, statistics::units::Count::get(),
               "Number of times there has been no free registers"),
      ADD_STAT(fullRegistersByClass, statistics::units::Count::get(),
               "Register classes short on a failed rename check; may overlap"),
      ADD_STAT(renamedOperands, statistics::units::Count::get(),
               "Number of destination operands rename has renamed"),
      ADD_STAT(lookups, statistics::units::Count::get(),
               "Number of register rename lookups that rename has made"),
      ADD_STAT(intLookups, statistics::units::Count::get(),
               "Number of integer rename lookups"),
      ADD_STAT(fpLookups, statistics::units::Count::get(),
               "Number of floating rename lookups"),
      ADD_STAT(vecLookups, statistics::units::Count::get(),
               "Number of vector rename lookups"),
      ADD_STAT(vecPredLookups, statistics::units::Count::get(),
               "Number of vector predicate rename lookups"),
      ADD_STAT(matLookups, statistics::units::Count::get(),
               "Number of matrix rename lookups"),
      ADD_STAT(committedMaps, statistics::units::Count::get(),
               "Number of HB maps that are committed"),
      ADD_STAT(undoneMaps, statistics::units::Count::get(),
               "Number of HB maps that are undone due to squashing"),
      ADD_STAT(serializing, statistics::units::Count::get(),
               "count of serializing insts renamed"),
      ADD_STAT(pauseWaitCycles, statistics::units::Cycle::get(),
               "Rename edges held by a previously admitted PAUSE"),
      ADD_STAT(tempSerializing, statistics::units::Count::get(),
               "count of temporary serializing insts renamed"),
      ADD_STAT(skidInsts, statistics::units::Count::get(),
               "count of insts added to the skid buffer"),
      ADD_STAT(intReturned, statistics::units::Count::get(),
               "count of registers freed and written back to integer free list"),
      ADD_STAT(fpReturned, statistics::units::Count::get(),
               "count of registers freed and written back to floating point free list")

{
    status.init(ThreadStatusMax).flags(statistics::pdf | statistics::nozero);
    for (int i = 0; i < ThreadStatusMax; ++i) {
        status.subname(i, statusStrings[i]);
        status.subdesc(i, statusDefinitions[i]);
    }

    renamedInsts.prereq(renamedInsts);
    squashedInsts.prereq(squashedInsts);

    ROBFullEvents.prereq(ROBFullEvents);
    IQFullEvents.prereq(IQFullEvents);
    LQFullEvents.prereq(LQFullEvents);
    SQFullEvents.prereq(SQFullEvents);
    fullRegistersEvents.prereq(fullRegistersEvents);
    fullRegistersByClass.init(CCRegClass + 1);
    const char *const registerClasses[] = {
        "integer", "floating_point", "vector", "vector_element",
        "vector_predicate", "matrix", "condition_code"
    };
    for (int i = IntRegClass; i <= CCRegClass; ++i)
        fullRegistersByClass.subname(i, registerClasses[i]);

    renamedOperands.prereq(renamedOperands);
    lookups.prereq(lookups);
    intLookups.prereq(intLookups);
    fpLookups.prereq(fpLookups);
    vecLookups.prereq(vecLookups);
    vecPredLookups.prereq(vecPredLookups);
    matLookups.prereq(matLookups);

    committedMaps.prereq(committedMaps);
    undoneMaps.prereq(undoneMaps);
    serializing.flags(statistics::total);
    tempSerializing.flags(statistics::total);
    skidInsts.flags(statistics::total);

    intReturned.prereq(intReturned);
    fpReturned.prereq(fpReturned);
}

void
Rename::regProbePoints()
{
    ppRename = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Rename");
    ppSquashInRename = new ProbePointArg<SeqNumRegPair>(cpu->getProbeManager(),
                                                        "SquashInRename");
}

void
Rename::setFeedback(StageLink<TimeStruct> *tb_ptr)
{
    feedback = tb_ptr;

    feedback->bindFeedback(fromIEW, iewToRenameDelay);

    feedback->bindFeedback(fromCommit, commitToRenameDelay);

    // Setup wire to write information to previous stages.
    feedback->bind(toDecode);
}

void
Rename::setRenameQueue(StageLink<RenameStruct> *rq_ptr)
{
    renameQueue = rq_ptr;

    // Setup wire to write information to future stages.
    renameQueue->bind(toIEW);
}

void
Rename::setDecodeQueue(StageLink<DecodeStruct> *dq_ptr)
{
    decodeQueue = dq_ptr;

    // Setup wire to get information from decode.
    decodeQueue->bind(fromDecode, decodeToRenameDelay);
}

bool
Rename::redirectPending(ThreadID tid) const
{
    return fromCommit->commitInfo[tid].squash;
}

void
Rename::cancelDeliveriesAfter(ThreadID tid, InstSeqNum through)
{
    fatal_if(tid >= numThreads, "Invalid delivery cancellation thread");
    auto &partial = partialGroup[tid];
    while (!partial.empty() && partial.back()->seqNum > through)
        partial.pop_back();
    for (int i = 0; i < fromDecode->size; ++i) {
        const auto &inst = fromDecode->insts[i];
        if (inst->threadNumber == tid && inst->seqNum > through)
            inst->setSquashed();
    }
}

void
Rename::releaseCompleteGroup(ThreadID tid)
{
    auto &partial = partialGroup[tid];
    if (partial.empty() ||
        partial.back()->seqNum != partial.front()->allocationEnd())
        return;
    DPRINTF(FrontendDelivery, "ASSEMBLY_READY first=%llu end=%llu\n",
            partial.front()->seqNum, partial.back()->seqNum);
    for (auto &inst : partial)
        insts[tid].push_back(std::move(inst));
    partial.clear();
}

void
Rename::startupStage()
{
    resetStage();
}

void
Rename::clearStates(ThreadID tid)
{
    x87History[tid].clear();
    clearRecovery(tid);
    resumeSerialize[tid] = false;
    renameStatus[tid] = Idle;
    cancelCheckpoints(tid, 0);
    partialGroup[tid].clear();
    deliveryInternalSyncs[tid] = 0;

    freeEntries[tid].iqEntries = iew_ptr->instQueue.numFreeEntries(tid);
    freeEntries[tid].lqEntries = iew_ptr->ldstQueue.numFreeLoadEntries(tid);
    freeEntries[tid].sqEntries = iew_ptr->ldstQueue.numFreeStoreEntries(tid);
    freeEntries[tid].robEntries = commit_ptr->numROBFreeEntries(tid);
    emptyROB[tid] = true;

    stalls[tid].iew = false;
    serializeInst[tid] = NULL;

    instsInProgress[tid] = 0;
    loadsInProgress[tid] = 0;
    storesInProgress[tid] = 0;

    serializeOnNextInst[tid] = false;
    pendingRenameFence[tid] = 0;
    fullFenceContext[tid] = FullFenceContext::None;
    immediateBlockAnchor[tid] = false;
    pause[tid].clear();

    // Clear out any of this thread's instructions being sent to IEW.
    cpu->renameQueue.visit([tid](RenameStruct &rename_struct) {
        removeCommThreadInsts(tid, rename_struct);
    });

    // Clear out any of this thread's instructions being sent to decode.
    cpu->feedback.visit([tid](TimeStruct &time_struct) {
        time_struct.renameInfo[tid] = {};
        time_struct.renameBlock[tid] = false;
        time_struct.renameUnblock[tid] = false;
    });
}

void
Rename::resetStage()
{
    _status = Inactive;
    std::fill(renameOffsets.begin(), renameOffsets.end(), std::nullopt);

    // Grab the number of free entries directly from the stages.
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        x87History[tid].clear();
        clearRecovery(tid);
        resumeSerialize[tid] = false;
        renameStatus[tid] = Idle;
        cancelCheckpoints(tid, 0);
        partialGroup[tid].clear();
        deliveryInternalSyncs[tid] = 0;

        freeEntries[tid].iqEntries = iew_ptr->instQueue.numFreeEntries(tid);
        freeEntries[tid].lqEntries =
            iew_ptr->ldstQueue.numFreeLoadEntries(tid);
        freeEntries[tid].sqEntries =
            iew_ptr->ldstQueue.numFreeStoreEntries(tid);
        freeEntries[tid].robEntries = commit_ptr->numROBFreeEntries(tid);
        emptyROB[tid] = true;

        stalls[tid].iew = false;
        serializeInst[tid] = NULL;

        instsInProgress[tid] = 0;
        loadsInProgress[tid] = 0;
        storesInProgress[tid] = 0;

        serializeOnNextInst[tid] = false;
        pendingRenameFence[tid] = 0;
        fullFenceContext[tid] = FullFenceContext::None;
        immediateBlockAnchor[tid] = false;
        pause[tid].clear();
    }
}

void
Rename::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}


void
Rename::setRenameMap(UnifiedRenameMap::PerThreadUnifiedRenameMap& rm_ptr)
{
    for (ThreadID tid = 0; tid < numThreads; tid++)
        renameMap[tid] = &rm_ptr[tid];
}

void
Rename::setFreeList(UnifiedFreeList *fl_ptr)
{
    freeList = fl_ptr;
}

void
Rename::setScoreboard(Scoreboard *_scoreboard)
{
    scoreboard = _scoreboard;
}

bool
Rename::isDrained() const
{
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (instsInProgress[tid] != 0 || !historyBuffer[tid].empty() ||
            !x87History[tid].empty() ||
            pendingRenameFence[tid] || pause[tid].busy() ||
            !recovery[tid].held.empty() ||
            !branchCheckpoints[tid].empty() ||
            !partialGroup[tid].empty() ||
            deliveryInternalSyncs[tid] ||
            !skidBuffer[tid].empty() ||
            !insts[tid].empty() ||
            (renameStatus[tid] != Idle && renameStatus[tid] != Running))
            return false;
    }
    return true;
}

void
Rename::takeOverFrom()
{
    resetStage();
}

void
Rename::drainSanityCheck() const
{
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        assert(historyBuffer[tid].empty());
        assert(x87History[tid].empty());
        assert(recovery[tid].held.empty());
        assert(branchCheckpoints[tid].empty());
        assert(partialGroup[tid].empty());
        assert(!deliveryInternalSyncs[tid]);
        assert(insts[tid].empty());
        assert(skidBuffer[tid].empty());
        assert(instsInProgress[tid] == 0);
        assert(!pendingRenameFence[tid]);
        assert(!pause[tid].busy());
    }
}

unsigned
Rename::checkpointsInUse() const
{
    unsigned count = 0;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        count += branchCheckpoints[tid].size();
    return count;
}

void
Rename::releaseCheckpoint(ThreadID tid, InstSeqNum sequence)
{
    if (branchCheckpointCapacity)
        branchCheckpoints[tid].erase(sequence);
}

void
Rename::cancelCheckpoints(ThreadID tid, InstSeqNum through)
{
    auto &live = branchCheckpoints[tid];
    while (!live.empty() && *live.rbegin() > through)
        live.erase(std::prev(live.end()));
}

void
Rename::releaseSquashRegisters(ThreadID tid)
{
    auto &held = recovery[tid].held;
    for (auto reg : held) freeList->addReg(reg);
    held.clear();
}

void
Rename::clearRecovery(ThreadID tid)
{
    recovery[tid].control.clear();
    releaseSquashRegisters(tid);
}

void
Rename::squash(const InstSeqNum &squash_seq_num, ThreadID tid)
{
    auto &episode = recovery[tid];
    const auto &redirect = fromCommit->commitInfo[tid];
    episode.start = uint64_t(cpu->curCycle());
    const auto latency = redirect.restoreAllocator ?
        uint64_t(mapRestoreCycles) : 0;
    episode.control.start(redirect.redirectEpoch, episode.start + latency);
    if (redirect.directionMiss) {
        ++stats.directionMisses;
        stats.revokedGroups += redirect.revokedGroups;
    }
    // A superseding redirect inherits any references not yet released.
    cancelCheckpoints(tid, squash_seq_num);
    if (cpu->stackEngine) {
        // The sequence alone determines the surviving stack offset.
        // Classify the boundary for statistics using the live ROB claim.
        const auto &boundary = redirect.squashInst ?
            redirect.squashInst : redirect.mispredictInst;
        const bool branch = boundary && boundary->seqNum == squash_seq_num &&
            boundary->isControl() && boundary->robClaim.held();
        cpu->stackEngine->squash(tid, squash_seq_num, branch);
    }
    commit_ptr->reorderBuffer().cancelReservations(tid, squash_seq_num);
    iew_ptr->instQueue.cancelReservations(tid, squash_seq_num);
    if (cpu->frontend) cpu->frontend->cancelAfter(squash_seq_num);
    DPRINTF(Rename, "[tid:%i] [squash sn:%llu] Squashing instructions.\n",
        tid,squash_seq_num);

    // Clear the stall signal if rename was blocked or unblocking before.
    // If it still needs to block, the blocking should happen the next
    // cycle and there should be space to hold everything due to the squash.
    if (renameStatus[tid] == Blocked ||
        renameStatus[tid] == Unblocking) {
        toDecode->renameUnblock[tid] = 1;

        resumeSerialize[tid] = false;
        serializeInst[tid] = NULL;
    } else if (renameStatus[tid] == SerializeStall) {
        if (serializeInst[tid]->seqNum <= squash_seq_num) {
            DPRINTF(Rename, "[tid:%i] [squash sn:%llu] "
                "Rename will resume serializing after squash\n",
                tid,squash_seq_num);
            resumeSerialize[tid] = true;
            assert(serializeInst[tid]);
        } else {
            resumeSerialize[tid] = false;
            toDecode->renameUnblock[tid] = 1;

            serializeInst[tid] = NULL;
        }
    } else if (serializeInst[tid] &&
               serializeInst[tid]->seqNum > squash_seq_num) {
        // Handle the case where serializeInst points to an instruction
        // that has been flushed but renameStatus is not SerializeStall.
        // This can happen if the status changed after the serialize
        // instruction was set but before squash occurred.
        DPRINTF(Rename,
                "[tid:%i] [squash sn:%llu] "
                "Clearing flushed serializeInst with seqNum %llu\n",
                tid, squash_seq_num, serializeInst[tid]->seqNum);
        serializeInst[tid] = NULL;
    }

    // Clear serializeOnNextInst to prevent marking flushed instructions
    // as serializing after squash
    serializeOnNextInst[tid] = false;
    immediateBlockAnchor[tid] = false;
    if (pendingRenameFence[tid] > squash_seq_num) {
        pendingRenameFence[tid] = 0;
        fullFenceContext[tid] = FullFenceContext::None;
    } else if (fullFenceContext[tid] == FullFenceContext::Ready) {
        fullFenceContext[tid] = FullFenceContext::None;
    }
    pause[tid].squash(squash_seq_num);

    // Set the status to Squashing.
    renameStatus[tid] = Squashing;

    // Squash any instructions from decode.
    for (int i=0; i<fromDecode->size; i++) {
        if (fromDecode->insts[i]->threadNumber == tid &&
            fromDecode->insts[i]->seqNum > squash_seq_num) {
            fromDecode->insts[i]->setSquashed();
            wroteFeedback = true;
        }

    }

    // Clear the instruction list and skid buffer in case they have any
    // insts in them.
    insts[tid].clear();

    // Clear the skid buffer in case it has any data in it.
    skidBuffer[tid].clear();
    deliveryInternalSyncs[tid] = 0;

    doSquash(squash_seq_num, tid);
}

bool
Rename::waitingForCapacity()
{
    if (instsInProgress[0] || recovery[0].control.active())
        return false;
    if (renameStatus[0] == SerializeStall)
        return !emptyROB[0] && !resumeSerialize[0];
    // A transient width or group failure can clear next cycle.
    // A pending fence needs retirement, and PAUSE has a fixed end.
    if (renameStatus[0] != Blocked)
        return false;
    // Selection follows allocation. A slot might already be free.
    switch (admissionWait) {
      case AdmissionWait::Load:
        return iew_ptr->instQueue.categoryFull(IQUnit::LoadCategory);
      case AdmissionWait::StoreData:
        return iew_ptr->instQueue.categoryFull(IQUnit::StoreDataCategory);
      case AdmissionWait::Math:
        return iew_ptr->instQueue.categoryFull(IQUnit::MathCategory);
      case AdmissionWait::Rob:
        return !skidBuffer[0].empty() && calcFreeROBEntries(0) <
            int(skidBuffer[0].front()->backendSlots());
      case AdmissionWait::ShortBatch:
        return shortBatch(0);
      case AdmissionWait::None:
        break;
    }
    return pendingRenameFence[0] || pauseWait();
}

bool
Rename::scoreboardBlocked(ThreadID tid) const
{
    auto &iq = iew_ptr->instQueue;
    if (cpu->frontend && cpu->frontend->awaitingFarReturn() &&
        iq.serialActive(tid))
        return iq.serialBlocked(tid);
    if (renameStatus[tid] == SerializeStall || iq.serialBlocked(tid))
        return true;
    if (!awaitingDirection(tid))
        return pendingRenameFence[tid];
    // A known change prevents speculative use of the outgoing direction.
    // Older operations and the sequencer body are productive work. Only
    // the head check, setup and final flag publication serialize here.
    if (iq.serialActive(tid))
        return false;
    auto &rob = commit_ptr->reorderBuffer();
    return rob.isEmpty(tid) ||
        rob.readHeadInst(tid)->seqNum >= directionFenceStart[tid];
}

void
Rename::accountBackend(ThreadID tid, uint64_t cycles, bool waiting)
{
    if (!cpu->unhaltedClockStats.running[tid] ||
        (!waiting && fromCommit->commitInfo[tid].squash) ||
        renameStatus[tid] == Squashing || recovery[tid].control.restoring() ||
        recovery[tid].control.waiting())
        return;
    const auto *service = iew_ptr->instQueue.serialService(tid);
    if (service && !service->allocationBlocked())
        return;
    const bool serializing = service || scoreboardBlocked(tid);
    if (!serializing && !stalls[tid].iew && !pause[tid].busy() &&
        (renameStatus[tid] != Blocked || waitingForAllocationMembers))
        return;
    // The admission test runs before the oldest member reserves a slot.
    // Exhausting the admission credit can stop an entire batch even if
    // the SQ has enough room for an individual store.
    const int limit = cpu->frontend ? renameWidth : 1;
    const bool store = !serializing && !pause[tid].busy() &&
        !emptyROB[tid] && calcFreeSQEntries(tid) < limit;
    const bool drain = serializing && iew_ptr->hasStoresToWB(tid);
    auto &activity = cpu->executionActivityStats;
    if (waiting) {
        // Parked intervals have no issue actions. Their last real edge
        // is accounted separately by ExecutionActivityStats::account.
        const auto &state = activity.parkedQueues;
        cpu->topdownStats.blocked(cycles, store || drain || state.loadStages);
        if (store) {
            resourceStallStats.SB += cycles;
            if (!state.storesFull && !(state.nonempty && state.loadStages))
                activity.BOUND_ON_STORES += cycles;
        }
    } else {
        activity.account();
        auto &sample = activity.samples.at(tid);
        // Internal allocations and port grants still follow on this edge.
        sample.backendBlocked = true;
        sample.memoryBlocked = store || drain;
        sample.storeBlocked = store;
        storeRejected |= store;
    }
}

void
Rename::accountWait(uint64_t cycles, unsigned advertised)
{
    accountBackend(0, cycles, true);
    resourceStallStats.advertisedSlots += cycles * advertised;
    if (admissionWait != AdmissionWait::None) {
        stats.status[Unblocking] += cycles;
        if (admissionWait == AdmissionWait::ShortBatch) {
            stats.shortBatchCycles += cycles;
            return;
        }
        if (admissionWait == AdmissionWait::Rob) {
            stats.ROBFullEvents += cycles;
            return;
        }
        using Placement = InstructionQueue::Placement;
        auto reason = Placement::MathFull;
        if (admissionWait == AdmissionWait::Load)
            reason = Placement::LoadFull;
        if (admissionWait == AdmissionWait::StoreData)
            reason = Placement::StoreFull;
        stats.IQFullEvents += cycles;
        iew_ptr->instQueue.countRejection(reason, cycles);
        return;
    }
    const bool fence = pendingRenameFence[0] || renameStatus[0] == SerializeStall;
    if (scoreboardBlocked(0))
        resourceStallStats.SCOREBOARD += cycles;
    // Running can park only with no input. renameInsts() samples such
    // an edge as Idle even when the controller remains in Running.
    auto observed = renameStatus[0];
    if (fence)
        observed = SerializeStall;
    else if (observed == Running)
        observed = Idle;
    stats.status[observed] += cycles;
    if (recovery[0].control.restoring())
        stats.mapRestoreWaitCycles += cycles;
    if (pauseWait()) {
        pause[0].skip(cycles);
        stats.pauseWaitCycles += cycles;
    }
}

void
Rename::advertiseCapacity(ThreadID tid)
{
    const int sq_headroom = calcFreeSQEntries(tid);
    const int rob_headroom = calcFreeROBEntries(tid);
    const int iq_headroom = calcFreeIQEntries(tid);
    const unsigned prf_headroom = renameMap[tid]->minFreeEntries();
    unsigned frontend_blocked = 0;
    if (stalls[tid].iew ||
        (renameStatus[tid] == Blocked && !pendingRenameFence[tid]))
        frontend_blocked |= FrontendCoordinator::RenameSignal;
    if (renameStatus[tid] == Squashing ||
        fromCommit->commitInfo[tid].squash)
        frontend_blocked |= FrontendCoordinator::Recovery;
    if (renameStatus[tid] == SerializeStall || pendingRenameFence[tid])
        frontend_blocked |= FrontendCoordinator::Serialize;
    if (rob_headroom <= 0)
        frontend_blocked |= FrontendCoordinator::FullROB;
    if (iq_headroom <= 0)
        frontend_blocked |= FrontendCoordinator::FullIQ;
    if (sq_headroom <= 0 && calcFreeLQEntries(tid) <= 0)
        frontend_blocked |= FrontendCoordinator::FullLSQ;
    if (prf_headroom == 0)
        frontend_blocked |= FrontendCoordinator::FullPRF;
    frontend_blocked |= batchBlocks(tid);
    auto &receiver = toDecode->renameInfo[tid];
    receiver.receiverValid = true;
    receiver.receiverBlocks = frontend_blocked;
    receiver.receiverCapacity = frontend_blocked ? 0 :
        std::min({renameWidth,
            unsigned(rob_headroom), unsigned(iq_headroom),
            prf_headroom});
    resourceStallStats.advertisedSlots += receiver.receiverCapacity;
}

void
Rename::allocate()
{
    wroteFeedback = false;
    blockThisCycle = false;
    toIEWIndex = 0;

    // A redirect can shorten an older group even on a silent link.
    if (cpu->frontend)
        for (ThreadID tid : *activeThreads)
            releaseCompleteGroup(tid);
    if (fromDecode->size)
        sortInsts();

    storeRejected = false;
    admissionWait = AdmissionWait::None;

    // Check stall and squash signals.
    for (ThreadID tid : *activeThreads) {
        DPRINTF(Rename, "Processing [tid:%i]\n", tid);

        blockThisCycle = false;
        const unsigned first_output = toIEWIndex;
        admitThread(tid);
        const bool serializing = scoreboardBlocked(tid);
        if (serializing)
            ++resourceStallStats.SCOREBOARD;
        cpu->recoveryStats.allocatorState(tid,
            renameStatus[tid] == Squashing ||
            fromCommit->commitInfo[tid].squash);
        unsigned issued_slots = 0;
        for (unsigned i = first_output; i < toIEWIndex; ++i)
            issued_slots += toIEW->insts[i]->allocationSlots();
        if (!issued_slots)
            accountBackend(tid, 1, false);
        auto &episode = recovery[tid];
        if (issued_slots && episode.control.active()) {
            episode.control.granted();
            ++stats.recoveryFirstAllocations;
            stats.recoveryFirstAllocationCycles +=
                uint64_t(cpu->curCycle()) - episode.start;
        }
        if (cpu->collectStoreStalls && issued_slots < renameWidth &&
            toIEWIndex < MaxWidth && renameStatus[tid] != Squashing &&
            !serializing && !pendingRenameFence[tid] &&
            !fromCommit->commitInfo[tid].squash)
            observeStoreShortage(tid);
        if (cpu->frontend)
            cpu->frontend->allocation(toIEWIndex - first_output, issued_slots);
    }

    if (storeRejected)
        ++resourceStallStats.SB;

    updateStatus();

    if (wroteFeedback) {
        DPRINTF(Activity, "Activity this cycle.\n");
        cpu->activityThisCycle();
    }

    for (ThreadID tid : *activeThreads) {
        // If we committed this cycle then doneSeqNum will be > 0
        if (fromCommit->commitInfo[tid].doneSeqNum != 0 &&
            !fromCommit->commitInfo[tid].squash &&
            (renameStatus[tid] != Squashing ||
             recovery[tid].control.restoring())) {
            // Older retirements can still return their physical resources
            // while allocation waits for the restored map.
            removeFromHistory(fromCommit->commitInfo[tid].doneSeqNum,
                                  tid);
        }
    }

    // @todo: make into updateProgress function
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        instsInProgress[tid] -= fromIEW->iewInfo[tid].dispatched;
        loadsInProgress[tid] -= fromIEW->iewInfo[tid].dispatchedToLQ;
        storesInProgress[tid] -= fromIEW->iewInfo[tid].dispatchedToSQ;
        resourceStallStats.returnedSQ += fromIEW->iewInfo[tid].dispatchedToSQ;
        assert(loadsInProgress[tid] >= 0);
        assert(storesInProgress[tid] >= 0);
        assert(instsInProgress[tid] >=0);
    }

}

void
Rename::observeStoreShortage(ThreadID tid)
{
    // An incomplete or squashed group is not a valid allocation candidate.
    // Prefer the oldest queued group, including while rename is blocked.
    InstQueue *queue = nullptr;
    if (!skidBuffer[tid].empty() && !insts[tid].empty())
        queue = skidBuffer[tid].front()->seqNum < insts[tid].front()->seqNum ?
            &skidBuffer[tid] : &insts[tid];
    else if (!skidBuffer[tid].empty())
        queue = &skidBuffer[tid];
    else if (!insts[tid].empty())
        queue = &insts[tid];
    if (!queue || queue->front()->isSquashed() ||
        commit_ptr->reorderBuffer().hasReservation(queue->front()))
        return;

    unsigned count = 0;
    unsigned loads = 0, stores = 0;
    const auto end = queue->front()->allocationEnd();
    auto finish = queue->begin();
    for (; finish != queue->end();) {
        const auto &inst = *finish++;
        if (inst->isSquashed()) return;
        ++count;
        loads += inst->isLoad();
        stores += inst->isStore() || inst->isAtomic();
        if (inst->seqNum == end)
            break;
    }
    if ((*std::prev(finish))->seqNum != end || !stores ||
        count > MaxWidth - toIEWIndex ||
        calcFreeSQEntries(tid) >= int(stores))
        return;

    ++resourceStallStats.sbUnavailable;
    // Re-evaluate overlapping SQ shortages, including head barriers.
    admissionWait = AdmissionWait::None;
    // Count overlap independently of the first failed admission check.
    std::vector<DynInstPtr> group(queue->begin(), finish);
    auto &rob = commit_ptr->reorderBuffer();
    const bool rob_full = !rob.canReserve(group);
    const bool iq_full = iew_ptr->instQueue.checkPlacement(group) !=
                         InstructionQueue::Placement::Ready;
    const bool lq_full = loads && calcFreeLQEntries(tid) < int(loads);
    bool barrier = false;
    if (!rob.isEmpty(tid)) {
        const auto &head = rob.readHeadInst(tid);
        barrier = !head->isSquashed() && !head->isExecuted() &&
            (head->isReadBarrier() || head->isWriteBarrier());
    }
    if (rob_full) ++resourceStallStats.sbOverlapROB;
    if (iq_full) ++resourceStallStats.sbOverlapIQ;
    if (lq_full) ++resourceStallStats.sbOverlapLQ;
    if (barrier) ++resourceStallStats.sbOverlapBarrier;
    // A blocked Rename stage does not necessarily retry the SQ check.
    // Count the continuing shortage once per cycle, with no new claim
    // on a partial group, a coincident queue limit or a draining fence.
    if (renameStatus[tid] == Blocked && !rob_full && !iq_full &&
        !lq_full && !barrier && !pause[tid].busy())
        storeRejected = true;
}

void
Rename::updateAdmission(ThreadID tid)
{
    auto &status = renameStatus[tid];
    const auto &signal = fromCommit->commitInfo[tid];
    receiveCredits(tid);
    if (signal.squash) {
        squash(signal.doneSeqNum, tid);
        if (signal.squashAllArch &&
            std::any_of(cpu->segmentContextWrites[tid].begin(),
                        cpu->segmentContextWrites[tid].end(),
                        [](const auto &e) { return e.second.pending; }))
            cpu->segmentContextSquashed(tid, signal.archSquashEpoch,
                                        signal.archRetiredThrough);
        return;
    }

    if (cpu->segmentContextNeedsRelease[tid]) {
        if (cpu->segmentSquashCompleted[tid] <
            cpu->segmentSquashRequired[tid]) {
            cpu->activityThisCycle();
            block(tid);
            return;
        }
        if (cpu->segmentRetiredThrough[tid])
            removeFromHistory(cpu->segmentRetiredThrough[tid], tid);
    }

    auto &control = recovery[tid].control;
    if (control.observe(uint64_t(cpu->curCycle())))
        releaseSquashRegisters(tid);
    if (control.waiting() || control.restoring()) {
        if (control.waiting())
            ++stats.iewWaitCycles;
        else
            ++stats.mapRestoreWaitCycles;
        cpu->activityThisCycle();
        return;
    }

    cpu->segmentContextNeedsRelease[tid] = false;
    if (cpu->segmentContextSafe[tid] &&
        !cpu->flushSegmentContextWrites(tid)) {
        cpu->activityThisCycle();
        block(tid);
        return;
    }

    // Advance PAUSE once, even under downstream backpressure.
    const auto edge = pause[tid].busy() ? pause[tid].tick() :
                                          PauseService::Edge::Open;
    if (edge != PauseService::Edge::Open) {
        if (edge == PauseService::Edge::Active)
            cpu->unhaltedClockStats.accountPause(1);
        ++stats.pauseWaitCycles;
        cpu->activityThisCycle();
        block(tid);
    } else if (stalls[tid].iew || pendingRenameFence[tid] ||
               iew_ptr->instQueue.serialActive(tid)) {
        cpu->activityThisCycle();
        block(tid);
    } else if (status == SerializeStall &&
               (!emptyROB[tid] || instsInProgress[tid])) {
        if (!instsInProgress[tid] &&
            commit_ptr->reorderBuffer().isEmpty(tid) &&
            iew_ptr->hasStoresToWB(tid))
            iew_ptr->ldstQueue.waitForStoreDrain(tid);
        block(tid);
    } else if (status == Squashing) {
        status = resumeSerialize[tid] ? SerializeStall : Running;
    } else if (status == Blocked || status == SerializeStall) {
        const bool reinsert = status == SerializeStall;
        status = Unblocking;
        unblock(tid);
        if (reinsert) {
            auto &queue = skidBuffer[tid].empty() ? insts[tid] : skidBuffer[tid];
            serializeInst[tid]->clearSerializeBefore();
            queue.push_front(std::move(serializeInst[tid]));
        }
    }
}

void
Rename::admitThread(ThreadID tid)
{
    // Even a closed thread must publish capacity and account for stalls.
    updateAdmission(tid);
    if (cpu->frontend)
        advertiseCapacity(tid);

    const auto status = renameStatus[tid];
    if (status == Blocked || status == Squashing) {
        ++stats.status[pendingRenameFence[tid] ? SerializeStall : status];
    } else if (status == SerializeStall) {
        ++stats.status[SerializeStall];
        if (resumeSerialize[tid]) {
            resumeSerialize[tid] = false;
            block(tid);
            toDecode->renameUnblock[tid] = false;
        }
    } else {
        renameInsts(tid);
        if (status != Unblocking)
            return;
        if (validInsts())
            skidInsert(tid);
        // Reopen supply if the rest of the group is still upstream.
        if (waitingForAllocationMembers && !blockThisCycle) {
            while (!skidBuffer[tid].empty()) {
                insts[tid].push_front(std::move(skidBuffer[tid].back()));
                skidBuffer[tid].pop_back();
            }
        }
        unblock(tid);
    }
}

// The offset belongs to a physical version, even after writeback or a
// register move. Revisit the actual sources of this grant, not today's RAT.
bool
Rename::usesFoldedInput(const DynInstPtr &inst, uint64_t inputs) const
{
    for (; inputs; inputs &= inputs - 1) {
        const auto source = findLsbSet(inputs);
        const auto &parts = inst->sourceSegments(source);
        if (parts.empty()) {
            if (hasFoldedOffset(inst->renamedSrcIdx(source)))
                return true;
        } else {
            for (const auto &part : parts)
                if (hasFoldedOffset(part.reg))
                    return true;
        }
    }
    return false;
}

// One local decision spans the probe and the successful rename. A
// rejected candidate is classified again against the next available map.
struct Rename::ValueChoice
{
    StackEngine::Decision stack;
    int64_t offset = 0;
    ImmediateFollower follower = ImmediateFollower::Independent;
    bool offsetFull = false;
    bool trackOffset = false;
    bool arithmetic = false;
    bool directJump = false;
};

static void
setStackDemand(const DynInstPtr &inst, const StackEngine::Decision &decision)
{
    inst->stackTrackedWrite = decision.trackedWrite;
    inst->stackAbsorbed = decision.absorbedUpdate;
    if (inst->stackAbsorbed) {
        inst->stageDemand.robUnits = 0;
        inst->stageDemand.schedulerActions = 0;
        inst->stageDemand.schedulerUnits = 0;
    }
}

void
Rename::classifyValue(ThreadID tid, const InstQueue &queue, ValueChoice &choice,
                      unsigned remaining_slots)
{
    const auto &inst = queue.front();
    if (cpu->stackEngine)
        setStackDemand(inst, choice.stack);
    choice.directJump = cpu->frontend && relativeJump(inst);
    if ((choice.directJump || isInternalConstant(inst)) &&
        inst->getFault() == NoFault) {
        // PC and CS are actual functional operands, not predicted values.
        // Preserve ordinary execution if any source is still unready.
        auto *isa = inst->tcBase()->getIsaPtr();
        bool ready = true;
        for (unsigned i = 0; i < inst->numSrcRegs(); ++i) {
            const auto reg = inst->srcRegIdx(i).flatten(*isa);
            if (reg.is(IntRegClass) && !reg.regClass().isFunctional(reg)) {
                for (const auto &part : renameMap[tid]->segments(reg).sources)
                    ready &= scoreboard->getReg(part.reg);
            } else {
                ready &= scoreboard->getReg(renameMap[tid]->lookup(reg));
            }
        }
        inst->renameValue.select(ready, true);
        if (!choice.directJump)
            inst->stageDemand.robUnits = ready ? 0 : 1;
        inst->stageDemand.schedulerUnits = ready ? 0 : 1;
        inst->stageDemand.schedulerActions = ready ? 0 : 1;
    }
    RegId offsetBase;
    int64_t displacement = 0;
    choice.arithmetic = cpu->frontend &&
        immediateUpdate(inst, renameImmediateLimit, offsetBase, displacement);
    if (cpu->frontend &&
        (choice.arithmetic || simpleLea(
            inst, renameImmediateLimit, offsetBase, displacement)) &&
        !renameMap[tid]->hasSegments(offsetBase) &&
        !renameMap[tid]->hasSegments(inst->destRegIdx(0).flatten(
            *inst->tcBase()->getIsaPtr()))) {
        auto *isa = inst->tcBase()->getIsaPtr();
        const auto source = renameMap[tid]->lookup(offsetBase);
        const auto dest = renameMap[tid]->lookup(inst->destRegIdx(0).flatten(*isa));
        bool ready = !source->isPinned() && !dest->isPinned();
        for (unsigned i = 0; i < inst->numSrcRegs(); ++i)
            ready &= scoreboard->getReg(renameMap[tid]->lookup(
                inst->srcRegIdx(i).flatten(*isa)));
        const int64_t previous = renameOffsets[source->index()].value_or(0);
        choice.offset = previous + displacement;
        const bool ordinary = !source->isPinned() && !dest->isPinned();
        choice.offsetFull = ordinary && (choice.offset < simpleLeaMinOffsetBytes ||
            choice.offset > simpleLeaMaxOffsetBytes ||
            !canMergeOffset(previous, choice.offset, renameOffsetMergeLimit));
        choice.trackOffset = ordinary && !choice.offsetFull;
        bool split = false;
        if (choice.trackOffset && choice.arithmetic) {
            const auto &timing = inst->staticInst->actionTiming;
            if (FUPool::explicitAction(inst) &&
                !timing->edges.empty() && inst->staticInst->edgeActionIsPure()) {
                // A partial batch closes at the edge. Neither a MITE
                // bubble nor a backend stall leaves a second boundary
                // halfway through the next cycle's allocation group.
                split = liveFlags(cpu, queue, insts[tid], remaining_slots);
            } else {
                choice.follower = immediateFollower(queue);
                choice.trackOffset =
                    choice.follower == ImmediateFollower::Independent &&
                    !immediateBlockAnchor[tid];
            }
        }
        if (split)
            inst->renameValue.split();
        else
            inst->renameValue.select(choice.trackOffset, ready);
        inst->stageDemand.schedulerUnits = inst->renameValue.bypassesIQ() ? 0 : 1;
        inst->stageDemand.schedulerActions = inst->stageDemand.schedulerUnits;
    }
    if (inst->allocationGroup || inst->getFault() != NoFault)
        return;
    if (inst->numSrcRegs() == 3 && inst->numDestRegs() == 1 &&
        (inst->staticInst->isFullGprMove() ||
         inst->staticInst->isZeroExtendingGprMove())) {
        // Source 1 holds the actual GPR. The other two source slots are
        // old-destination placeholders used by the MOV templates.
        auto *isa = inst->tcBase()->getIsaPtr();
        const auto source = inst->srcRegIdx(1).flatten(*isa);
        const auto dest = inst->destRegIdx(0).flatten(*isa);
        const bool eligible = source.is(IntRegClass) && dest.is(IntRegClass) &&
            source != dest && !renameMap[tid]->hasSegments(source) &&
            !renameMap[tid]->hasSegments(dest) &&
            !(inst->staticInst->stackOperands.reads && cpu->stackEngine &&
              cpu->stackEngine->offset(tid) != 0) &&
            !renameMap[tid]->lookup(source)->isPinned() &&
            !renameMap[tid]->lookup(dest)->isPinned();
        if (inst->staticInst->isFullGprMove()) {
            inst->eliminatedMove = eligible;
        } else {
            // A 32-bit move still needs a destination to clear the high bits.
            inst->renameValue.select(eligible, eligible &&
                scoreboard->getReg(renameMap[tid]->lookup(source)));
            if (eligible) {
                inst->stageDemand.schedulerActions = 0;
                inst->stageDemand.schedulerUnits = 0;
            }
        }
    }
    if (inst->staticInst->isFullXmmMove() &&
        inst->numSrcRegs() == 2 && inst->numDestRegs() == 2) {
        auto *isa = inst->tcBase()->getIsaPtr();
        inst->eliminatedMove = true;
        for (unsigned lane = 0; lane < 2; ++lane) {
            const auto source = inst->srcRegIdx(lane).flatten(*isa);
            const auto dest = inst->destRegIdx(lane).flatten(*isa);
            inst->eliminatedMove &= source.is(FloatRegClass) &&
                dest.is(FloatRegClass) &&
                !renameMap[tid]->hasSegments(source) &&
                !renameMap[tid]->hasSegments(dest) &&
                !renameMap[tid]->lookup(source)->isPinned() &&
                !renameMap[tid]->lookup(dest)->isPinned();
        }
    }
}

void
Rename::renameX87(const DynInstPtr &inst, ThreadID tid)
{
    const auto *op = dynamic_cast<const X86ISA::X86StaticInst *>(
        inst->staticInst.get());
    if (!op || !(op->renameX87 || op->entersMmx))
        return;
    auto &history = x87History[tid];
    X86ISA::X87StackState state;
    if (history.empty()) {
        state.top = cpu->readMiscRegNoEffect(X86ISA::misc_reg::X87Top, tid);
        state.tags = cpu->readMiscRegNoEffect(X86ISA::misc_reg::Ftw, tid);
        state.status = cpu->readMiscRegNoEffect(X86ISA::misc_reg::Fsw, tid);
    } else {
        state = history.back().after;
    }
    if (op->entersMmx) {
        state.top = 0;
        state.tags = 0;
    } else {
        // All three FP80 views bind against the same input TOP. Even a
        // pop without a register destination must have a squash boundary.
        inst->x87Before = state;
        if (op->machInst.iclass == XED_ICLASS_EMMS) {
            state.top = 0;
            state.tags = 0xffff;
        } else if (op->x87Adjustment) {
            state.adjust(op->x87Adjustment);
        } else if (op->machInst.iclass == XED_ICLASS_FCHS ||
                   op->machInst.iclass == XED_ICLASS_FABS) {
            state.status &= ~X86ISA::CC1Bit;
        } else {
            return;
        }
    }
    history.push_back({inst->seqNum, state});
}

void
Rename::bindValue(ThreadID tid, const DynInstPtr &inst, const ValueChoice &choice)
{
    renameX87(inst, tid);
    renameSrcRegs(inst, inst->threadNumber);
    renameDestRegs(inst, inst->threadNumber);
    if (choice.trackOffset) {
        renameOffsets[inst->renamedDestIdx(0)->index()] = choice.offset;
        if (inst->renameValue.offsetWaiting())
            ++stats.immediateFlagActions;
        if (inst->renameValue.direct())
            ++(choice.arithmetic ? stats.immediateComputed : stats.simpleLeaComputed);
        else
            ++(choice.arithmetic ? stats.immediateProjected : stats.simpleLeaProjected);
    } else if (choice.offsetFull) {
        ++(choice.arithmetic ? stats.immediateOffsetFull : stats.simpleLeaOffsetFull);
    } else if (choice.follower == ImmediateFollower::UsesFlags) {
        ++stats.immediateFlagUses;
    } else if (choice.follower == ImmediateFollower::Unknown) {
        ++stats.immediateUnknownFollower;
    }
    if (inst->coreFunctionalFacts)
        inst->coreFunctionalFacts->completeNormalization();
    if (inst->renameValue.deferred() && inst->staticInst->isZeroExtendingGprMove())
        ++cpu->moveEliminationStats.accepted;
    if (inst->renameValue.direct()) {
        const bool move = inst->staticInst->isZeroExtendingGprMove();
        const bool internal_constant = choice.directJump || isInternalConstant(inst);
        // The source was ready before the allocation was reserved.
        // Execute the actual zero-extension/update into the new PRF.
        if (internal_constant || choice.trackOffset) {
            for (unsigned i = 0; i < inst->numSrcRegs(); ++i)
                panic_if(!scoreboard->getReg(inst->renamedSrcIdx(i)),
                    "Rename result source became unready after admission");
        } else {
            panic_if(!scoreboard->getReg(inst->renamedSrcIdx(move ? 1 : 0)),
                     "Rename-computed source became unready after admission");
        }
        inst->execute();
        panic_if(inst->getFault() != NoFault,
                 "Rename-computed operation faulted");
        if (cpu->resultForwarding)
            cpu->resultForwarding->track(inst, false);
        for (unsigned i = 0; i < inst->numDestRegs(); ++i)
            scoreboard->setReg(inst->renamedDestIdx(i));
        inst->renameValue.publish();
        inst->setExecuted();
        inst->setResultsWoken();
        if (choice.directJump)
            ++stats.directJumps;
        else if (move)
            ++cpu->moveEliminationStats.accepted;
        else if (!internal_constant && !choice.trackOffset)
            ++stats.pushUpdatesComputed;
    } else if (!cpu->stackEngine &&
               isImplicitPushUpdate(inst)) {
        ++stats.pushUpdatesDeferred;
    }
    if (cpu->stackEngine) {
        const bool reads = inst->staticInst->stackOperands.reads;
        if (reads && !inst->stackSync)
            inst->stackSourceDelta = cpu->stackEngine->offset(tid);
        if (reads || choice.stack.trackedWrite ||
            choice.stack.fallback || inst->stackSync) {
            DPRINTF(StackEngine,
                "[tid:%u] [sn:%llu] PC:%s op=%s base-delta=%lld "
                "source-delta=%lld reads=%u tracked=%u absorbed=%u step=%lld fallback=%u\n",
                tid, inst->seqNum, inst->pcState(), inst->staticInst->getName(),
                cpu->stackEngine->offset(tid),
                inst->stackSourceDelta,
                reads, choice.stack.trackedWrite,
                choice.stack.absorbedUpdate, choice.stack.increment,
                choice.stack.fallback);
        }
        if (inst->stackSync || choice.stack.trackedWrite) {
            const int64_t after = inst->stackSync ? 0 :
                cpu->stackEngine->offset(tid) + choice.stack.increment;
            cpu->stackEngine->record(tid, inst->seqNum, after);
            if (choice.stack.trackedWrite) cpu->stackEngine->noteTracked();
        }
        if (choice.stack.fallback)
            cpu->stackEngine->noteFallback();
        if (inst->isControl())
            cpu->stackEngine->noteBranch();
    }
    if (inst->eliminatedMove) {
        inst->setExecuted();
        inst->setResultsWoken();
        ++cpu->moveEliminationStats.accepted;
    }
}

bool
Rename::needsCheckpoint(const DynInstPtr &inst) const
{
    return branchCheckpointCapacity && inst->isControl() &&
        !inst->staticInst->isMicrocodeControl();
}

bool
Rename::canAdmitGroup(ThreadID tid, const InstQueue &queue, unsigned width)
{
    const auto &inst = queue.front();
    unsigned group_slots = 0, checkpoints = 0;
    for (const auto &member : queue) {
        group_slots += member->allocationSlots();
        checkpoints += needsCheckpoint(member);
        // The head was classified before the sync decision above.
        // Only later members need a provisional stack decision.
        if (member != inst && cpu->stackEngine)
            setStackDemand(member, cpu->stackEngine->classify(member));
        if (!cpu->stackEngine && isImplicitPushUpdate(member)) {
            auto *isa = member->tcBase()->getIsaPtr();
            const auto rsp = X86ISA::int_reg::Rsp.flatten(*isa);
            auto source = renameMap[tid]->lookup(rsp);
            const bool ready =
                !renameMap[tid]->hasSegments(rsp) &&
                !source->isPinned() && scoreboard->getReg(source);
            member->renameValue.select(ready, true);
            member->stageDemand.schedulerActions = ready ? 0 : 1;
            member->stageDemand.schedulerUnits =
                member->stageDemand.schedulerActions;
        }
        groupMembers.push_back(member);
        if (member->seqNum == inst->allocationEnd())
            break;
    }
    fatal_if(groupMembers.size() > MaxWidth,
             "Allocation group exceeds Rename's maximum member count");
    if (groupMembers.back()->seqNum != inst->allocationEnd()) {
        waitingForAllocationMembers = true;
        ++stats.allocationMemberWaitCycles;
        return false;
    }
    if (groupMembers.size() > MaxWidth - toIEWIndex || group_slots > width)
        return false;
    if (checkpoints && checkpointsInUse() + checkpoints > branchCheckpointCapacity)
        return false;
    if (!commit_ptr->reorderBuffer().canReserve(groupMembers)) {
        incrFullStat(ROB);
        if (!toIEWIndex && groupMembers.size() == 1 && !inst->isMemRef())
            admissionWait = AdmissionWait::Rob;
        return false;
    }
    auto &iq = iew_ptr->instQueue;
    const auto placement = iq.checkPlacement(groupMembers, &groupQueues);
    if (placement != InstructionQueue::Placement::Ready) {
        incrFullStat(IQ);
        iq.countRejection(placement);
        // Only a complete first group with a fixed demand can wait on
        // one category. A store can have distinct address and data ops.
        if (!toIEWIndex) {
            if (placement == InstructionQueue::Placement::LoadFull &&
                groupMembers.size() == 1) {
                admissionWait = AdmissionWait::Load;
            } else if (placement == InstructionQueue::Placement::MathFull &&
                       groupMembers.size() == 1 && !inst->renameValue.active()) {
                admissionWait = AdmissionWait::Math;
            } else if (placement == InstructionQueue::Placement::StoreFull &&
                       std::all_of(groupMembers.begin(), groupMembers.end(),
                           [](const auto &member) {
                               return member->isStore() || member->isStoreData();
                           })) {
                admissionWait = AdmissionWait::StoreData;
            }
        }
        return false;
    }

    unsigned loads = 0, stores = 0, int_entries = 0, float_entries = 0, wide = 0;
    std::array<unsigned, CCRegClass + 1> fragments{};
    for (const auto &member : groupMembers) {
        loads += member->isLoad();
        stores += member->isStore() || member->isAtomic();
        if (member->eliminatedMove)
            continue;
        for (unsigned c = 0; c < fragments.size(); ++c)
            fragments[c] += member->numDestRegs(RegClassType(c));
        if (member->stackTrackedWrite) {
            auto *isa = member->tcBase()->getIsaPtr();
            for (unsigned i = 0; i < member->numDestRegs(); ++i)
                if (member->destRegIdx(i).flatten(*isa) ==
                    X86ISA::int_reg::Rsp.flatten(*isa))
                    --fragments[IntRegClass];
        }
        int_entries += member->hardwareDestEntries(IntRegClass);
        const auto fp = member->hardwareDestEntries(FloatRegClass);
        float_entries += fp;
        if (fp) wide += member->stageDemand.floatWideEntries;
    }
    const bool lq_full = loads && calcFreeLQEntries(tid) < int(loads);
    const bool sq_full = stores && calcFreeSQEntries(tid) < int(stores);
    if (lq_full || sq_full) {
        if (sq_full)
            storeRejected = true;
        incrFullStat(lq_full ? LQ : SQ);
        return false;
    }

    bool registers_available =
        int_entries <= freeList->numFreeIntEntries() &&
        float_entries <= freeList->numFreeFloatEntries() &&
        wide <= freeList->numFreeFloatWideEntries();
    if (int_entries > freeList->numFreeIntEntries())
        ++stats.fullRegistersByClass[IntRegClass];
    if (float_entries > freeList->numFreeFloatEntries() ||
        wide > freeList->numFreeFloatWideEntries())
        ++stats.fullRegistersByClass[FloatRegClass];
    for (unsigned c = 0; c < fragments.size(); ++c) {
        if (fragments[c] > renameMap[tid]->numFreeEntries(RegClassType(c))) {
            registers_available = false;
            ++stats.fullRegistersByClass[c];
        }
    }
    if (!registers_available)
        ++stats.fullRegistersEvents;
    return registers_available;
}

void
Rename::reserveGroup(ThreadID tid, const DynInstPtr &inst)
{
    auto &rob = commit_ptr->reorderBuffer();
    if (cpu->coreFunctionalObservation && !inst->coreFunctionalFacts) {
        inst->coreFunctionalFacts = std::make_unique<CoreFunctionalSnapshot>(
            inst->numSrcRegs(), inst->numDestRegs());
    }
    // Nothing above this point has acquired downstream capacity. Once
    // admitted, these reservations survive pipeline delay and cannot be
    // stolen by a younger allocation or a memory replay.
    for (const auto &member : groupMembers) {
        rob.reserve(member);
        if (needsCheckpoint(member)) {
            panic_if(!branchCheckpoints[tid].insert(member->seqNum).second,
                     "Duplicate branch checkpoint reservation");
        }
    }
    if (!groupMembers.empty()) ++resourceStallStats.acceptedGroups;
    iew_ptr->instQueue.reserve(groupMembers, groupQueues);

    if (inst->allocatesInternalLoadValue()) {
        assert(groupMembers.size() ==
               (inst->allocationGroup->branch ? 3 : 2));
        const auto &consumer = groupMembers[1];
        assert(consumer->macroInstance == inst->macroInstance &&
               consumer->retirementKey() == inst->retirementKey());
        inst->internalLoadValue = std::make_shared<InternalLoadValue>();
        consumer->internalLoadValue = inst->internalLoadValue;
    }
}

void
Rename::deliverMember(ThreadID tid, const DynInstPtr &inst, unsigned slots)
{
    if (cpu->frontend && !inst->stackSync)
        cpu->frontend->accepted(inst->seqNum);
    if (cpu->frontend && inst->stackSync) {
        panic_if(!deliveryInternalSyncs[tid],
                 "Missing internal stack synchronization");
        --deliveryInternalSyncs[tid];
    }
    if (inst->bypassesIQ()) {
        if (inst->staticInst->isZeroIdiom() && inst->getFault() == NoFault) {
            cpu->zeroIdiom->admit(inst);
            if (cpu->resultForwarding)
                cpu->resultForwarding->track(inst, false);
            for (RegIndex i = 0; i < inst->numDestRegs(); ++i)
                scoreboard->setReg(inst->renamedDestIdx(i));
        }
    }

    if (inst->isAtomic() || inst->isStore()) {
        storesInProgress[tid]++;
    } else if (inst->isLoad()) {
        loadsInProgress[tid]++;
    }

    cpu->recordAllocatedUops(slots, inst);
    // Notify potential listeners that source and destination registers for
    // this instruction have been renamed.
    ppRename->notify(inst);

    inst->renameEndTick = curTick() - inst->fetchTick;

    // Put instruction in rename queue.
    toIEW->insts[toIEWIndex] = inst;
    ++(toIEW->size);

    // Increment which instruction we're on.
    ++toIEWIndex;

    const bool nop = visibleNop(inst);
    if (inst->isControl())
        immediateBlockAnchor[tid] = inst->isUncondCtrl() ||
            (inst->readPredTaken() && inst->readPredTarg().instAddr() <=
                                     inst->pcState().instAddr());
    else if (!nop)
        immediateBlockAnchor[tid] = false;

    const auto ordering_root = (inst->macroop ? inst->macroop :
                                inst->staticInst)->timingTrait;
    const bool rename_complete = inst->isExecuted() &&
        (inst->staticInst->isZeroIdiom() || inst->eliminatedMove ||
         (inst->staticInst->isZeroExtendingGprMove() &&
          inst->renameValue.active()));
    if (!nop && !rename_complete && ordering_root !=
        StaticInst::TimingTrait::ArchitecturalLoadFence)
        fullFenceContext[tid] = FullFenceContext::None;
    if (inst->staticInst->isArchitecturalLfence())
        fullFenceContext[tid] = FullFenceContext::None;

    if (cpu->pauseServiceCycles &&
        !inst->staticInst->isArchitecturalPause())
        pause[tid].interveningInstruction();
    if (cpu->frontend && inst->staticInst->isArchitecturalLfence())
        iew_ptr->instQueue.reserveExecutionFence(inst);
}

unsigned
Rename::batchBlocks(ThreadID tid)
{
    // Check returned credits once at the boundary, before taking any
    // member. This does not reserve a full batch. The actual
    // operation groups still acquire and return their exact claims.
    if (!cpu->frontend || emptyROB[tid])
        return 0;
    const int width = renameWidth;
    unsigned reasons = 0;
    if (calcFreeROBEntries(tid) < width)
        reasons |= FrontendCoordinator::FullROB;
    if (!iew_ptr->instQueue.hasBatchRoom(renameWidth))
        reasons |= FrontendCoordinator::FullIQ;
    if (calcFreeLQEntries(tid) < width || calcFreeSQEntries(tid) < width)
        reasons |= FrontendCoordinator::FullLSQ;
    if (branchCheckpointCapacity && checkpointsInUse() +
            std::min(renameWidth, branchCheckpointCapacity) >
            branchCheckpointCapacity)
        reasons |= FrontendCoordinator::RenameSignal;
    return reasons;
}

bool
Rename::shortBatch(ThreadID tid)
{
    return !emptyROB[tid] && (calcFreeIQEntries(tid) < int(renameWidth) ||
           renameMap[tid]->minFreeEntries() < renameWidth || batchBlocks(tid));
}

void
Rename::renameInsts(ThreadID tid)
{
    waitingForAllocationMembers = false;
    // Instructions can be either in the skid buffer or the queue of
    // instructions coming from decode, depending on the status.
    auto &insts_to_rename = renameStatus[tid] == Unblocking ?
        skidBuffer[tid] : insts[tid];
    int insts_available = insts_to_rename.size();

    // Check the decode queue to see if instructions are available.
    // If there are no available instructions to rename, then do nothing.
    if (insts_available == 0) {
        DPRINTF(Rename, "[tid:%i] Nothing to do, breaking out early.\n",
                tid);
        // Should I change status to idle?
        ++stats.status[Idle];
        return;
    } else if (renameStatus[tid] == Unblocking) {
        ++stats.status[Unblocking];
    } else if (renameStatus[tid] == Running) {
        ++stats.status[Running];
    }

    DPRINTF(Rename,
            "[tid:%i] "
            "%i available instructions to send iew.\n",
            tid, insts_available);

    DPRINTF(Rename,
            "[tid:%i] "
            "%i insts pipelining from Rename | "
            "%i insts dispatched to IQ last cycle.\n",
            tid, instsInProgress[tid], fromIEW->iewInfo[tid].dispatched);

    // Handle serializing the next instruction if necessary.
    if (serializeOnNextInst[tid]) {
        if (emptyROB[tid] && instsInProgress[tid] == 0) {
            // ROB already empty; no need to serialize.
            serializeOnNextInst[tid] = false;
        } else if (!insts_to_rename.empty()) {
            insts_to_rename.front()->setSerializeBefore();
        }
    }

    int renamed_insts = 0;
    unsigned renamed_slots = 0;
    unsigned renamed_backend_slots = 0;
    auto &rob = commit_ptr->reorderBuffer();
    while (insts_available && toIEWIndex < MaxWidth &&
           (renamed_slots < renameWidth ||
            !insts_to_rename.front()->allocationSlots())) {
        DynInstPtr inst = insts_to_rename.front();
        groupMembers.clear();
        groupQueues.clear();
        if (inst->isSquashed()) {
            ++stats.squashedInsts;
            if (cpu->frontend && inst->stackSync) {
                panic_if(!deliveryInternalSyncs[tid],
                         "Missing internal stack synchronization");
                --deliveryInternalSyncs[tid];
            }
            insts_to_rename.pop_front();
            --insts_available;
            continue;
        }
        const bool reserved = rob.hasReservation(inst);
        if (cpu->frontend && !renamed_insts && !reserved && shortBatch(tid)) {
            ++stats.shortBatchCycles;
            // No other member can arrive and change SQ shortage accounting.
            if (inst->allocationEnd() == inst->seqNum)
                admissionWait = AdmissionWait::ShortBatch;
            break;
        }

        ValueChoice choice;
        if (cpu->stackEngine)
            choice.stack = cpu->stackEngine->classify(inst);
        if (choice.stack.sync && !inst->stackSyncSatisfied) {
            inst->stackSyncSatisfied = true;
            if (cpu->frontend) {
                ++deliveryInternalSyncs[tid];
                panic_if(deliveryInternalSyncs[tid] > 1,
                         "Multiple pending internal stack synchronizations");
            }
            insts_to_rename.push_front(
                cpu->stackEngine->makeSync(inst, choice.stack.reason));
            ++insts_available;
            continue;
        }
        classifyValue(tid, insts_to_rename, choice,
                      renameWidth - renamed_slots);
        const unsigned slots = inst->allocationSlots();
        const unsigned backend_slots = inst->backendSlots();
        if (slots > renameWidth - renamed_slots)
            break;

        // The head probes every member. Followers already own their ROB
        // and IQ claims but still need the current register mapping.
        if (!reserved &&
            !canAdmitGroup(tid, insts_to_rename, renameWidth - renamed_slots))
            break;
        if (!renameMap[tid]->canRename(inst)) {
            ++stats.fullRegistersEvents;
            for (int i = IntRegClass; i <= CCRegClass; ++i) {
                if (!renameMap[tid]->canRename(inst, RegClassType(i)))
                    ++stats.fullRegistersByClass[i];
            }
            break;
        }

        insts_to_rename.pop_front();
        // Serializing successors does not order this writer against an
        // older non-serializing write to the same fixed register.
        if (inst->numDestRegs(MiscRegClass))
            handleMiscRegWaW(inst, tid);
        if (cpu->frontend && inst->staticInst->isArchitecturalLfence())
            inst->followsFullFence =
                fullFenceContext[tid] == FullFenceContext::Ready;
        if (inst->isSerializeBefore() && !inst->isSerializeHandled()) {
            if (!inst->isTempSerializeBefore()) {
                ++stats.serializing;
                inst->setSerializeHandled();
            } else {
                ++stats.tempSerializing;
            }
            renameStatus[tid] = SerializeStall;
            serializeInst[tid] = inst;
            blockThisCycle = true;
            break;
        }
        if (!inst->holdsRenameAtFence() &&
            !(cpu->frontend && inst->staticInst->isArchitecturalLfence()) &&
            (inst->isStoreConditional() || inst->isSerializeAfter()) &&
            !inst->isSerializeHandled()) {
            ++stats.serializing;
            inst->setSerializeHandled();
            serializeAfter(insts_to_rename, tid);
        }

        reserveGroup(tid, inst);
        bindValue(tid, inst, choice);
        if (cpu->frontend && inst->isLastMicroop()) {
            // Only a ready incoming DF can prevent speculative allocation
            // here. An unresolved predecessor is checked at retirement.
            const int df = inst->directionDestination();
            inst->directionBarrier = df >= 0 &&
                scoreboard->getReg(inst->prevDestIdx(df)) &&
                inst->changesStringDirection();
        }
        deliverMember(tid, inst, slots);
        ++renamed_insts;
        renamed_slots += slots;
        renamed_backend_slots += backend_slots;
        --insts_available;

        if (cpu->pauseServiceCycles &&
            inst->staticInst->isArchitecturalPause() &&
            (!inst->isMicroop() || inst->isLastMicroop()) &&
            inst->getFault() == NoFault && !inst->isSquashed()) {
            pause[tid].admit(inst->seqNum, uint64_t(cpu->pauseServiceCycles),
                             uint64_t(cpu->pauseOverlapCycles));
            blockThisCycle = true;
            break;
        }
        if (inst->holdsRenameAtFence()) {
            const auto trait = (inst->macroop ? inst->macroop :
                                inst->staticInst)->timingTrait;
            pendingRenameFence[tid] = inst->seqNum;
            directionFenceStart[tid] = inst->directionBarrier ?
                inst->macroInstance : 0;
            fullFenceContext[tid] =
                trait == StaticInst::TimingTrait::ArchitecturalFullFence ?
                    FullFenceContext::Pending : FullFenceContext::None;
            ++stats.serializing;
            break;
        }
    }
    groupMembers.clear();
    groupQueues.clear();

    instsInProgress[tid] += renamed_backend_slots;
    stats.renamedInsts += renamed_insts;

    // If we wrote to the stage link, record this.
    if (toIEWIndex) {
        wroteFeedback = true;
    }

    // Block if work remains or a fence must retire first.
    if (insts_available && !waitingForAllocationMembers &&
        !pendingRenameFence[tid]) {
        blockThisCycle = true;
    }

    if (blockThisCycle || pendingRenameFence[tid]) {
        block(tid);
        toDecode->renameUnblock[tid] = false;
    }
}

void
Rename::skidInsert(ThreadID tid)
{
    DynInstPtr inst = NULL;

    while (!insts[tid].empty()) {
        inst = insts[tid].front();

        insts[tid].pop_front();

        assert(tid == inst->threadNumber);

        DPRINTF(Rename, "[tid:%i] Inserting [sn:%llu] PC: %s into Rename "
                "skidBuffer\n", tid, inst->seqNum, inst->pcState());

        ++stats.skidInsts;

        skidBuffer[tid].push_back(inst);
    }

    const unsigned skidLimit = skidBufferMax +
        (cpu->frontend ? deliveryInternalSyncs[tid] : 0);
    if (skidBuffer[tid].size() > skidLimit) {
        InstQueue::iterator it;
        warn("Skidbuffer contents:\n");
        for (it = skidBuffer[tid].begin(); it != skidBuffer[tid].end(); it++) {
            warn("[tid:%i] %s [sn:%llu].\n", tid,
                    (*it)->staticInst->disassemble(
                        inst->pcState().instAddr()),
                    (*it)->seqNum);
        }
        panic("Skidbuffer Exceeded Max Size");
    }
}

void
Rename::sortInsts()
{
    int insts_from_decode = fromDecode->size;
    for (int i = 0; i < insts_from_decode; ++i) {
        const DynInstPtr &inst = fromDecode->insts[i];
        const auto tid = inst->threadNumber;
        if (cpu->frontend && inst->isSquashed())
            continue;
        if (cpu->frontend && (!partialGroup[tid].empty() ||
                              inst->seqNum != inst->allocationEnd())) {
            auto &partial = partialGroup[tid];
            fatal_if(!partial.empty() &&
                     (inst->allocationKey() != partial.front()->allocationKey() ||
                      inst->seqNum != partial.back()->seqNum + cpu->instSeqStride()),
                     "Discontinuous allocation group at [sn:%llu]", inst->seqNum);
            partial.push_back(inst);
            releaseCompleteGroup(tid);
        } else {
            insts[tid].push_back(inst);
        }
        inst->renameTick = curTick() - inst->fetchTick;
    }
}

void
Rename::updateStatus()
{
    bool any_unblocking = false;

    for (ThreadID tid : *activeThreads) {
        if (renameStatus[tid] == Unblocking) {
            any_unblocking = true;
            break;
        }
    }

    // Rename will have activity if it's unblocking.
    if (any_unblocking) {
        if (_status == Inactive) {
            _status = Active;

            DPRINTF(Activity, "Activating stage.\n");

            cpu->activateStage(CPU::RenameIdx);
        }
    } else {
        // If it's not unblocking, then rename will not have any internal
        // activity.  Switch it to inactive.
        if (_status == Active) {
            _status = Inactive;
            DPRINTF(Activity, "Deactivating stage.\n");

            cpu->deactivateStage(CPU::RenameIdx);
        }
    }
}

bool
Rename::block(ThreadID tid)
{
    DPRINTF(Rename, "[tid:%i] Blocking.\n", tid);

    // Add the current inputs onto the skid buffer, so they can be
    // reprocessed when this stage unblocks.
    skidInsert(tid);

    // Only signal backwards to block if the previous stages do not think
    // rename is already blocked. While Unblocking, decode already believes
    // rename is stalled (skid drain); do not re-assert renameBlock.
    if (renameStatus[tid] != Blocked) {
        if (renameStatus[tid] != Unblocking) {
            toDecode->renameBlock[tid] = true;
            toDecode->renameUnblock[tid] = false;
            wroteFeedback = true;
        }

        // Rename can not go from SerializeStall to Blocked, otherwise
        // it would not know to complete the serialize stall.
        if (renameStatus[tid] != SerializeStall) {
            // Set status to Blocked.
            renameStatus[tid] = Blocked;
            return true;
        }
    }

    return false;
}

bool
Rename::unblock(ThreadID tid)
{
    DPRINTF(Rename, "[tid:%i] Trying to unblock.\n", tid);

    // Resume when the buffered work and serialization waits are clear.
    if (skidBuffer[tid].empty() && renameStatus[tid] != SerializeStall &&
        !pendingRenameFence[tid]) {

        DPRINTF(Rename, "[tid:%i] Done unblocking.\n", tid);

        toDecode->renameUnblock[tid] = true;
        wroteFeedback = true;

        renameStatus[tid] = Running;
        return true;
    }

    return false;
}

void
Rename::doSquash(const InstSeqNum &squashed_seq_num, ThreadID tid)
{
    auto &versions = x87History[tid];
    while (!versions.empty() && versions.back().seq > squashed_seq_num)
        versions.pop_back();
    auto hb_it = historyBuffer[tid].begin();

    // After a syscall squashes everything, the history buffer may be empty
    // but the ROB may still be squashing instructions.
    // Go through the most recent instructions, undoing the mappings
    // they did and freeing up the registers.
    while (!historyBuffer[tid].empty() &&
           hb_it->instSeqNum > squashed_seq_num) {
        assert(hb_it != historyBuffer[tid].end());
        if (hb_it->localValue) {
            if (auto reg = std::exchange(hb_it->localValue->reg, nullptr))
                recovery[tid].held.push_back(reg);
            historyBuffer[tid].erase(hb_it++);
            continue;
        }
        if (cpu->zeroIdiom) cpu->zeroIdiom->cancel(hb_it->instSeqNum);

        DPRINTF(Rename, "[tid:%i] Removing history entry with sequence "
                "number %i (archReg: %d, newPhysReg: %d, prevPhysReg: %d).\n",
                tid, hb_it->instSeqNum, hb_it->archReg.index(),
                hb_it->newPhysReg->index(), hb_it->prevPhysReg->index());

        // Undo the rename mapping only if it was really a change.
        // Special regs that are not really renamed (like misc regs
        // and the zero reg) can be recognized because the new mapping
        // is the same as the old one.  While it would be merely a
        // waste of time to update the rename table, we definitely
        // don't want to put these on the free list.
        if (hb_it->oldSegments) {
            renameMap[tid]->setSegments(hb_it->archReg, *hb_it->oldSegments);
            for (const auto &source : hb_it->newSegments->sources)
                recovery[tid].held.push_back(source.reg);
        } else if (hb_it->newPhysReg != hb_it->prevPhysReg) {
            // Tell the rename map to set the architected register to the
            // previous physical register that it was renamed to.
            renameMap[tid]->setEntry(hb_it->archReg, hb_it->prevPhysReg);

            recovery[tid].held.push_back(hb_it->newPhysReg);
        }

        // mark the speculative register as ready in the scoreboard as
        // the producing instruction is being squashed.
        // This is not necessary for renameable register as the physical
        // register is unreachable until it gets recycled as a new destination
        // register (it will be marked as busy anyway next time it gets used).
        // This is instead required for fixed mapping registers which could
        // be rereferenced as a source registers after the squash
        if (!hb_it->alias) scoreboard->setReg(hb_it->newPhysReg);

        // Notify potential listeners that the register mapping needs to be
        // removed because the instruction it was mapped to got squashed. Note
        // that this is done before hb_it is incremented.
        ppSquashInRename->notify(std::make_pair(hb_it->instSeqNum,
                                                hb_it->newPhysReg));

        historyBuffer[tid].erase(hb_it++);

        ++stats.undoneMaps;
    }
}

void
Rename::removeFromHistory(InstSeqNum inst_seq_num, ThreadID tid)
{
    auto &versions = x87History[tid];
    while (!versions.empty() && versions.front().seq <= inst_seq_num)
        versions.pop_front();
    if (cpu->zeroIdiom) cpu->zeroIdiom->retire(tid, inst_seq_num);
    DPRINTF(Rename, "[tid:%i] Removing a committed instruction from the "
            "history buffer %u (size=%i), until [sn:%llu].\n",
            tid, tid, historyBuffer[tid].size(), inst_seq_num);

    if (historyBuffer[tid].empty()) {
        DPRINTF(Rename, "[tid:%i] History buffer is empty.\n", tid);
        return;
    }
    auto hb_it = std::prev(historyBuffer[tid].end());
    if (hb_it->instSeqNum > inst_seq_num) {
        DPRINTF(Rename, "[tid:%i] [sn:%llu] "
                "Old sequence number encountered. "
                "Ensure that a syscall happened recently.\n",
                tid,inst_seq_num);
        return;
    }

    // Commit all the renames up until (and including) the committed sequence
    // number. Some or even all of the committed instructions may not have
    // rename histories if they did not have destination registers that were
    // renamed.
    while (!historyBuffer[tid].empty() &&
           hb_it != historyBuffer[tid].end() &&
           hb_it->instSeqNum <= inst_seq_num) {

        DPRINTF(Rename, "[tid:%i] Freeing up older rename of reg %i (%s), "
                "[sn:%llu].\n",
                tid, hb_it->prevPhysReg->index(),
                hb_it->prevPhysReg->className(),
                hb_it->instSeqNum);

        // Don't free special phys regs like misc and zero regs, which
        // can be recognized because the new mapping is the same as
        // the old one.
        if (hb_it->localValue) {
            if (auto reg = std::exchange(hb_it->localValue->reg, nullptr))
                freeList->addReg(reg);
        } else if (hb_it->oldSegments) {
            for (const auto &source : hb_it->oldSegments->sources)
                if (freeList->addReg(source.reg)) ++stats.intReturned;
        } else if (hb_it->newPhysReg != hb_it->prevPhysReg &&
                   freeList->addReg(hb_it->prevPhysReg)) {
            if (hb_it->prevPhysReg->classValue() == FloatRegClass)
                ++stats.fpReturned;
            if (hb_it->prevPhysReg->classValue() == IntRegClass)
                ++stats.intReturned;
        }


        ++stats.committedMaps;

        const auto previous = hb_it == historyBuffer[tid].begin() ?
            historyBuffer[tid].end() : std::prev(hb_it);
        historyBuffer[tid].erase(hb_it);
        hb_it = previous;
    }
}

static RegId
flattenOperand(const DynInstPtr &inst, const RegId &reg, const BaseISA &isa)
{
    if (inst->x87Before.valid() && reg.is(FloatRegClass) &&
        reg.index() >= X86ISA::float_reg::StackBase)
        return X86ISA::FloatRegClassOps::flattenStack(
            reg.index(), inst->x87Before.top);
    return reg.flatten(isa);
}

void
Rename::renameSrcRegs(const DynInstPtr &inst, ThreadID tid)
{
    gem5::ThreadContext *tc = inst->tcBase();
    UnifiedRenameMap *map = renameMap[tid];
    unsigned num_src_regs = inst->numSrcRegs();
    auto *isa = tc->getIsaPtr();

    // Get the architectual register numbers from the source and
    // operands, and redirect them to the right physical register.
    for (int src_idx = 0; src_idx < num_src_regs; src_idx++) {
        const RegId& src_reg = inst->srcRegIdx(src_idx);
        const RegId flat_reg = flattenOperand(inst, src_reg, *isa);
        if (inst->coreFunctionalFacts)
            inst->coreFunctionalFacts->observeSource(src_idx, src_reg, flat_reg);
        if (inst->x87Before.owns(flat_reg)) {
            inst->renameSrcReg(src_idx, map->lookup(RegId{}));
            inst->markSrcRegReady(src_idx);
            continue;
        }
        if (inst->internalLoadValue && inst->staticInst->isLastMicroop() &&
            inst->macroop->internalLoadValue->operand == src_reg) {
            const auto reg = inst->internalLoadValue->reg;
            assert(reg);
            inst->renameSrcReg(src_idx, reg);
            if (scoreboard->getReg(reg))
                inst->markSrcRegReady(src_idx);
            if (reg->classValue() == IntRegClass)
                ++stats.intLookups;
            else
                ++stats.fpLookups;
            ++stats.lookups;
            continue;
        }
        PhysRegIdPtr renamed_reg;

        auto read_mask = inst->staticInst->sourceBitMask(src_idx);
        const bool segmentable = UnifiedRenameMap::canTrackSegments(flat_reg);
        if (read_mask && read_mask != ~uint64_t(0) && segmentable &&
            inst->staticInst->sourcePreservesDestination(src_idx)) {
            for (unsigned d = 0; d < inst->numDestRegs(); ++d) {
                const auto &dest = inst->destRegIdx(d);
                if (dest.flatten(*isa) != flat_reg ||
                    inst->staticInst->destBitMask(d) == ~uint64_t(0))
                    continue;
                if (dest.getNumPinnedWrites() || map->lookup(flat_reg)->isPinned() ||
                    (cpu->stackEngine &&
                     flat_reg == X86ISA::int_reg::Rsp.flatten(*isa)))
                    read_mask = ~uint64_t(0);
                break;
            }
        }
        if (!read_mask) {
            // Only suppress the old destination when the matching write is
            // actually represented by a partial architectural mapping.
            bool partial = false;
            if (segmentable && !map->lookup(flat_reg)->isPinned() &&
                !(cpu->stackEngine &&
                  flat_reg == X86ISA::int_reg::Rsp.flatten(*isa))) {
                for (unsigned d = 0; d < inst->numDestRegs(); ++d) {
                    const auto &dest = inst->destRegIdx(d);
                    if (dest.flatten(*isa) == flat_reg &&
                        !dest.getNumPinnedWrites() &&
                        inst->staticInst->destBitMask(d) != ~uint64_t(0)) {
                        partial = true;
                        break;
                    }
                }
            }
            if (!partial) read_mask = ~uint64_t(0);
        }
        if (!read_mask) {
            renamed_reg = map->lookup(RegId());
        } else {
            renamed_reg = map->lookup(flat_reg);
            if (segmentable && map->hasSegments(flat_reg)) {
                const auto mapping = map->segments(flat_reg);
                const auto segments = mapping.select(read_mask);
                inst->setSourceSegments(src_idx, segments);
                renamed_reg = segments.front().reg;
                for (const auto &source : segments)
                    if (scoreboard->getReg(source.reg))
                        inst->markSegmentSourceReady(src_idx, source.reg);
            }
        }
        switch (flat_reg.classValue()) {
          case InvalidRegClass:
            break;
          case IntRegClass:
            stats.intLookups++;
            break;
          case FloatRegClass:
            stats.fpLookups++;
            break;
          case VecRegClass:
          case VecElemClass:
            stats.vecLookups++;
            break;
          case VecPredRegClass:
            stats.vecPredLookups++;
            break;
          case MatRegClass:
            stats.matLookups++;
            break;
          case CCRegClass:
          case MiscRegClass:
            break;

          default:
            panic("Invalid register class: %d.", flat_reg.classValue());
        }

        DPRINTF(Rename,
                "[tid:%i] "
                "Looking up %s arch reg %i, got phys reg %i (%s)\n",
                tid, flat_reg.className(),
                src_reg.index(), renamed_reg->index(),
                renamed_reg->className());

        inst->renameSrcReg(src_idx, renamed_reg);

        // See if the register is ready or not.
        if (inst->sourceSegments(src_idx).empty() && scoreboard->getReg(renamed_reg)) {
            DPRINTF(Rename,
                    "[tid:%i] "
                    "Register %d (flat: %d) (%s) is ready.\n",
                    tid, renamed_reg->index(), renamed_reg->flatIndex(),
                    renamed_reg->className());

            inst->markSrcRegReady(src_idx);
        } else {
            DPRINTF(Rename,
                    "[tid:%i] "
                    "Register %d (flat: %d) (%s) is not ready.\n",
                    tid, renamed_reg->index(), renamed_reg->flatIndex(),
                    renamed_reg->className());
        }

        ++stats.lookups;
    }
}

void
Rename::renameDestRegs(const DynInstPtr &inst, ThreadID tid)
{
    gem5::ThreadContext *tc = inst->tcBase();
    UnifiedRenameMap *map = renameMap[tid];
    unsigned num_dest_regs = inst->numDestRegs();
    auto *isa = tc->getIsaPtr();

    // Rename the destination registers.
    for (int dest_idx = 0; dest_idx < num_dest_regs; dest_idx++) {
        const RegId& dest_reg = inst->destRegIdx(dest_idx);
        UnifiedRenameMap::RenameInfo rename_result;

        RegId flat_dest_regid = flattenOperand(inst, dest_reg, *isa);
        flat_dest_regid.setNumPinnedWrites(dest_reg.getNumPinnedWrites());
        if (inst->x87Before.owns(flat_dest_regid)) {
            const RegId invalid;
            auto *unused = map->lookup(invalid);
            inst->flattenedDestIdx(dest_idx, invalid);
            inst->renameDestReg(dest_idx, unused, unused);
            if (inst->coreFunctionalFacts)
                inst->coreFunctionalFacts->observeDestination(
                    dest_idx, dest_reg, flat_dest_regid);
            continue;
        }
        if (inst->isInternalLoadDest(dest_idx)) {
            const auto reg = freeList->getReg(flat_dest_regid.classValue());
            reg->setNumPinnedWrites(0);
            reg->setNumPinnedWritesToComplete(1);
            scoreboard->unsetReg(reg);
            clearFoldedOffset(reg);
            inst->internalLoadValue->reg = reg;
            inst->flattenedDestIdx(dest_idx, flat_dest_regid);
            inst->renameDestReg(dest_idx, reg, reg);
            if (inst->coreFunctionalFacts)
                inst->coreFunctionalFacts->observeDestination(
                    dest_idx, dest_reg, flat_dest_regid);
            RenameHistory entry(inst->retirementEnd(), flat_dest_regid,
                                reg, reg);
            entry.localValue = inst->internalLoadValue;
            historyBuffer[tid].push_front(std::move(entry));
            ++stats.renamedOperands;
            continue;
        }
        const bool segmentable = UnifiedRenameMap::canTrackSegments(flat_dest_regid) &&
            !(cpu->stackEngine &&
              flat_dest_regid == X86ISA::int_reg::Rsp.flatten(*isa));
        const uint64_t write_mask = segmentable && !dest_reg.getNumPinnedWrites() &&
            !map->lookup(flat_dest_regid)->isPinned() ?
            inst->staticInst->destBitMask(dest_idx) : ~uint64_t(0);
        const bool segmented = segmentable &&
            (map->hasSegments(flat_dest_regid) || write_mask != ~uint64_t(0));
        const auto old_segments = segmented ?
            std::optional(map->segments(flat_dest_regid)) : std::nullopt;
        if (inst->coreFunctionalFacts)
            inst->coreFunctionalFacts->observeDestination(
                dest_idx, dest_reg, flat_dest_regid);

        if (inst->stackTrackedWrite && flat_dest_regid ==
            X86ISA::int_reg::Rsp.flatten(*isa)) {
            const RegId invalid;
            auto *unused = map->lookup(invalid);
            inst->flattenedDestIdx(dest_idx, invalid);
            inst->renameDestReg(dest_idx, unused, unused);
            continue;
        }

        if (inst->eliminatedMove) {
            auto source = inst->renamedSrcIdx(
                inst->staticInst->isFullXmmMove() ? dest_idx : 1);
            auto previous = map->lookup(flat_dest_regid);
            if (source != previous) source->retainRenameReference();
            map->setEntry(flat_dest_regid, source);
            rename_result = {source, previous};
        } else {
            const bool entry = (flat_dest_regid.is(IntRegClass) ||
                                flat_dest_regid.is(FloatRegClass)) &&
                !flat_dest_regid.regClass().isFunctional(flat_dest_regid);
            const auto group = flat_dest_regid.is(FloatRegClass) &&
                inst->stageDemand.floatWideEntries == 1 ? 0 :
                flat_dest_regid.regClass().regAllocationGroup(flat_dest_regid);
            PhysRegIdPtr peer = nullptr;
            if (entry) {
                // Prior destinations already retain the latest successful
                // rename for each allocation group; no transient map is needed.
                for (int prior_idx = dest_idx - 1; prior_idx >= 0; --prior_idx) {
                    const auto &prior = inst->flattenedDestIdx(prior_idx);
                    if (prior.classValue() != flat_dest_regid.classValue() ||
                        prior.regClass().isFunctional(prior) ||
                        inst->renamedDestIdx(prior_idx) ==
                            inst->prevDestIdx(prior_idx))
                        continue;
                    const auto prior_group = prior.is(FloatRegClass) &&
                        inst->stageDemand.floatWideEntries == 1 ? 0 :
                        prior.regClass().regAllocationGroup(prior);
                    if (prior_group == group) {
                        peer = inst->renamedDestIdx(prior_idx);
                        break;
                    }
                }
            }
            rename_result = map->rename(flat_dest_regid, peer,
                inst->allocatesTemporaryEntry(dest_idx));
            if (flat_dest_regid == X86ISA::cc_reg::Zaps &&
                inst->allocatesFlagEntry() &&
                rename_result.first != rename_result.second)
                freeList->markFlagEntry(rename_result.first);
            if (entry && inst->stageDemand.floatWideEntries &&
                flat_dest_regid.is(FloatRegClass) &&
                rename_result.first != rename_result.second)
                freeList->markFloatWide(rename_result.first);
        }

        inst->flattenedDestIdx(dest_idx, flat_dest_regid);
        // A fresh or in-place non-alias write ends any prior offset chain.
        // Move elimination aliases the original physical value and must keep
        // its tag for every live architectural name.
        if (cpu->frontend && !inst->eliminatedMove)
            clearFoldedOffset(rename_result.first);

        if (!inst->eliminatedMove) scoreboard->unsetReg(rename_result.first);

        DPRINTF(Rename,
                "[tid:%i] "
                "Renaming arch reg %i (%s) to physical reg %i (%i).\n",
                tid, dest_reg.index(), dest_reg.className(),
                rename_result.first->index(),
                rename_result.first->flatIndex());

        // Record the rename information so that a history can be kept.
        RenameHistory hb_entry(inst->seqNum, flat_dest_regid,
                               rename_result.first,
                               rename_result.second, inst->eliminatedMove);

        if (segmented) {
            panic_if(inst->eliminatedMove ||
                     rename_result.first == rename_result.second,
                     "Segmented rename requires a fresh physical version");
            auto next = old_segments->replace(write_mask, rename_result.first);
            for (const auto &source : next.sources)
                if (source.reg != rename_result.first)
                    source.reg->retainRenameReference();
            map->setSegments(flat_dest_regid, next);
            hb_entry.oldSegments = *old_segments;
            hb_entry.newSegments = next;
            inst->setOldDestSegments(dest_idx, *old_segments);
            inst->setDestSegments(dest_idx, next);
        }

        historyBuffer[tid].push_front(hb_entry);

        DPRINTF(Rename, "[tid:%i] [sn:%llu] "
                "Adding instruction to history buffer (size=%i).\n",
                tid,(*historyBuffer[tid].begin()).instSeqNum,
                historyBuffer[tid].size());

        // Tell the instruction to rename the appropriate destination
        // register (dest_idx) to the new physical register
        // (rename_result.first), and record the previous physical
        // register that the same logical register was renamed to
        // (rename_result.second).
        inst->renameDestReg(dest_idx,
                            rename_result.first,
                            rename_result.second);

        ++stats.renamedOperands;
    }
}

void
Rename::handleMiscRegWaW(DynInstPtr &inst, ThreadID tid)
{
    // If the destination register is already being produced, we mark the
    // instruction as serialize before, stalling it at rename until
    // the ROB is empty. This is an expensive way to deal with a WAW
    // conflict. Even if the instruction is marked as non speculative
    // and will only execute at commit time, the dependency logic
    // (called at dispatch time)
    // is not capable of handling two producers of the same register
    // at the same time.
    unsigned num_dest_regs = inst->numDestRegs();
    for (int dest_idx = 0; dest_idx < num_dest_regs; dest_idx++) {

        gem5::ThreadContext *tc = inst->tcBase();
        UnifiedRenameMap *map = renameMap[tid];
        auto *isa = tc->getIsaPtr();

        const RegId &dest_reg = inst->destRegIdx(dest_idx);
        const RegId flat_reg = dest_reg.flatten(*isa);
        PhysRegIdPtr phys_reg = map->lookup(flat_reg);

        if (phys_reg->classValue() == MiscRegClass &&
            !phys_reg->isAlwaysReady() &&
            !scoreboard->getReg(map->lookup(flat_reg))) {

            inst->setSerializeBefore();
            return;
        }
    }
}

int
Rename::calcFreeROBEntries(ThreadID tid)
{
    return commit_ptr->reorderBuffer().numFreeEntries(tid);
}

int
Rename::calcFreeIQEntries(ThreadID tid)
{
    return iew_ptr->instQueue.numFreeEntries(tid);
}

int
Rename::calcFreeLQEntries(ThreadID tid)
{
        int num_free = freeEntries[tid].lqEntries -
            (loadsInProgress[tid] - fromIEW->iewInfo[tid].dispatchedToLQ);
        DPRINTF(Rename,
                "calcFreeLQEntries: free lqEntries: %d, loadsInProgress: %d, "
                "loads dispatchedToLQ: %d\n",
                freeEntries[tid].lqEntries, loadsInProgress[tid],
                fromIEW->iewInfo[tid].dispatchedToLQ);
        return num_free;
}

int
Rename::calcFreeSQEntries(ThreadID tid)
{
        int num_free = freeEntries[tid].sqEntries -
            (storesInProgress[tid] - fromIEW->iewInfo[tid].dispatchedToSQ);
        DPRINTF(Rename, "calcFreeSQEntries: free sqEntries: %d, "
                "storesInProgress: %d, stores dispatchedToSQ: %d\n",
                freeEntries[tid].sqEntries, storesInProgress[tid],
                fromIEW->iewInfo[tid].dispatchedToSQ);
        return num_free;
}

unsigned
Rename::validInsts()
{
    unsigned inst_count = 0;

    for (int i=0; i<fromDecode->size; i++) {
        if (!fromDecode->insts[i]->isSquashed())
            inst_count++;
    }

    return inst_count;
}

void
Rename::readStallSignals(ThreadID tid)
{
    if (fromIEW->iewBlock[tid]) {
        stalls[tid].iew = true;
    }

    if (fromIEW->iewUnblock[tid]) {
        assert(stalls[tid].iew);
        stalls[tid].iew = false;
    }
}

void
Rename::readFreeEntries(ThreadID tid)
{
    if (fromIEW->iewInfo[tid].usedIQ)
        freeEntries[tid].iqEntries = fromIEW->iewInfo[tid].freeIQEntries;

    if (fromIEW->iewInfo[tid].usedLSQ) {
        freeEntries[tid].lqEntries = fromIEW->iewInfo[tid].freeLQEntries;
        freeEntries[tid].sqEntries = fromIEW->iewInfo[tid].freeSQEntries;
    }

    if (fromCommit->commitInfo[tid].usedROB) {
        freeEntries[tid].robEntries =
            fromCommit->commitInfo[tid].freeROBEntries;
        emptyROB[tid] = fromCommit->commitInfo[tid].emptyROB;
    }

    DPRINTF(Rename, "[tid:%i] Free IQ: %i, Free ROB: %i, "
                    "Free LQ: %i, Free SQ: %i, FreeRM %i(%i %i %i %i %i %i %i)\n",
            tid,
            freeEntries[tid].iqEntries,
            freeEntries[tid].robEntries,
            freeEntries[tid].lqEntries,
            freeEntries[tid].sqEntries,
            renameMap[tid]->minFreeEntries(),
            renameMap[tid]->numFreeEntries(IntRegClass),
            renameMap[tid]->numFreeEntries(FloatRegClass),
            renameMap[tid]->numFreeEntries(VecRegClass),
            renameMap[tid]->numFreeEntries(VecElemClass),
            renameMap[tid]->numFreeEntries(VecPredRegClass),
            renameMap[tid]->numFreeEntries(MatRegClass),
            renameMap[tid]->numFreeEntries(CCRegClass));

    DPRINTF(Rename, "[tid:%i] Free FP allocation entries: %u\n",
            tid, freeList->numFreeFloatEntries());

    DPRINTF(Rename, "[tid:%i] %i instructions not yet in ROB\n",
            tid, instsInProgress[tid]);
}

void
Rename::receiveCredits(ThreadID tid)
{
    readFreeEntries(tid);
    readStallSignals(tid);
    recovery[tid].control.record(fromIEW->iewInfo[tid].redirectObserved);
    const auto released_fence = fromCommit->commitInfo[tid].releasedRenameFence;
    if (released_fence && pendingRenameFence[tid] == released_fence) {
        pendingRenameFence[tid] = 0;
        fullFenceContext[tid] = fullFenceContext[tid] ==
            FullFenceContext::Pending ? FullFenceContext::Ready :
                                       FullFenceContext::None;
    }
    if (const auto seq = fromCommit->commitInfo[tid].retiredPause)
        pause[tid].retired(seq);
    cpu->segmentSquashCompleted[tid] = std::max(
        cpu->segmentSquashCompleted[tid],
        fromIEW->iewInfo[tid].archSquashCompleted);

}

void
Rename::serializeAfter(InstQueue &inst_list, ThreadID tid)
{
    if (inst_list.empty()) {
        // Mark a bit to say that I must serialize on the next instruction.
        serializeOnNextInst[tid] = true;
        return;
    }

    // Set the next instruction as serializing.
    inst_list.front()->setSerializeBefore();
}

void
Rename::incrFullStat(const FullSource &source)
{
    switch (source) {
      case ROB:
        ++stats.ROBFullEvents;
        break;
      case IQ:
        ++stats.IQFullEvents;
        break;
      case LQ:
        ++stats.LQFullEvents;
        break;
      case SQ:
        ++stats.SQFullEvents;
        break;
      default:
        panic("Rename full stall stat should be incremented for a reason!");
        break;
    }
}

void
Rename::dumpHistory()
{
    std::list<RenameHistory>::iterator buf_it;

    for (ThreadID tid = 0; tid < numThreads; tid++) {

        buf_it = historyBuffer[tid].begin();

        while (buf_it != historyBuffer[tid].end()) {
            cprintf("Seq num: %i\nArch reg[%s]: %i New phys reg:"
                    " %i[%s] Old phys reg: %i[%s]\n",
                    (*buf_it).instSeqNum,
                    (*buf_it).archReg.className(),
                    (*buf_it).archReg.index(),
                    (*buf_it).newPhysReg->index(),
                    (*buf_it).newPhysReg->className(),
                    (*buf_it).prevPhysReg->index(),
                    (*buf_it).prevPhysReg->className());

            buf_it++;
        }
    }
}

} // namespace o3
} // namespace gem5
