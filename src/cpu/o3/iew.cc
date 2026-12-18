/*
 * Copyright (c) 2010-2013, 2018-2019, 2025 Arm Limited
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

// @todo: Fix the instantaneous communication among all the stages within
// iew.  There's a clear delay between issue and execute, yet backwards
// communication happens simultaneously.

#include "cpu/o3/iew.hh"

#include <queue>
#include <string>

#include "arch/generic/pcstate.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/frontend_record.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/fu_pool.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/lsq_unit.hh"
#include "cpu/o3/scoreboard.hh"
#include "cpu/o3/stage_link.hh"
#include "debug/Activity.hh"
#include "debug/Drain.hh"
#include "debug/IEW.hh"
#include "params/BaseO3CPU.hh"
#include "sim/cur_tick.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

namespace o3
{

// clang-format off
std::string IEW::IEWStats::statusStrings[ThreadStatusMax] = {
    "running",
    "blocked",
    "idle",
    "startSquash",
    "squashing",
    "unblocking",
};
// clang-format on

IEW::IEW(CPU *_cpu, const BaseO3CPUParams &params)
    : cpu(_cpu),
      instQueue(_cpu, this, params),
      ldstQueue(_cpu, this, params),
      commitToIEWDelay(params.iew->params().fromCommit),
      renameToIEWDelay(params.iew->params().fromRename),
      dispatchWidth(params.iew->params().dispatchWidth),
      issueWidth(params.iew->params().issueWidth),
      numThreads(params.numThreads),
      iewStats(cpu)
{
    fatal_if(params.frontend && (!dispatchWidth || !issueWidth),
             "SPR requires positive dispatch and issue widths");
    if (dispatchWidth > MaxWidth)
        fatal("dispatchWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             dispatchWidth, static_cast<int>(MaxWidth));
    if (issueWidth > MaxWidth)
        fatal("issueWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             issueWidth, static_cast<int>(MaxWidth));

    _status = Active;

    // Retrieve a list of all available FU pools
    fuPools = instQueue.allFUPools();

    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        dispatchStatus[tid] = Running;
        fetchRedirect[tid] = false;
    }

    updateLSQNextCycle = true;

    // Rename limits allocation slots, not DynInst count: a zero-slot
    // follower may still be emitted after renameWidth slots are consumed.
    // Bound the skid queue by the actual per-cycle transfer array capacity
    // across the forward and backpressure propagation delays.
    skidBufferMax = (renameToIEWDelay + params.rename->params().fromIEW) * MaxWidth;
}

std::string
IEW::name() const
{
    return cpu->name() + ".iew";
}

void
IEW::regProbePoints()
{
    ppDispatch = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Dispatch");
    ppMispredict = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Mispredict");
    /**
     * Probe point with dynamic instruction as the argument used to probe when
     * an instruction starts to execute.
     */
    ppExecute = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Execute");
    /**
     * Probe point with dynamic instruction as the argument used to probe when
     * an instruction execution completes and it is marked ready to commit.
     */
    ppToCommit = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "ToCommit");
}

IEW::IEWStats::IEWStats(CPU *cpu)
    : statistics::Group(cpu->params().iew),
      ADD_STAT(dispatchStatus, statistics::units::Cycle::get(),
               "Dispatch status cycles"),
      ADD_STAT(execStatus, statistics::units::Cycle::get(),
               "Number of cycles IEW is blocking"),
      ADD_STAT(dispatchedInsts, statistics::units::Count::get(),
               "Number of instructions dispatched to IQ"),
      ADD_STAT(dispSquashedInsts, statistics::units::Count::get(),
               "Number of squashed instructions skipped by dispatch"),
      ADD_STAT(dispLoadInsts, statistics::units::Count::get(),
               "Number of dispatched load instructions"),
      ADD_STAT(dispStoreInsts, statistics::units::Count::get(),
               "Number of dispatched store instructions"),
      ADD_STAT(dispNonSpecInsts, statistics::units::Count::get(),
               "Number of dispatched non-speculative instructions"),
      ADD_STAT(iqFullEvents, statistics::units::Count::get(),
               "Number of times the IQ has become full, causing a stall"),
      ADD_STAT(lsqFullEvents, statistics::units::Count::get(),
               "Number of times the LSQ has become full, causing a stall"),
      ADD_STAT(memOrderViolationEvents, statistics::units::Count::get(),
               "Number of memory order violations"),
      ADD_STAT(predictedTakenIncorrect, statistics::units::Count::get(),
               "Number of branches that were predicted taken incorrectly"),
      ADD_STAT(predictedNotTakenIncorrect, statistics::units::Count::get(),
               "Number of branches that were predicted not taken incorrectly"),
      ADD_STAT(branchMispredicts, statistics::units::Count::get(),
               "Number of branch mispredicts detected at execute",
               predictedTakenIncorrect + predictedNotTakenIncorrect),
      executedInstStats(cpu),
      ADD_STAT(instsToCommit, statistics::units::Count::get(),
               "Cumulative count of insts sent to commit"),
      ADD_STAT(writebackCount, statistics::units::Count::get(),
               "Cumulative count of insts written-back"),
      ADD_STAT(producerInst, statistics::units::Count::get(),
               "Number of instructions producing a value"),
      ADD_STAT(consumerInst, statistics::units::Count::get(),
               "Number of instructions consuming a value"),
      ADD_STAT(wbRate,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Cycle>::get(),
               "Insts written-back per cycle"),
      ADD_STAT(wbFanout,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Count>::get(),
               "Average fanout of values written-back")
{
    dispatchStatus.init(ThreadStatusMax)
        .flags(statistics::pdf | statistics::nozero);
    execStatus.init(ThreadStatusMax)
        .flags(statistics::pdf | statistics::nozero);
    for (int i = 0; i < ThreadStatusMax; ++i) {
        dispatchStatus.subname(i, statusStrings[i]);
        dispatchStatus.subdesc(i, "Number of cycles dispatch is " +
                                      statusStrings[i]);
        execStatus.subname(i, statusStrings[i]);
        execStatus.subdesc(i,
                           "Number of cycles dispatch is " + statusStrings[i]);
    }

    instsToCommit
        .init(cpu->numThreads)
        .flags(statistics::total);

    writebackCount
        .init(cpu->numThreads)
        .flags(statistics::total);

    producerInst
        .init(cpu->numThreads)
        .flags(statistics::total);

    consumerInst
        .init(cpu->numThreads)
        .flags(statistics::total);

    wbRate
        .flags(statistics::total);
    wbRate = writebackCount / cpu->baseStats.numCycles;

    wbFanout
        .flags(statistics::total);
    wbFanout = producerInst / consumerInst;
}

