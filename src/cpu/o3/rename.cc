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

#include "base/intmath.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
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
#include "debug/StackEngine.hh"

namespace gem5
{

namespace o3
{

namespace
{
bool
isNearControlConstant(const DynInstPtr &inst)
{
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
    if (params.frontend) {
        // Reuse the existing skid allowance, with enough room for one
        // maximum-width allocation group even for a narrow physical IDQ.
        // This software bound is not an identified hardware capacity.
        skidBufferMax = std::max(2 * params.frontend->idq->capacityValue(),
                                 unsigned(MaxWidth));
        deliveryInputCapacity = skidBufferMax;
    }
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
               "Observed rename ticks stalled by a serializing operation; not register dependencies")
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

bool
Rename::receiveDelivery(const DecodeDelivery &delivery)
{
    const ThreadID tid = delivery.thread;
    fatal_if(tid >= numThreads || !cpu->frontend || delivery.members.empty(),
             "Invalid component frontend delivery");
    assert(!redirectPending(tid));

    // The zero-delay component path consumes descriptions in order, before
    // the allocation stage. Every successful call is visible to the next
    // item, without rescanning earlier packets on this edge.
    auto &reserved = deliveryReservedMembers[tid];
    auto &members = deliveryMembers[tid];
    const InstSeqNum stride = cpu->instSeqStride();
    // The packet is in sequence order. Multiple references can describe
    // one interval, but distinct allocation groups are disjoint.
    const auto visit_groups = [&](auto visit) {
        InstSeqNum previous_first = 0, previous_last = 0;
        for (const auto &ref : delivery.members) {
            const auto first = ref.allocationFirst;
            const auto last = ref.allocationLast;
            fatal_if(!first || first > ref.sequence || ref.sequence > last ||
                     (last - first) % stride ||
                     (ref.sequence - first) % stride ||
                     (last - first) / stride + 1 > MaxWidth,
                     "Invalid allocation group for [sn:%llu]", ref.sequence);
            if (first == previous_first && last == previous_last) continue;
            fatal_if(first <= previous_last, "Overlapping allocation groups");
            previous_first = first;
            previous_last = last;
            for (InstSeqNum seq = first;; seq += stride) {
                visit(seq);
                if (seq == last) break;
            }
        }
    };
    unsigned count = 0;
    visit_groups([&](InstSeqNum seq) { count += !reserved.count(seq); });
    if (reserved.size() + count > deliveryInputCapacity) return false;

    // Failed admission changes no credit. On success, missing followers
    // own placeholders even if the rest of the group arrives next cycle.
    if (count) {
        visit_groups([&](InstSeqNum seq) {
            if (reserved.insert(seq).second) members.try_emplace(seq);
        });
    }
    for (const auto &ref : delivery.members) {
        auto &member = members.at(ref.sequence);
        fatal_if(member.described &&
                 member.expectedItems != ref.requiredItems,
                 "Inconsistent delivery requirements for [sn:%llu]",
                 ref.sequence);
        member.described = true;
        member.expectedItems = ref.requiredItems;
        if (delivery.itemId) ++member.receivedItems;
        DPRINTF(FrontendDelivery,
                "RENAME_RECEIVE item=%llu seq=%llu received=%u expected=%u "
                "reserved=%u\n",
                delivery.itemId, ref.sequence, member.receivedItems,
                member.expectedItems, unsigned(reserved.size()));
        fatal_if(member.receivedItems > member.expectedItems,
                 "Too many delivery items for [sn:%llu]", ref.sequence);
    }
    return true;
}

void
Rename::cancelDeliveriesAfter(ThreadID tid, InstSeqNum through)
{
    fatal_if(tid >= numThreads, "Invalid delivery cancellation thread");
    auto &members = deliveryMembers[tid];
    members.erase(members.upper_bound(through), members.end());
    auto &reserved = deliveryReservedMembers[tid];
    reserved.erase(reserved.upper_bound(through), reserved.end());
    // The wire carries only functional records. Cancellation cannot return
    // a slot already acknowledged by the assembly buffer.
    for (int i = 0; i < fromDecode->size; ++i) {
        const auto &inst = fromDecode->insts[i];
        if (inst->threadNumber == tid && inst->seqNum > through)
            inst->setSquashed();
    }
}

void
Rename::drainDeliveryMembers(ThreadID tid)
{
    auto &members = deliveryMembers[tid];
    while (!members.empty()) {
        auto first = members.begin();
        const auto ready = [](const DeliveryMember &member) {
            return member.described && member.inst &&
                member.receivedItems == member.expectedItems;
        };
        if (!ready(first->second)) {
            if ((uint64_t(cpu->curCycle()) & 4095) == 0)
                DPRINTF(FrontendDelivery,
                        "ASSEMBLY_WAIT seq=%llu described=%u inst=%u received=%u expected=%u reserved=%u\n",
                        first->first, first->second.described,
                        bool(first->second.inst), first->second.receivedItems,
                        first->second.expectedItems,
                        unsigned(deliveryReservedMembers[tid].size()));
            break;
        }
        const InstSeqNum end = first->second.inst->allocationEnd();
        auto scan = first;
        for (; scan != members.end() && scan->first <= end; ++scan) {
            if (!ready(scan->second)) break;
            if (scan->first == end) {
                ++scan;
                break;
            }
        }
        if (scan == first || std::prev(scan)->first != end) {
            if ((uint64_t(cpu->curCycle()) & 4095) == 0)
                DPRINTF(FrontendDelivery,
                        "ASSEMBLY_GROUP_WAIT first=%llu end=%llu next=%llu reserved=%u\n",
                        first->first, end, scan == members.end() ? 0 : scan->first,
                        unsigned(deliveryReservedMembers[tid].size()));
            break;
        }
        DPRINTF(FrontendDelivery, "ASSEMBLY_READY first=%llu end=%llu\n",
                first->first, end);
        while (members.begin() != scan) {
            auto it = members.begin();
            insts[tid].push_back(std::move(it->second.inst));
            members.erase(it);
        }
    }
}

void
Rename::startupStage()
{
    resetStage();
}

void
Rename::clearStates(ThreadID tid)
{
    clearRecovery(tid);
    resumeSerialize[tid] = false;
    renameStatus[tid] = Idle;
    cancelCheckpoints(tid, 0);
    deliveryMembers[tid].clear();
    deliveryReservedMembers[tid].clear();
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
    std::fill(renameOffsets.begin(), renameOffsets.end(), 0);

    // Grab the number of free entries directly from the stages.
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        clearRecovery(tid);
        resumeSerialize[tid] = false;
        renameStatus[tid] = Idle;
        cancelCheckpoints(tid, 0);
        deliveryMembers[tid].clear();
        deliveryReservedMembers[tid].clear();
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
            pendingRenameFence[tid] || pause[tid].busy() ||
            !recovery[tid].held.empty() ||
            !branchCheckpoints[tid].empty() ||
            !deliveryMembers[tid].empty() ||
            !deliveryReservedMembers[tid].empty() ||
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
        assert(recovery[tid].held.empty());
        assert(branchCheckpoints[tid].empty());
        assert(deliveryMembers[tid].empty());
        assert(deliveryReservedMembers[tid].empty());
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
    if (cpu->stackEngine)
        cpu->stackEngine->squash(tid, squash_seq_num);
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
    auto &receiver = toDecode->renameInfo[tid];
    receiver.receiverValid = true;
    receiver.receiverBlocks = frontend_blocked;
    receiver.freeSQEntries = std::max(0, sq_headroom);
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

    if (fromDecode->size)
        sortInsts();
    if (cpu->frontend)
        for (ThreadID tid : *activeThreads)
            drainDeliveryMembers(tid);

    storeRejected = false;

    // Check stall and squash signals.
    for (ThreadID tid : *activeThreads) {
        DPRINTF(Rename, "Processing [tid:%i]\n", tid);

        blockThisCycle = false;
        const unsigned first_output = toIEWIndex;
        admitThread(tid);
        const bool serializing =
            renameStatus[tid] == SerializeStall || pendingRenameFence[tid];
        if (serializing)
            ++resourceStallStats.SCOREBOARD;
        cpu->recoveryStats.allocatorState(tid,
            renameStatus[tid] == Squashing ||
            fromCommit->commitInfo[tid].squash);
        unsigned issued_slots = 0;
        for (unsigned i = first_output; i < toIEWIndex; ++i)
            issued_slots += toIEW->insts[i]->allocationSlots();
        auto &episode = recovery[tid];
        if (issued_slots && episode.control.active()) {
            episode.control.granted();
            ++stats.recoveryFirstAllocations;
            stats.recoveryFirstAllocationCycles +=
                uint64_t(cpu->curCycle()) - episode.start;
        }
        if (cpu->collectStoreStalls && issued_slots < renameWidth &&
            toIEWIndex < MaxWidth && renameStatus[tid] != Squashing &&
            !serializing && !fromCommit->commitInfo[tid].squash)
            observeStoreShortage(tid);
        if (cpu->frontend)
            cpu->frontend->allocation(toIEWIndex - first_output, issued_slots);
    }

    if (storeRejected)
        ++resourceStallStats.SB;

    if (numThreads == 1 && !activeThreads->empty() &&
        cpu->tmaStats.countsEmptySlotsNow()) {
        const bool no_candidate = insts[0].empty() && skidBuffer[0].empty();
        const bool blocked = blockThisCycle || stalls[0].iew ||
                             renameStatus[0] == Blocked ||
                             renameStatus[0] == SerializeStall ||
                             (no_candidate && calcFreeROBEntries(0) <= 0);
        cpu->tmaStats.renameCycle(blocked, renameStatus[0] == Squashing,
                                  no_candidate);
    }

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
    // Count overlap independently of the first failed admission check.
    std::vector<DynInstPtr> group(queue->begin(), finish);
    auto &rob = commit_ptr->reorderBuffer();
    const bool rob_full = !rob.canReserve(group);
    const bool iq_full = !iew_ptr->instQueue.canReserve(group);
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
Rename::admitThread(ThreadID tid)
{
    auto &status = renameStatus[tid];
    const auto &signal = fromCommit->commitInfo[tid];
    bool synchronized = false;
    PauseService::Edge pause_edge = PauseService::Edge::Open;
    auto receive = [&] { receiveCredits(tid); };
    auto redirect = [&] { return signal.squash; };
    auto undo = [&] {
        squash(signal.doneSeqNum, tid);
        if (signal.squashAllArch &&
            std::any_of(cpu->segmentContextWrites[tid].begin(),
                        cpu->segmentContextWrites[tid].end(),
                        [](const auto &e) { return e.second.pending; }))
            cpu->segmentContextSquashed(tid, signal.archSquashEpoch,
                                        signal.archRetiredThrough);
    };
    auto awaitingContext = [&] {
        return cpu->segmentContextNeedsRelease[tid] &&
            cpu->segmentSquashCompleted[tid] < cpu->segmentSquashRequired[tid];
    };
    auto hold = [&] {
        cpu->activityThisCycle();
        block(tid);
    };
    auto reclaim = [&] {
        if (cpu->segmentContextNeedsRelease[tid] &&
            cpu->segmentRetiredThrough[tid])
            removeFromHistory(cpu->segmentRetiredThrough[tid], tid);
        auto &control = recovery[tid].control;
        if (control.observe(uint64_t(cpu->curCycle())))
            releaseSquashRegisters(tid);
        return !control.waiting() && !control.restoring();
    };
    auto pending = [&] {
        if (recovery[tid].control.waiting())
            ++stats.iewWaitCycles;
        else
            ++stats.mapRestoreWaitCycles;
        cpu->activityThisCycle();
    };
    auto sync = [&] {
        cpu->segmentContextNeedsRelease[tid] = false;
        synchronized = !cpu->segmentContextSafe[tid] ||
            cpu->flushSegmentContextWrites(tid);
    };
    auto unsafe = [&] { return !synchronized; };
    auto spin = [&] { return pause[tid].busy(); };
    auto serve = [&] { pause_edge = pause[tid].tick(); };
    auto paused = [&] { return pause_edge != PauseService::Edge::Open; };
    auto waitPause = [&] {
        if (pause_edge == PauseService::Edge::Active)
            ++cpu->unhaltedClockStats.PAUSE;
        ++stats.pauseWaitCycles;
        hold();
    };
    auto blocked = [&] { return stalls[tid].iew || pendingRenameFence[tid]; };
    auto draining = [&] {
        return status == SerializeStall &&
            (!emptyROB[tid] || instsInProgress[tid]);
    };
    auto drain = [&] {
        if (!instsInProgress[tid] && commit_ptr->reorderBuffer().isEmpty(tid) &&
            iew_ptr->hasStoresToWB(tid))
            iew_ptr->ldstQueue.waitForStoreDrain(tid);
        block(tid);
    };
    auto retry = [&] { return status == Blocked; };
    auto reopen = [&] {
        status = Unblocking;
        unblock(tid);
    };
    auto restart = [&] { return status == Squashing; };
    auto restore = [&] {
        status = resumeSerialize[tid] ? SerializeStall : Running;
    };
    auto serialized = [&] { return status == SerializeStall; };
    auto reinsert = [&] {
        reopen();
        auto &queue = skidBuffer[tid].empty() ? insts[tid] : skidBuffer[tid];
        serializeInst[tid]->clearSerializeBefore();
        queue.push_front(std::move(serializeInst[tid]));
    };
    auto advertise = [&] {
        if (cpu->frontend)
            advertiseCapacity(tid);
    };
    auto stopped = [&] { return status == Blocked || status == Squashing; };
    auto stall = [&] {
        ++stats.status[pendingRenameFence[tid] ? SerializeStall : status];
    };
    auto waitSerialize = [&] {
        ++stats.status[SerializeStall];
        if (resumeSerialize[tid]) {
            resumeSerialize[tid] = false;
            block(tid);
            toDecode->renameUnblock[tid] = false;
        }
    };
    auto buffered = [&] { return status == Unblocking; };
    auto allocateGroup = [&] { renameInsts(tid); };
    auto keepOrder = [&] {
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
    };
    receive();
    if (redirect()) {
        undo();
    } else if (awaitingContext()) {
        hold();
    } else {
        if (!reclaim()) {
            pending();
        } else {
            sync();
            if (unsafe()) {
                hold();
            } else {
                if (spin())
                    serve();
                if (paused())
                    waitPause();
                else if (blocked())
                    hold();
                else if (draining())
                    drain();
                else if (retry())
                    reopen();
                else if (restart())
                    restore();
                else if (serialized())
                    reinsert();
            }
        }
    }
    advertise();
    if (stopped()) {
        stall();
    } else if (serialized()) {
        waitSerialize();
    } else {
        const bool fromBuffer = buffered();
        allocateGroup();
        if (fromBuffer)
            keepOrder();
    }
}

void
Rename::renameInsts(ThreadID tid)
{
    waitingForAllocationMembers = false;
    // Instructions can be either in the skid buffer or the queue of
    // instructions coming from decode, depending on the status.
    int insts_available = renameStatus[tid] == Unblocking ?
        skidBuffer[tid].size() : insts[tid].size();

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

    InstQueue &insts_to_rename = renameStatus[tid] == Unblocking ?
        skidBuffer[tid] : insts[tid];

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
    std::vector<DynInstPtr> admission_batch;
    std::vector<IQUnit *> iq_selection;

    // A group is probed without touching ROB, IQ or RAT ownership. The
    // first member takes the downstream claims. Its followers reuse them.
    auto &rob = commit_ptr->reorderBuffer();
    DynInstPtr inst;
    unsigned slots = 0, backend_slots = 0;
    unsigned group_slots = 0, checkpoints = 0;
    bool iq_available = false, registers_available = false;
    bool lq_full = false, sq_full = false;
    int64_t offset = 0;
    bool offsetFull = false, trackOffset = false;
    ImmediateFollower follower = ImmediateFollower::Independent;
    bool arithmetic = false, directJump = false;
    StackEngine::Decision stack_decision;
    auto available = [&] {
        return insts_available && toIEWIndex < MaxWidth &&
            (renamed_slots < renameWidth ||
             !insts_to_rename.front()->allocationSlots());
    };
    auto choose = [&] {
        inst = insts_to_rename.front();
        admission_batch.clear();
        iq_selection.clear();
        checkpoints = group_slots = 0;
        offsetFull = trackOffset = false;
        follower = ImmediateFollower::Independent;
        stack_decision = {};
    };
    auto cancelled = [&] { return inst->isSquashed(); };
    auto discard = [&] {
        ++stats.squashedInsts;
        deliveryReservedMembers[tid].erase(inst->seqNum);
        if (cpu->frontend && inst->stackSync) {
            panic_if(!deliveryInternalSyncs[tid],
                     "Missing internal stack synchronization");
            --deliveryInternalSyncs[tid];
        }
        insts_to_rename.pop_front();
        --insts_available;
    };
    auto reserved = [&] { return rob.hasReservation(inst); };
    auto shortBatch = [&] {
        return cpu->frontend &&
            !renamed_insts && !emptyROB[tid] &&
            !reserved() && (calcFreeIQEntries(tid) < int(renameWidth) ||
                            renameMap[tid]->minFreeEntries() < renameWidth);
    };
    auto stack = [&] {
        if (cpu->stackEngine)
            stack_decision = cpu->stackEngine->classify(inst);
    };
    auto needsSync = [&] {
        return stack_decision.sync && !inst->stackSyncSatisfied;
    };
    auto synchronize = [&] {
        inst->stackSyncSatisfied = true;
        if (cpu->frontend) {
            ++deliveryInternalSyncs[tid];
            panic_if(deliveryInternalSyncs[tid] > 1,
                     "Multiple pending internal stack synchronizations");
        }
        insts_to_rename.push_front(
            cpu->stackEngine->makeSync(inst, stack_decision.reason));
        ++insts_available;
    };
    auto classify = [&] {
        if (cpu->stackEngine) {
            inst->stackTrackedWrite = stack_decision.trackedWrite;
            inst->stackAbsorbed = stack_decision.absorbedUpdate;
            if (inst->stackAbsorbed) {
                inst->stageDemand.robUnits = 0;
                inst->stageDemand.schedulerActions = 0;
                inst->stageDemand.schedulerUnits = 0;
            }
        }
        directJump = cpu->frontend &&
            relativeJump(inst);
        if (!inst->isSquashed() && (directJump || isNearControlConstant(inst)) &&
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
            if (!directJump)
                inst->stageDemand.robUnits = ready ? 0 : 1;
            inst->stageDemand.schedulerUnits = ready ? 0 : 1;
            inst->stageDemand.schedulerActions = ready ? 0 : 1;
        }
        RegId offsetBase;
        int64_t displacement = 0;
        arithmetic = cpu->frontend &&
            immediateUpdate(inst, renameImmediateLimit, offsetBase, displacement);
        if (cpu->frontend &&
            (arithmetic || simpleLea(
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
            const int64_t previous = renameOffsets[source->index()];
            offset = previous + displacement;
            const bool ordinary = !source->isPinned() && !dest->isPinned();
            offsetFull = ordinary && (offset < simpleLeaMinOffsetBytes ||
                offset > simpleLeaMaxOffsetBytes ||
                !canMergeOffset(previous, offset, renameOffsetMergeLimit));
            if (ordinary && !offsetFull && arithmetic)
                follower = immediateFollower(insts_to_rename);
            const bool execute = follower == ImmediateFollower::UsesFlags ||
                follower == ImmediateFollower::Unknown ||
                (arithmetic && immediateBlockAnchor[tid]);
            trackOffset = ordinary && !offsetFull && !execute;
            inst->renameValue.select(trackOffset, ready);
            inst->stageDemand.schedulerUnits = inst->renameValue.active() ? 0 : 1;
            inst->stageDemand.schedulerActions = inst->stageDemand.schedulerUnits;
        }
        if (!inst->isSquashed() &&
            !inst->allocationGroup && inst->staticInst->isFullGprMove() &&
            inst->numSrcRegs() == 3 && inst->numDestRegs() == 1 &&
            inst->getFault() == NoFault) {
            auto *isa = inst->tcBase()->getIsaPtr();
            // Plain MOV retains two invalid old-destination operands for
            // merge/conditional templates. Index 1 is the actual GPR source.
            const auto source_reg = inst->srcRegIdx(1).flatten(*isa);
            const auto dest_reg = inst->destRegIdx(0).flatten(*isa);
            inst->eliminatedMove = source_reg.is(IntRegClass) &&
                dest_reg.is(IntRegClass) && source_reg != dest_reg &&
                !renameMap[tid]->hasSegments(source_reg) &&
                !renameMap[tid]->hasSegments(dest_reg) &&
                !(stack_decision.sourceMask && cpu->stackEngine &&
                  cpu->stackEngine->offset(tid) != 0) &&
                !renameMap[tid]->lookup(source_reg)->isPinned() &&
                !renameMap[tid]->lookup(dest_reg)->isPinned();
        }
        if (!inst->isSquashed() && !inst->allocationGroup &&
            inst->staticInst->isZeroExtendingGprMove() &&
            inst->numSrcRegs() == 3 && inst->numDestRegs() == 1 &&
            inst->getFault() == NoFault) {
            auto *isa = inst->tcBase()->getIsaPtr();
            const auto source_reg = inst->srcRegIdx(1).flatten(*isa);
            const auto dest_reg = inst->destRegIdx(0).flatten(*isa);
            const auto source = renameMap[tid]->lookup(source_reg);
            // A 32-bit MOV must clear the upper half. Keep ordinary PRF
            // allocation/history; an unready producer is projected when its
            // actual value arrives. A self move still executes normally.
            const bool projection = source_reg.is(IntRegClass) &&
                dest_reg.is(IntRegClass) && source_reg != dest_reg &&
                !renameMap[tid]->hasSegments(source_reg) &&
                !renameMap[tid]->hasSegments(dest_reg) &&
                !(stack_decision.sourceMask && cpu->stackEngine &&
                  cpu->stackEngine->offset(tid) != 0) &&
                !source->isPinned() &&
                !renameMap[tid]->lookup(dest_reg)->isPinned();
            inst->renameValue.select(projection, projection && scoreboard->getReg(source));
            if (projection) {
                inst->stageDemand.schedulerActions = 0;
                inst->stageDemand.schedulerUnits = 0;
            }
        }
        if (!inst->isSquashed() && !inst->allocationGroup &&
            inst->staticInst->isFullXmmMove() &&
            inst->numSrcRegs() == 2 && inst->numDestRegs() == 2 &&
            inst->getFault() == NoFault) {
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
        slots = inst->allocationSlots();
        backend_slots = inst->backendSlots();
    };
    auto needs_checkpoint = [this](const DynInstPtr &member) {
        return branchCheckpointCapacity && member->isControl() &&
            !member->staticInst->isMicrocodeControl();
    };
    auto assemble = [&] {
        for (const auto &member : insts_to_rename) {
            group_slots += member->allocationSlots();
            checkpoints += needs_checkpoint(member);
            // The head was classified before the sync decision above.
            // Only later members need a provisional stack decision.
            if (member != inst && cpu->stackEngine) {
                const auto d = cpu->stackEngine->classify(member);
                member->stackTrackedWrite = d.trackedWrite;
                member->stackAbsorbed = d.absorbedUpdate;
                if (member->stackAbsorbed) {
                    member->stageDemand.robUnits = 0;
                    member->stageDemand.schedulerActions = 0;
                    member->stageDemand.schedulerUnits = 0;
                }
            }
            if (!cpu->stackEngine &&
                isImplicitPushUpdate(member)) {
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
            admission_batch.push_back(member);
            if (member->seqNum == inst->allocationEnd())
                break;
        }
        fatal_if(admission_batch.size() > MaxWidth,
                 "Allocation group exceeds Rename's maximum member count");
    };
    auto outOfWidth = [&] { return slots > renameWidth - renamed_slots; };
    auto incomplete = [&] {
        return admission_batch.back()->seqNum != inst->allocationEnd();
    };
    auto waitMembers = [&] {
        waitingForAllocationMembers = true;
        ++stats.allocationMemberWaitCycles;
    };
    auto tooLarge = [&] {
        return admission_batch.size() > MaxWidth - toIEWIndex ||
            group_slots > renameWidth - renamed_slots;
    };
    auto checkpointFull = [&] {
        return checkpoints &&
            checkpointsInUse() + checkpoints > branchCheckpointCapacity;
    };
    auto robFull = [&] { return !rob.canReserve(admission_batch); };
    auto denyROB = [&] { incrFullStat(ROB); };
    auto selectIQ = [&] {
        iq_available =
            iew_ptr->instQueue.canReserve(admission_batch, &iq_selection);
    };
    auto iqFull = [&] { return !iq_available; };
    auto denyIQ = [&] { incrFullStat(IQ); };
    auto measure = [&] {
        unsigned loads = 0, stores = 0, int_entries = 0, float_entries = 0, wide = 0;
        std::array<unsigned, CCRegClass + 1> fragments{};
        for (const auto &member : admission_batch) {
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
        lq_full = loads && calcFreeLQEntries(tid) < int(loads);
        sq_full =
            stores && calcFreeSQEntries(tid) < int(stores);
        if (lq_full || sq_full)
            return;
        registers_available =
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
    };
    auto lsqFull = [&] { return lq_full || sq_full; };
    auto denyLSQ = [&] {
        if (sq_full) storeRejected = true;
        incrFullStat(lq_full ? LQ : SQ);
    };
    auto prfFull = [&] { return !registers_available; };
    auto denyPRF = [&] { ++stats.fullRegistersEvents; };
    auto unavailable = [&] { return !renameMap[tid]->canRename(inst); };
    auto diagnose = [&] {
        ++stats.fullRegistersEvents;
        for (int i = IntRegClass; i <= CCRegClass; ++i) {
            if (!renameMap[tid]->canRename(inst, RegClassType(i)))
                ++stats.fullRegistersByClass[i];
        }
    };
    auto take = [&] {
        insts_to_rename.pop_front();
        // Serializing successors does not order this writer against an
        // older non-serializing write to the same fixed register.
        if (inst->numDestRegs(MiscRegClass))
            handleMiscRegWaW(inst, tid);
        if (cpu->frontend && inst->staticInst->isArchitecturalLfence())
            inst->followsFullFence =
                fullFenceContext[tid] == FullFenceContext::Ready;
    };
    auto waitBefore = [&] {
        return inst->isSerializeBefore() && !inst->isSerializeHandled();
    };
    auto serialize = [&] {
        if (!inst->isTempSerializeBefore()) {
            ++stats.serializing;
            inst->setSerializeHandled();
        } else {
            ++stats.tempSerializing;
        }
        renameStatus[tid] = SerializeStall;
        serializeInst[tid] = inst;
        blockThisCycle = true;
    };
    auto orderNext = [&] {
        return !inst->holdsRenameAtFence() &&
            !(cpu->frontend && inst->staticInst->isArchitecturalLfence()) &&
            (inst->isStoreConditional() || inst->isSerializeAfter()) &&
            !inst->isSerializeHandled();
    };
    auto markNext = [&] {
        ++stats.serializing;
        inst->setSerializeHandled();
        serializeAfter(insts_to_rename, tid);
    };
    auto reserve = [&] {
        if (cpu->coreFunctionalObservation && !inst->coreFunctionalFacts) {
            inst->coreFunctionalFacts = std::make_unique<CoreFunctionalSnapshot>(
                inst->numSrcRegs(), inst->numDestRegs());
        }
        // Nothing above this point has acquired downstream capacity. Once
        // admitted, these reservations survive pipeline delay and cannot be
        // stolen by a younger allocation or a memory replay.
        for (const auto &member : admission_batch) {
            rob.reserve(member);
            if (checkpoints && needs_checkpoint(member)) {
                panic_if(!branchCheckpoints[tid].insert(member->seqNum).second,
                         "Duplicate branch checkpoint reservation");
            }
        }
        if (!admission_batch.empty()) ++resourceStallStats.acceptedGroups;
        iew_ptr->instQueue.reserve(admission_batch, iq_selection);

        if (inst->allocatesInternalLoadValue()) {
            assert(admission_batch.size() ==
                   (inst->allocationGroup->branch ? 3 : 2));
            const auto &consumer = admission_batch[1];
            assert(consumer->macroInstance == inst->macroInstance &&
                   consumer->retirementKey() == inst->retirementKey());
            inst->internalLoadValue = std::make_shared<InternalLoadValue>();
            consumer->internalLoadValue = inst->internalLoadValue;
        }

    };
    auto bind = [&] {
        renameSrcRegs(inst, inst->threadNumber);

        renameDestRegs(inst, inst->threadNumber);
        if (trackOffset) {
            renameOffsets[inst->renamedDestIdx(0)->index()] = offset;
            if (inst->renameValue.direct())
                ++(arithmetic ? stats.immediateComputed : stats.simpleLeaComputed);
            else
                ++(arithmetic ? stats.immediateProjected : stats.simpleLeaProjected);
        } else if (offsetFull) {
            ++(arithmetic ? stats.immediateOffsetFull : stats.simpleLeaOffsetFull);
        } else if (follower == ImmediateFollower::UsesFlags) {
            ++stats.immediateFlagUses;
        } else if (follower == ImmediateFollower::Unknown) {
            ++stats.immediateUnknownFollower;
        }
        if (inst->coreFunctionalFacts)
            inst->coreFunctionalFacts->completeNormalization();
        if (inst->renameValue.deferred() && inst->staticInst->isZeroExtendingGprMove())
            ++cpu->moveEliminationStats.accepted;
        if (inst->renameValue.direct()) {
            const bool move = inst->staticInst->isZeroExtendingGprMove();
            const bool control_constant = directJump || isNearControlConstant(inst);
            // The source was ready before the allocation was reserved.
            // Execute the actual zero-extension/update into the new PRF.
            if (control_constant || trackOffset) {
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
            if (directJump)
                ++stats.directJumps;
            else if (move)
                ++cpu->moveEliminationStats.accepted;
            else if (!control_constant && !trackOffset)
                ++stats.pushUpdatesComputed;
        } else if (!cpu->stackEngine &&
                   isImplicitPushUpdate(inst)) {
            ++stats.pushUpdatesDeferred;
        }
        if (cpu->stackEngine) {
            inst->stackSourceMask = stack_decision.sourceMask;
            inst->stackSourceDelta = cpu->stackEngine->offset(tid);
            if (stack_decision.sourceMask || stack_decision.trackedWrite ||
                stack_decision.fallback || inst->stackSync) {
                DPRINTF(StackEngine,
                    "[tid:%u] [sn:%llu] PC:%s op=%s base-delta=%lld "
                    "source-delta=%lld source-mask=%#llx tracked=%u absorbed=%u step=%lld fallback=%u\n",
                    tid, inst->seqNum, inst->pcState(), inst->staticInst->getName(),
                    cpu->stackEngine->offset(tid),
                    inst->stackSourceDelta,
                    stack_decision.sourceMask, stack_decision.trackedWrite,
                    stack_decision.absorbedUpdate, stack_decision.increment,
                    stack_decision.fallback);
            }
            if (inst->stackSync || stack_decision.trackedWrite) {
                const int64_t after = inst->stackSync ? 0 :
                    cpu->stackEngine->offset(tid) + stack_decision.increment;
                cpu->stackEngine->apply(tid, inst->seqNum, after);
                inst->stackStateChanged = true;
                inst->stackDeltaAfter = after;
                if (stack_decision.trackedWrite) cpu->stackEngine->noteTracked();
            }
            if (stack_decision.fallback)
                cpu->stackEngine->noteFallback();
            if (inst->isControl())
                cpu->stackEngine->checkpoint(tid, inst->seqNum);
        }
        if (inst->eliminatedMove) {
            inst->setExecuted();
            inst->setResultsWoken();
            ++cpu->moveEliminationStats.accepted;
        }
    };
    auto publish = [&] {
        if (inst->pendingFrontendAcceptance) {
            cpu->frontend->accepted(inst->seqNum);
            inst->pendingFrontendAcceptance = false;
        }
        deliveryReservedMembers[tid].erase(inst->seqNum);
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

        ++renamed_insts;
        renamed_slots += slots;
        renamed_backend_slots += backend_slots;
        cpu->recordAllocatedUops(slots, inst);
        cpu->tmaStats.allocated(inst);
        // Notify potential listeners that source and destination registers for
        // this instruction have been renamed.
        ppRename->notify(inst);

        inst->renameEndTick = curTick() - inst->fetchTick;

        // Put instruction in rename queue.
        toIEW->insts[toIEWIndex] = inst;
        ++(toIEW->size);

        // Increment which instruction we're on.
        ++toIEWIndex;

        // Decrement how many instructions are available.
        --insts_available;

        if (inst->isControl())
            immediateBlockAnchor[tid] = inst->isUncondCtrl() ||
                (inst->readPredTaken() && inst->readPredTarg().instAddr() <=
                                         inst->pcState().instAddr());
        else if (!visibleNop(inst))
            immediateBlockAnchor[tid] = false;

        const auto ordering_root = (inst->macroop ? inst->macroop :
                                    inst->staticInst)->timingTrait;
        const bool rename_complete = inst->isExecuted() &&
            (inst->staticInst->isZeroIdiom() || inst->eliminatedMove ||
             (inst->staticInst->isZeroExtendingGprMove() &&
              inst->renameValue.active()));
        if (!visibleNop(inst) && !rename_complete && ordering_root !=
            StaticInst::TimingTrait::ArchitecturalLoadFence)
            fullFenceContext[tid] = FullFenceContext::None;
        if (inst->staticInst->isArchitecturalLfence())
            fullFenceContext[tid] = FullFenceContext::None;

        if (cpu->pauseServiceCycles &&
            !inst->staticInst->isArchitecturalPause())
            pause[tid].interveningInstruction();
        if (cpu->frontend && inst->staticInst->isArchitecturalLfence())
            iew_ptr->instQueue.reserveExecutionFence(inst);
    };
    auto hint = [&] {
        return cpu->pauseServiceCycles &&
            inst->staticInst->isArchitecturalPause() &&
            (!inst->isMicroop() || inst->isLastMicroop()) &&
            inst->getFault() == NoFault && !inst->isSquashed();
    };
    auto spin = [&] {
        pause[tid].admit(inst->seqNum, uint64_t(cpu->pauseServiceCycles));
        blockThisCycle = true;
    };
    auto fence = [&] { return inst->holdsRenameAtFence(); };
    auto holdYounger = [&] {
        const auto trait = (inst->macroop ? inst->macroop :
                            inst->staticInst)->timingTrait;
        pendingRenameFence[tid] = inst->seqNum;
        fullFenceContext[tid] =
            trait == StaticInst::TimingTrait::ArchitecturalFullFence ?
                FullFenceContext::Pending : FullFenceContext::None;
        ++stats.serializing;
    };
    // A rejected head remains queued. Probe the group once, then let
    // already reserved followers reuse its claims in program order.
    while (available()) {
        choose();
        if (cancelled()) {
            discard();
            continue;
        }
        if (shortBatch()) {
            ++stats.shortBatchCycles;
            break;
        }
        stack();
        if (needsSync()) {
            synchronize();
            continue;
        }
        classify();
        if (outOfWidth())
            break;
        if (!reserved()) {
            assemble();
            if (incomplete()) {
                waitMembers();
                break;
            }
            if (tooLarge() || checkpointFull())
                break;
            if (robFull()) {
                denyROB();
                break;
            }
            selectIQ();
            if (iqFull()) {
                denyIQ();
                break;
            }
            measure();
            if (lsqFull()) {
                denyLSQ();
                break;
            }
            if (prfFull()) {
                denyPRF();
                break;
            }
        }
        if (unavailable()) {
            diagnose();
            break;
        }
        take();
        if (waitBefore()) {
            serialize();
            break;
        }
        if (orderNext())
            markNext();
        reserve();
        bind();
        publish();
        if (hint()) {
            spin();
            break;
        }
        if (fence()) {
            holdYounger();
            break;
        }
    }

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
        if (cpu->frontend) {
            if (inst->isSquashed()) continue;
            auto &members = deliveryMembers[inst->threadNumber];
            auto found = members.find(inst->seqNum);
            fatal_if(found == members.end() || !found->second.described ||
                     found->second.inst,
                     "Functional member [sn:%llu] lacks a delivery description",
                     inst->seqNum);
            found->second.inst = inst;
        } else {
            insts[inst->threadNumber].push_back(inst);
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
        const RegId flat_reg = src_reg.flatten(*isa);
        if (inst->coreFunctionalFacts)
            inst->coreFunctionalFacts->observeSource(src_idx, src_reg, flat_reg);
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

        RegId flat_dest_regid = dest_reg.flatten(*isa);
        flat_dest_regid.setNumPinnedWrites(dest_reg.getNumPinnedWrites());
        if (inst->isInternalLoadDest(dest_idx)) {
            const auto reg = freeList->getReg(flat_dest_regid.classValue());
            reg->setNumPinnedWrites(0);
            reg->setNumPinnedWritesToComplete(1);
            scoreboard->unsetReg(reg);
            if (reg->is(IntRegClass))
                renameOffsets[reg->index()] = 0;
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
        if (cpu->frontend && !inst->eliminatedMove &&
            flat_dest_regid.is(IntRegClass))
            renameOffsets[rename_result.first->index()] = 0;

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
    const auto retired_fence = fromCommit->commitInfo[tid].retiredRenameFence;
    if (retired_fence && pendingRenameFence[tid] == retired_fence) {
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