IEW::IEWStats::ExecutedInstStats::ExecutedInstStats(CPU *cpu)
    : statistics::Group(cpu->params().iew),
    ADD_STAT(numSquashedInsts, statistics::units::Count::get(),
             "Number of squashed instructions skipped in execute"),
    ADD_STAT(numSwp, statistics::units::Count::get(),
             "Number of swp insts executed")
{
    numSwp
        .init(cpu->numThreads)
        .flags(statistics::total);
}

void
IEW::startupStage()
{
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        toRename->iewInfo[tid].usedIQ = true;
        toRename->iewInfo[tid].freeIQEntries =
            instQueue.numFreeEntries(tid);

        toRename->iewInfo[tid].usedLSQ = true;
        toRename->iewInfo[tid].freeLQEntries =
            ldstQueue.numFreeLoadEntries(tid);
        toRename->iewInfo[tid].freeSQEntries =
            ldstQueue.numFreeStoreEntries(tid);
    }

    // Initialize the checker's dcache port here
    if (cpu->checker) {
        cpu->checker->setDcachePort(&ldstQueue.getDataPort());
    }

    cpu->activateStage(CPU::IEWIdx);
}

void
IEW::clearStates(ThreadID tid)
{
    toRename->iewInfo[tid].usedIQ = true;
    toRename->iewInfo[tid].freeIQEntries =
        instQueue.numFreeEntries(tid);

    toRename->iewInfo[tid].usedLSQ = true;
    toRename->iewInfo[tid].freeLQEntries = ldstQueue.numFreeLoadEntries(tid);
    toRename->iewInfo[tid].freeSQEntries = ldstQueue.numFreeStoreEntries(tid);

    // Clear out any of this thread's instructions being sent to commit.
    cpu->iewQueue.visit([tid](IEWStruct &iew_struct) {
        removeCommThreadInsts(tid, iew_struct);
        auto &resolutions = iew_struct.branchResolutions;
        resolutions.erase(std::remove_if(resolutions.begin(), resolutions.end(),
            [tid](const auto &entry) {
                return entry.instruction && entry.instruction->threadNumber == tid;
            }), resolutions.end());
        iew_struct.clearThread(tid);
    });

    // Clear out any of this thread's instructions being sent to prior stages.
    cpu->feedback.visit([tid](TimeStruct &time_struct) {
        time_struct.iewInfo[tid] = {};
        time_struct.iewBlock[tid] = false;
        time_struct.iewUnblock[tid] = false;
    });
}

void
IEW::setFeedback(StageLink<TimeStruct> *tb_ptr)
{
    feedback = tb_ptr;

    feedback->bindFeedback(fromCommit, commitToIEWDelay);

    // Setup wire to write information back to previous stages.
    feedback->bind(toRename);

    feedback->bind(toFetch);

    // The IQ receives its own copy of commit feedback.
    instQueue.setFeedback(tb_ptr);
}

void
IEW::setRenameQueue(StageLink<RenameStruct> *rq_ptr)
{
    renameQueue = rq_ptr;

    // Setup wire to read information from rename queue.
    renameQueue->bind(fromRename, renameToIEWDelay);
}

void
IEW::setIEWQueue(StageLink<IEWStruct> *iq_ptr)
{
    iewQueue = iq_ptr;

    // Setup wire to write instructions to commit.
    iewQueue->bind(toCommit);
}

void
IEW::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;

    ldstQueue.setActiveThreads(at_ptr);
    instQueue.setActiveThreads(at_ptr);
}

void
IEW::setScoreboard(Scoreboard *sb_ptr)
{
    scoreboard = sb_ptr;
}

bool
IEW::isDrained() const
{
    bool drained = ldstQueue.isDrained() && instQueue.isDrained();

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (!insts[tid].empty()) {
            DPRINTF(Drain, "%i: Insts not empty.\n", tid);
            drained = false;
        }
        if (!skidBuffer[tid].empty()) {
            DPRINTF(Drain, "%i: Skid buffer not empty.\n", tid);
            drained = false;
        }
        drained = drained && dispatchStatus[tid] == Running;
    }

    // Also check the FU pool as instructions are "stored" in FU
    // completion events until they are done and not accounted for
    // above
    for (FUPool *fu_pool : fuPools) {
        if (!fu_pool->isDrained()) {
            DPRINTF(Drain, "FU pool still busy.\n");
            drained = false;
            break;
        }
    }

    return drained;
}

void
IEW::drainSanityCheck() const
{
    assert(isDrained());

    instQueue.drainSanityCheck();
    ldstQueue.drainSanityCheck();
}

void
IEW::takeOverFrom()
{
    // Reset all state.
    _status = Active;

    instQueue.takeOverFrom();
    ldstQueue.takeOverFrom();
    for (FUPool *fu_pool : fuPools) {
        fu_pool->takeOverFrom();
    }

    startupStage();
    cpu->activityThisCycle();

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        dispatchStatus[tid] = Running;
        fetchRedirect[tid] = false;
    }

    updateLSQNextCycle = true;

}

void
IEW::squash(ThreadID tid)
{
    DPRINTF(IEW, "[tid:%i] Squashing all instructions.\n", tid);

    // Tell the IQ to start squashing.
    instQueue.squash(tid);

    // Tell the LDSTQ to start squashing.
    ldstQueue.squash(fromCommit->commitInfo[tid].doneSeqNum, tid);
    updatedQueues = true;

    // Clear the skid buffer in case it has any data in it.
    DPRINTF(IEW,
            "Removing skidbuffer instructions until "
            "[sn:%llu] [tid:%i]\n",
            fromCommit->commitInfo[tid].doneSeqNum, tid);

    while (!skidBuffer[tid].empty()) {
        if (skidBuffer[tid].front()->isLoad()) {
            toRename->iewInfo[tid].dispatchedToLQ++;
        }
        if (skidBuffer[tid].front()->isStore() ||
            skidBuffer[tid].front()->isAtomic()) {
            toRename->iewInfo[tid].dispatchedToSQ++;
        }

        toRename->iewInfo[tid].dispatched += skidBuffer[tid].front()->backendSlots();

        skidBuffer[tid].pop();
    }

}

void
IEW::squashDueToBranch(const DynInstPtr& inst, ThreadID tid)
{
    DPRINTF(IEW, "[tid:%i] [sn:%llu] Squashing from a specific instruction,"
            " PC: %s "
            "\n", tid, inst->seqNum, inst->pcState() );

    if (!toCommit->squash[tid] ||
            inst->seqNum < toCommit->squashedSeqNum[tid]) {
        toCommit->squash[tid] = true;
        toCommit->squashedSeqNum[tid] = inst->seqNum;
        toCommit->branchTaken[tid] = inst->pcState().branching();

        set(toCommit->pc[tid], inst->pcState());
        inst->staticInst->advancePC(*toCommit->pc[tid]);

        const bool internal = inst->staticInst->isMicrocodeControl();
        toCommit->mispredictInst[tid] = internal ? nullptr : inst;
        if (!internal)
            instQueue.resolveRedirect(tid, inst->seqNum);
        toCommit->recoveryCause[tid] = internal ?
            RecoveryCause::Microcode : RecoveryCause::Branch;
        toCommit->includeSquashInst[tid] = false;

        wroteFeedback = true;
    }

}

void
IEW::squashDueToMemOrder(const DynInstPtr& inst, ThreadID tid,
                        RecoveryCause cause)
{
    DPRINTF(IEW, "[tid:%i] Memory violation, squashing violator and younger "
            "insts, PC: %s [sn:%llu].\n", tid, inst->pcState(), inst->seqNum);
    // Need to include inst->seqNum in the following comparison to cover the
    // corner case when a branch misprediction and a memory violation for the
    // same instruction (e.g. load PC) are detected in the same cycle.  In this
    // case the memory violator should take precedence over the branch
    // misprediction because it requires the violator itself to be included in
    // the squash.
    if (!toCommit->squash[tid] ||
            inst->seqNum <= toCommit->squashedSeqNum[tid]) {
        toCommit->squash[tid] = true;

        toCommit->squashedSeqNum[tid] = inst->seqNum;
        set(toCommit->pc[tid], inst->pcState());
        toCommit->mispredictInst[tid] = NULL;
        toCommit->recoveryCause[tid] = cause;

        // Must include the memory violator in the squash.
        toCommit->includeSquashInst[tid] = true;

        wroteFeedback = true;
    }
}

void
IEW::block(ThreadID tid)
{
    DPRINTF(IEW, "[tid:%i] Blocking.\n", tid);

    if (dispatchStatus[tid] != Blocked &&
        dispatchStatus[tid] != Unblocking) {
        toRename->iewBlock[tid] = true;
        wroteFeedback = true;
    }

    // Add the current inputs to the skid buffer so they can be
    // reprocessed when this stage unblocks.
    skidInsert(tid);

    dispatchStatus[tid] = Blocked;
}

void
IEW::unblock(ThreadID tid)
{
    DPRINTF(IEW, "[tid:%i] Reading instructions out of the skid "
            "buffer %u.\n",tid, tid);

    // If the skid bufffer is empty, signal back to previous stages to unblock.
    // Also switch status to running.
    if (skidBuffer[tid].empty()) {
        toRename->iewUnblock[tid] = true;
        wroteFeedback = true;
        DPRINTF(IEW, "[tid:%i] Done unblocking.\n",tid);
        dispatchStatus[tid] = Running;
    }
}

void
IEW::wakeDependents(const DynInstPtr& inst)
{
    instQueue.wakeDependents(inst);
}

void
IEW::wakeCommittedMiscRegDependents(const DynInstPtr &inst)
{
    int dependents = 0;
    const bool update_producer = inst->lastWakeDependents == -1;

    DPRINTF(IEW,
            "Waking misc register dependents of committed instruction.\n");

    assert(!inst->isSquashed());

    for (int i = 0; i < inst->numDestRegs(); i++) {
        PhysRegIdPtr dest_reg = inst->renamedDestIdx(i);
        if (!dest_reg->is(MiscRegClass)) {
            continue;
        }

        dependents += instQueue.wakeDependents(dest_reg);

        DPRINTF(IEW, "Setting committed misc register %i (%s)\n",
                dest_reg->index(), dest_reg->className());
        scoreboard->setReg(dest_reg);
    }

    if (dependents) {
        ThreadID tid = inst->threadNumber;
        if (update_producer) {
            iewStats.producerInst[tid]++;
        }
        iewStats.consumerInst[tid] += dependents;
    }
}

void
IEW::rescheduleMemInst(const DynInstPtr& inst)
{
    instQueue.rescheduleMemInst(inst);
}

void
IEW::replayMemInst(const DynInstPtr& inst)
{
    instQueue.replayMemInst(inst);
}

bool
IEW::replayOneMemInst(const DynInstPtr& inst)
{
    return instQueue.replayOneMemInst(inst);
}

void
IEW::instToCommit(const DynInstPtr& inst)
{
    if (inst->completionNotBefore > curTick()) {
        instQueue.scheduleCompletion(inst);
        return;
    }
    // Functional completion notifications retain the IEW-to-Commit latency.
    // Execution ports and result paths already own their throughput; this
    // transport does not add an unrelated shared writeback bottleneck.
    auto &completed = iewQueue->output();
    completed.insts.push_back(inst);
    completed.size = completed.insts.size();
}

void
IEW::skidInsert(ThreadID tid)
{
    DynInstPtr inst = NULL;

    while (!insts[tid].empty()) {
        inst = insts[tid].front();

        insts[tid].pop();

        DPRINTF(IEW,"[tid:%i] Inserting [sn:%lli] PC:%s into "
                "dispatch skidBuffer %i\n",tid, inst->seqNum,
                inst->pcState(),tid);

        skidBuffer[tid].push(inst);
    }

    assert(skidBuffer[tid].size() <= skidBufferMax &&
           "Skidbuffer Exceeded Max Size");
}

void
IEW::updateStatus()
{
    bool any_unblocking = false;

    for (ThreadID tid : *activeThreads) {
        if (dispatchStatus[tid] == Unblocking) {
            any_unblocking = true;
            break;
        }
    }

    // If there are no ready instructions waiting to be scheduled by the IQ,
    // and there's no stores waiting to write back, and dispatch is not
    // unblocking, then there is no internal activity for the IEW stage.
    instQueue.iqIOStats.intInstQueueReads++;
    if (_status == Active && !instQueue.hasReadyInsts() &&
        !ldstQueue.willWB() && !any_unblocking) {
        DPRINTF(IEW, "IEW switching to idle\n");

        deactivateStage();

        _status = Inactive;
    } else if (_status == Inactive && (instQueue.hasReadyInsts() ||
                                       ldstQueue.willWB() ||
                                       any_unblocking)) {
        // Otherwise there is internal activity.  Set to active.
        DPRINTF(IEW, "IEW switching to active\n");

        activateStage();

        _status = Active;
    }
}

void
IEW::sortInsts()
{
    int insts_from_rename = fromRename->size;
#ifdef GEM5_DEBUG
    for (ThreadID tid = 0; tid < numThreads; tid++)
        assert(insts[tid].empty());
#endif
    for (int i = 0; i < insts_from_rename; ++i) {
        insts[fromRename->insts[i]->threadNumber].push(fromRename->insts[i]);
    }
}

void
IEW::emptyRenameInsts(ThreadID tid)
{
    DPRINTF(IEW, "[tid:%i] Removing incoming rename instructions\n", tid);

    while (!insts[tid].empty()) {

        if (insts[tid].front()->isLoad()) {
            toRename->iewInfo[tid].dispatchedToLQ++;
        }
        if (insts[tid].front()->isStore() ||
            insts[tid].front()->isAtomic()) {
            toRename->iewInfo[tid].dispatchedToSQ++;
        }

        toRename->iewInfo[tid].dispatched += insts[tid].front()->backendSlots();

        insts[tid].pop();
    }
}

void
IEW::wakeCPU()
{
    cpu->wakeCPU();
}

void
IEW::activityThisCycle()
{
    DPRINTF(Activity, "Activity this cycle.\n");
    cpu->activityThisCycle();
}

void
IEW::activateStage()
{
    DPRINTF(Activity, "Activating stage.\n");
    cpu->activateStage(CPU::IEWIdx);
}

void
IEW::deactivateStage()
{
    DPRINTF(Activity, "Deactivating stage.\n");
    cpu->deactivateStage(CPU::IEWIdx);
}

void
IEW::dispatch(ThreadID tid)
{
    auto &status = dispatchStatus[tid];
    auto cutoff = [&] { return fromCommit->commitInfo[tid].squash; };
    auto discard = [&] {
        emptyRenameInsts(tid);
        ++iewStats.dispatchStatus[Squashing];
    };
    auto blocked = [&] { return status == Blocked; };
    auto reopen = [&] {
        status = Unblocking;
        unblock(tid);
    };
    auto recovering = [&] { return status == Squashing; };
    auto restart = [&] { status = Running; };
    auto retry = [&] { return status == Unblocking; };
    auto transfer = [&] {
        ++iewStats.dispatchStatus[status];
        dispatchInsts(tid);
    };
    auto buffer = [&] {
        if (!insts[tid].empty())
            skidInsert(tid);
        unblock(tid);
    };
    if (cutoff()) {
        discard();
    } else {
        if (blocked())
            reopen();
        else if (recovering())
            restart();
        const bool retain = retry();
        transfer();
        if (retain)
            buffer();
    }
}

void
IEW::countDispatch(const DynInstPtr &inst, ThreadID tid)
{
    // Count delivery at dispatch. A single-member instruction may
    // deliver a rename result or a NOP without occupying the IQ.
    // Exclude absorbed stack adjustments and internal helpers. The
    // existing grouped scheduler charge still spans dispatch cycles.
    auto &issued = cpu->uopsIssuedStats;
    const bool bypass = inst->bypassesIQ();
    const auto key = inst->allocationKey();
    if (!issued.deliveryGroupValid[tid] ||
        issued.deliveryGroup[tid] != key) {
        issued.deliveryGroupValid[tid] = true;
        issued.deliveryGroup[tid] = key;
        issued.deliveryGroupCharged[tid] = false;
    }
    unsigned units = 0;
    if (bypass && !inst->stackAbsorbed && !inst->allocationGroup &&
        (!inst->isControl() || (inst->renameValue.published() &&
            inst->isDirectCtrl() && !inst->isCall())) &&
        inst->allocationSlots() &&
        (!inst->staticInst->isMicroop() ||
         (inst->macroop && inst->macroop->functionalMicroops() == 1))) {
        units = inst->allocationSlots();
    } else if (!bypass && inst->macroop &&
               sequenced(orderingForm(*cpu, *inst->macroop))) {
        // The expanded operation allocates multiple slots per scheduler
        // action. Count accepted delivery, not a second port grant.
        units = inst->allocationSlots();
    } else if (!bypass && inst->iqSlots()) {
        units = inst->allocationGroup ? 1 : inst->iqSlots();
    }
    if (units && !issued.deliveryGroupCharged[tid]) {
        cpu->recoveryStats.delivered(inst);
        issued.ANY += units;
        auto &activity = issued.activity[tid];
        const unsigned before = activity.add(uint64_t(cpu->curCycle()), units);
        if (!before)
            ++issued.CYCLES;
        for (unsigned n = std::max(2u, before + 1);
             n <= activity.units && n <= 7; ++n)
            ++issued.deliveryCyclesGE[n - 2];
        issued.deliveryGroupCharged[tid] = true;
    }

    ++iewStats.dispatchedInsts;
    inst->dispatchTick = curTick();
    ppDispatch->notify(inst);
}

void
IEW::dispatchInsts(ThreadID tid)
{
    auto &queue = dispatchStatus[tid] == Unblocking ?
        skidBuffer[tid] : insts[tid];
    if (queue.empty())
        return;

    DynInstPtr inst;
    unsigned members = 0, slots = 0;
    auto &credits = toRename->iewInfo[tid];
    auto more = [&] {
        return !queue.empty() && members < MaxWidth &&
            (slots < dispatchWidth || !queue.front()->allocationSlots());
    };
    auto choose = [&] { inst = queue.front(); };
    auto cancelled = [&] { return inst->isSquashed(); };
    auto discard = [&] {
        ++iewStats.dispSquashedInsts;
        if (inst->isLoad())
            ++credits.dispatchedToLQ;
        if (inst->isStore() || inst->isAtomic())
            ++credits.dispatchedToSQ;
    };
    auto iqFull = [&] { return !inst->bypassesIQ() && instQueue.isFull(inst); };
    auto denyIQ = [&] {
        instQueue.recordAdmissionBlocked(inst);
        ++iewStats.iqFullEvents;
    };
    auto lsqFull = [&] {
        return ((inst->isAtomic() || inst->isStore()) &&
                ldstQueue.sqFull(tid)) ||
            (inst->isLoad() && ldstQueue.lqFull(tid));
    };
    auto denyLSQ = [&] { ++iewStats.lsqFullEvents; };
    auto transaction = [&] {
        const int depth = ldstQueue.numHtmStarts(tid) -
                          ldstQueue.numHtmStops(tid);
        if (depth > 0)
            inst->setHtmTransactionalState(ldstQueue.getLatestHtmUid(tid),
                                           depth);
        else
            inst->clearHtmTransactionalState();
    };
    auto atomic = [&] { return inst->isAtomic(); };
    auto load = [&] { return inst->isLoad(); };
    auto store = [&] { return inst->isStore(); };
    auto data = [&] { return inst->isStoreData(); };
    auto barrier = [&] { return inst->isReadBarrier() || inst->isWriteBarrier(); };
    auto deferred = [&] { return inst->renameValue.deferred(); };
    auto computed = [&] { return inst->renameValue.published(); };
    auto alias = [&] { return inst->eliminatedMove || inst->stackAbsorbed; };
    auto zero = [&] { return inst->staticInst->isZeroIdiom(); };
    auto nop = [&] { return inst->isNop(); };
    auto ordered = [&] {
        return inst->isNonSpeculative() || inst->isStoreConditional();
    };
    auto insertStore = [&] {
        ldstQueue.insertStore(inst);
        ++iewStats.dispStoreInsts;
        ++credits.dispatchedToSQ;
    };
    auto insertLoad = [&] {
        ldstQueue.insertLoad(inst);
        ++iewStats.dispLoadInsts;
        ++credits.dispatchedToLQ;
    };
    auto insertData = [&] { ldstQueue.insertStoreData(inst); };
    auto insertBarrier = [&] {
        inst->setCanCommit();
        instQueue.insertBarrier(inst);
    };
    auto project = [&] { instQueue.insertValueProjection(inst); };
    auto bypass = [&] {
        inst->setIssued();
        inst->setExecuted();
        inst->setCanCommit();
    };
    auto publish = [&] {
        bypass();
        if (inst->getFault() == NoFault)
            instQueue.recordCompletedProducer(inst);
        if (inst->isControl())
            checkMisprediction(inst);
    };
    auto consumeNop = [&] {
        bypass();
        instQueue.recordProducer(inst);
        ++cpu->executeStats[tid]->numNop;
    };
    auto serialize = [&] {
        inst->setCanCommit();
        instQueue.insertNonSpec(inst);
        ++iewStats.dispNonSpecInsts;
    };
    auto enqueue = [&] { instQueue.insert(inst); };
    auto account = [&] { countDispatch(inst, tid); };
    auto acknowledge = [&] {
        ++members;
        slots += inst->allocationSlots();
        credits.dispatched += inst->backendSlots();
        queue.pop();
    };
    auto retain = [&] {
        block(tid);
        toRename->iewUnblock[tid] = false;
    };
    auto pending = [&] { return !queue.empty(); };
    while (more()) {
        choose();
        if (cancelled()) {
            discard();
            acknowledge();
            continue;
        }
        if (iqFull()) {
            denyIQ();
            break;
        }
        if (lsqFull()) {
            denyLSQ();
            break;
        }
        transaction();
        if (atomic()) {
            insertStore();
            serialize();
        } else if (load() || store() || data()) {
            if (load())
                insertLoad();
            else if (store())
                insertStore();
            else
                insertData();
            if (ordered())
                serialize();
            else
                enqueue();
        } else if (barrier()) {
            insertBarrier();
        } else if (deferred()) {
            project();
        } else if (computed()) {
            publish();
        } else if (alias()) {
            bypass();
        } else if (zero()) {
            publish();
        } else if (nop()) {
            consumeNop();
        } else if (ordered()) {
            serialize();
        } else {
            enqueue();
        }
        account();
        acknowledge();
    }
    if (pending())
        retain();
}

void
IEW::executeInsts()
{
    unsigned remaining = instQueue.openExecution();
    DynInstPtr inst;
    Fault fault;
    auto more = [&] { return remaining != 0; };
    auto take = [&] {
        --remaining;
        inst = instQueue.getInstToExecute();
        ppExecute->notify(inst);
    };
    auto cancelled = [&] { return inst->isSquashed(); };
    auto discard = [&] {
        inst->setExecuted();
        inst->setCanCommit();
        ++iewStats.executedInstStats.numSquashedInsts;
    };
    auto memory = [&] { return inst->isMemRef(); };
    auto address = [&] {
        if (inst->isAtomic() || inst->isStore())
            fault = ldstQueue.executeStore(inst);
        else if (inst->isLoad())
            fault = ldstQueue.executeLoad(inst);
        else
            panic("Unexpected memory type");
    };
    auto delayed = [&] {
        return inst->isTranslationDelayed() && fault == NoFault;
    };
    auto waitForTranslation = [&] { ldstQueue.deferTranslation(inst); };
    auto prefetch = [&] {
        return inst->isLoad() &&
            (inst->isDataPrefetch() || inst->isInstPrefetch());
    };
    auto ignoreFault = [&] { inst->fault = NoFault; };
    auto storeDone = [&] {
        return inst->isStore() && !inst->isAtomic() &&
            (fault != NoFault || !inst->readPredicate() ||
             !inst->isStoreConditional());
    };
    auto evaluate = [&] {
        // Preserve a fetch fault and results already evaluated by their FU.
        if (inst->getFault() == NoFault && !inst->wasEvaluatedByResource()) {
            inst->execute();
            if (!inst->readPredicate())
                inst->forwardOldRegs();
        }
        inst->setExecuted();
    };
    auto bypass = [&] {
        return inst->completionNotBefore > curTick() &&
            inst->getFault() == NoFault;
    };
    auto forward = [&] { instQueue.wakeDependents(inst); };
    auto complete = [&] {
        inst->setExecuted();
        instToCommit(inst);
    };
    auto resolve = [&] {
        updateExeInstStats(inst);
        checkMisprediction(inst, true);
    };
    auto violated = [&] { return ldstQueue.violation(inst->threadNumber); };
    auto recover = [&] {
        const auto tid = inst->threadNumber;
        auto violator = ldstQueue.getMemDepViolator(tid);
        // Compare the violating load's age, not the discovering store's.
        squashDueToMemOrder(violator, tid, inst->isLoad() ?
            RecoveryCause::Snoop : RecoveryCause::MemoryOrdering);
        fetchRedirect[tid] = true;
        ++iewStats.memOrderViolationEvents;
    };
    while (more()) {
        take();
        if (cancelled()) {
            discard();
            continue;
        }
        if (memory()) {
            address();
            if (delayed()) {
                waitForTranslation();
                continue;
            }
            if (prefetch())
                ignoreFault();
            else if (storeDone())
                complete();
        } else {
            evaluate();
            if (bypass())
                forward();
            complete();
        }
        resolve();
        if (violated())
            recover();
    }
    updatedQueues = true;
    cpu->activityThisCycle();
}

void
IEW::writebackInsts()
{
    if (toCommit->insts.empty())
        return;
    size_t cursor = 0;
    DynInstPtr inst;
    auto more = [&] { return cursor < toCommit->insts.size(); };
    auto notify = [&] {
        inst = toCommit->insts[cursor++];
        ++iewStats.instsToCommit[inst->threadNumber];
        ppToCommit->notify(inst);
    };
    // Faults and unexecuted strictly ordered loads only notify Commit.
    auto ready = [&] {
        return !inst->isSquashed() && inst->isExecuted() &&
            inst->getFault() == NoFault;
    };
    auto wake = [&] {
        const ThreadID tid = inst->threadNumber;
        int dependents = instQueue.wakeDependents(inst);

        for (int i = 0; i < inst->numDestRegs(); i++) {
            PhysRegIdPtr dest_reg = inst->renamedDestIdx(i);
            if (dest_reg->is(MiscRegClass)) {
                continue;
            }

            // Mark register as ready if not pinned
            if (dest_reg->getNumPinnedWritesToComplete() == 0) {
                DPRINTF(IEW, "Setting Destination Register %i (%s)\n",
                        dest_reg->index(), dest_reg->className());
                scoreboard->setReg(dest_reg);
            }
        }

        // Misc-register dependents are excluded here. They are woken and
        // accounted for after the producer commits its misc-register
        // updates.
        if (dependents) {
            iewStats.producerInst[tid]++;
            iewStats.consumerInst[tid] += dependents;
        }

        iewStats.writebackCount[tid]++;
        if (inst->internalLoadValue)
            cpu->completeInternalLoadValue(inst);
        if (auto reg = inst->lastTemporaryOperand())
            cpu->releaseTemporaryEntry(reg);
    };
    while (more()) {
        notify();
        if (ready())
            wake();
    }
}

void
IEW::receiveRedirects()
{
    // Withdraw younger producers before delivering due endpoints. The
    // rename inbox is consumed later, including zero-delay arrivals.
    wroteFeedback = false;
    updatedQueues = false;
    for (ThreadID tid : *activeThreads) {
        fetchRedirect[tid] = false;
        auto cutoff = [&] { return fromCommit->commitInfo[tid].squash; };
        auto cancel = [&] {
            squash(tid);
            toRename->iewInfo[tid].redirectObserved =
                fromCommit->commitInfo[tid].redirectEpoch;
            wroteFeedback = true;
            if (fromCommit->commitInfo[tid].squashAllArch) {
                toRename->iewInfo[tid].archSquashCompleted =
                    fromCommit->commitInfo[tid].archSquashEpoch;
                wroteFeedback = true;
            }

            if (dispatchStatus[tid] == Blocked ||
                dispatchStatus[tid] == Unblocking) {
                toRename->iewUnblock[tid] = true;
                wroteFeedback = true;
            }

            dispatchStatus[tid] = Squashing;
            fetchRedirect[tid] = false;
        };
        if (cutoff())
            cancel();
    }
    for (auto *pool : fuPools)
        pool->processFreeUnits();
}

void
IEW::dispatchFromRename()
{
    sortInsts();
    for (ThreadID tid : *activeThreads)
        dispatch(tid);
    cpu->executionActivityStats.observe();
}

void
IEW::finishCycle()
{
    const bool broadcast_free_entries = updatedQueues || updateLSQNextCycle;
    updateLSQNextCycle = false;

    // Retire feedback is sampled after this edge's grants. A replay or a
    // non-speculative release can first compete at the next selection.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const auto &signal = fromCommit->commitInfo[tid];
        // Retired stores and loads outlive suspension of the issuing thread.
        if (!signal.doneSeqNum && activeThreads->size() != numThreads &&
            std::find(activeThreads->begin(), activeThreads->end(), tid) ==
                activeThreads->end())
            continue;
        auto cancelled = [&] { return signal.squash || signal.robSquashing; };
        auto retired = [&] { return signal.doneSeqNum != 0; };
        auto release = [&] {
            auto through = signal.doneSeqNum;
            ldstQueue.commitStores(through, tid);
            ldstQueue.commitLoads(through, tid);
            instQueue.commit(through, tid);
            updateLSQNextCycle = true;
        };
        auto permitted = [&] { return signal.nonSpecSeqNum != 0; };
        auto ordered = [&] { return signal.strictlyOrdered; };
        auto replay = [&] {
            instQueue.replayMemInst(signal.strictlyOrderedLoad);
            signal.strictlyOrderedLoad->setAtCommit();
        };
        auto enable = [&] { instQueue.scheduleNonSpec(signal.nonSpecSeqNum); };
        auto changed = [&] { return broadcast_free_entries; };
        auto advertise = [&] {
            toFetch->iewInfo[tid].iqCount = instQueue.getCount(tid);
            toFetch->iewInfo[tid].ldstqCount = ldstQueue.getCount(tid);
            auto &capacity = toRename->iewInfo[tid];
            capacity.usedIQ = capacity.usedLSQ = true;
            capacity.freeIQEntries = instQueue.numFreeEntries(tid);
            capacity.freeLQEntries = ldstQueue.numFreeLoadEntries(tid);
            capacity.freeSQEntries = ldstQueue.numFreeStoreEntries(tid);
            wroteFeedback = true;
        };
        if (!cancelled()) {
            if (retired())
                release();
            if (permitted()) {
                if (ordered())
                    replay();
                else
                    enable();
            }
        }
        if (changed())
            advertise();
    }

    DPRINTF(IEW,
            "IQ has %i free entries (Can schedule: %i).  "
            "LQ has %i free entries. SQ has %i free entries.\n",
            instQueue.numFreeEntries(), instQueue.hasReadyInsts(),
            ldstQueue.numFreeLoadEntries(), ldstQueue.numFreeStoreEntries());

    instQueue.sampleQueueOccupancy();
    updateStatus();

    if (wroteFeedback) {
        DPRINTF(Activity, "Activity this cycle.\n");
        cpu->activityThisCycle();
    }
}

void
IEW::updateExeInstStats(const DynInstPtr& inst)
{
    ThreadID tid = inst->threadNumber;

    cpu->executeStats[tid]->numInsts++;

    inst->completeTick = curTick() - inst->fetchTick;

    //
    // ALU Operations
    //
    if (inst->isInteger()) {
        cpu->executeStats[tid]->numIntAluAccesses++;
    }

    if (inst->isFloating()) {
        cpu->executeStats[tid]->numFpAluAccesses++;
    }

    if (inst->isVector()) {
        cpu->executeStats[tid]->numVecAluAccesses++;
    }

    //
    //  Control operations
    //
    if (inst->isControl()) {
        cpu->executeStats[tid]->numBranches++;
    }

    //
    //  Memory operations
    //
    if (inst->isMemRef()) {
        cpu->executeStats[tid]->numMemRefs++;

        if (inst->isLoad()) {
            cpu->executeStats[tid]->numLoadInsts++;
        }
    }
}

void
IEW::checkMisprediction(const DynInstPtr &inst, bool executing)
{
    ThreadID tid = inst->threadNumber;
    inst->recordExecutionBranch();
    notifyBranchResolution(inst);
    if (!fetchRedirect[tid] ||
        !toCommit->squash[tid] ||
        toCommit->squashedSeqNum[tid] > inst->seqNum) {

        if ((!inst->isLoad() || inst->isExecuted()) && inst->mispredicted()) {
            inst->executionBranchMispredicted =
                inst->mispredictedArchitecturalAddress();
            inst->setBranchPredMispredicted();
            fetchRedirect[tid] = true;

            DPRINTF(IEW, "[tid:%i] [sn:%llu] Execute: "
                    "Branch mispredict detected.\n",
                    tid, inst->seqNum);
            DPRINTF(IEW, "[tid:%i] [sn:%llu] Predicted target was PC: %s\n",
                    tid, inst->seqNum, inst->readPredTarg());
            DPRINTF(IEW, "[tid:%i] [sn:%llu] Execute: "
                    "Redirecting fetch to PC: %s\n",
                    tid, inst->seqNum, inst->pcState());
            // If incorrect, then signal the ROB that it must be squashed.
            squashDueToBranch(inst, tid);
            if (executing)
                ppMispredict->notify(inst);

            if (inst->readPredTaken()) {
                iewStats.predictedTakenIncorrect++;
            } else {
                iewStats.predictedNotTakenIncorrect++;
            }
        }
    }
}

void
IEW::notifyBranchResolution(const DynInstPtr &inst)
{
    if (!inst->isControl() || !inst->isExecuted() || inst->isSquashed() ||
        inst->getFault() != NoFault || inst->predictionResolutionSent)
        return;
    auto history = inst->predictionTransaction.lock();
    if (!history || !history->valid || !history->needsResolution) return;
    auto target = std::unique_ptr<PCStateBase>(inst->pcState().clone());
    inst->staticInst->advancePC(*target);
    toCommit->branchResolutions.push_back({inst, std::move(target),
        inst->predictionVersion,
        inst->isUncondCtrl() || inst->pcState().branching()});
    inst->predictionResolutionSent = true;
    wroteFeedback = true;
}

} // namespace o3
} // namespace gem5
