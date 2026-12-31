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
#include "arch/x86/pcstate.hh"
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
      dispatchWidth(params.iew->params().dispatchWidth),
      issueWidth(params.iew->params().issueWidth),
      numThreads(params.numThreads),
      iewStats(cpu)
{
    fatal_if(!dispatchWidth || !issueWidth,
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

    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        dispatchStatus[tid] = Running;
        fetchRedirect[tid] = false;
    }

    updateLSQNextCycle = true;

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
               "Dynamic instructions received by IEW, including IQ bypass"),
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
    // Initialize the checker's dcache port here
    if (cpu->checker) {
        cpu->checker->setDcachePort(&ldstQueue.getDataPort());
    }

    cpu->activateStage(CPU::IEWIdx);
}

void
IEW::clearStates(ThreadID tid)
{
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


    // The IQ receives its own copy of commit feedback.
    instQueue.setFeedback(tb_ptr);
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
        drained = drained && dispatchStatus[tid] == Running;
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
    instQueue.fuPool()->takeOverFrom();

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

    // Retire LSQ references first so the walker sees live followers.
    // Internal microcode control discards younger uops just like an
    // architectural redirect, but the instruction stream has not changed.
    const auto &redirect = fromCommit->commitInfo[tid];
    ldstQueue.squash(redirect.doneSeqNum, tid);
    cpu->mmu->squashTiming(cpu->tcBase(tid), redirect.microcodeRedirect);

}

void
IEW::squashDueToBranch(const DynInstPtr &inst, ThreadID tid,
                       const PCStateBase &next)
{
    DPRINTF(IEW, "[tid:%i] [sn:%llu] Squashing from a specific instruction,"
            " PC: %s "
            "\n", tid, inst->seqNum, inst->pcState() );

    if (!toCommit->squash[tid] ||
            inst->seqNum < toCommit->squashedSeqNum[tid]) {
        toCommit->squash[tid] = true;
        toCommit->squashedSeqNum[tid] = inst->seqNum;
        toCommit->branchTaken[tid] = inst->pcState().branching();

        set(toCommit->pc[tid], next);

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

    dispatchStatus[tid] = Blocked;
}

void
IEW::unblock(ThreadID tid)
{
    if (!cpu->reorderBuffer().dispatchHead()) {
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
IEW::instToCommit(const DynInstPtr &inst)
{
    if (inst->completionNotBefore > curTick()) {
        instQueue.scheduleCompletion(inst);
        return;
    }
    // Functional completion notifications retain the IEW-to-Commit latency.
    // Execution ports and result paths already own their throughput; this
    // transport does not add an unrelated shared writeback bottleneck.
    iewQueue->output().insts.push_back(inst);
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
    if (fromCommit->commitInfo[tid].squash) {
        ++iewStats.dispatchStatus[Squashing];
        return;
    }
    auto &status = dispatchStatus[tid];
    if (status == Blocked) {
        status = Unblocking;
        unblock(tid);
    } else if (status == Squashing) {
        status = Running;
    }
    ++iewStats.dispatchStatus[status];
    dispatchInsts(tid);
    if (status == Unblocking)
        unblock(tid);
}

void
IEW::countDispatch(const DynInstPtr &inst)
{
    // Recovery delivery ends on the first accepted scheduler-side unit.
    // RAT issue counts are charged earlier, at successful allocation.
    if (inst->ratAccepted())
        cpu->recoveryStats.delivered(inst);

    ++iewStats.dispatchedInsts;
    inst->dispatchTick = curTick();
    ppDispatch->notify(inst);
}

void
IEW::dispatchInsts(ThreadID tid)
{
    auto &rob = cpu->reorderBuffer();
    unsigned slots = 0;
    for (unsigned members = 0; members < MaxWidth; ++members) {
        const auto inst = rob.dispatchHead();
        if (!inst)
            return;
        if (!inst->isSquashed() && slots + inst->allocationSlots() > dispatchWidth)
            break;

        if (inst->isSquashed()) {
            ++iewStats.dispSquashedInsts;
        } else {
            if (!inst->bypassesIQ() && instQueue.isFull(inst)) {
                instQueue.recordAdmissionBlocked(inst);
                ++iewStats.iqFullEvents;
                break;
            }
            dispatchAccepted(inst, tid);
            countDispatch(inst);
        }
        if (!inst->isSquashed())
            slots += inst->allocationSlots();
        rob.finishDispatch();
    }
    if (rob.dispatchHead()) {
        block(tid);
        toRename->iewUnblock[tid] = false;
    }
}

void
IEW::dispatchAccepted(const DynInstPtr &inst, ThreadID tid)
{
    if (inst->isLoad() && !inst->isAtomic()) {
        ++iewStats.dispLoadInsts;
    } else if (inst->isAtomic() || inst->isStore()) {
        ++iewStats.dispStoreInsts;
    } else if (inst->isStoreData()) {
        assert(inst->sqIdx >= 0);
    } else if (inst->isReadBarrier() || inst->isWriteBarrier()) {
        inst->setCanCommit();
        instQueue.insertBarrier(inst);
        return;
    } else if (inst->renameValue.deferred()) {
        instQueue.insertValueProjection(inst);
        return;
    } else {
        // A projected value is already present. An alias has no new
        // value to broadcast. An ordinary NOP still owns its producer.
        const bool alias = inst->eliminatedMove || inst->stackAbsorbed;
        const bool publish = inst->renameValue.published() ||
            (!alias && inst->staticInst->isZeroIdiom());
        if (publish || alias || inst->isNop()) {
            inst->setIssued();
            inst->setExecuted();
            inst->setCanCommit();
            if (publish) {
                if (inst->getFault() == NoFault)
                    instQueue.recordCompletedProducer(inst);
                if (inst->isControl())
                    checkMisprediction(inst);
            } else if (!alias) {
                instQueue.recordProducer(inst);
                ++cpu->executeStats[tid]->numNop;
            }
            return;
        }
    }

    // Only the first Rdval of STMXCSR can use a tentative snapshot. A
    // retry must restart the macro before any of its store can retire.
    if (inst->isNonSpeculative() && inst->isFirstMicroop() &&
        !inst->isMemRef() && inst->isMxcsrStore() &&
        !cpu->checker &&
        !inst->inHtmTransactionalState() && cpu->inUserMode(tid))
        inst->verifyMxcsr = true;

    if (inst->isAtomic() || inst->isNonSpeculative() ||
        inst->isStoreConditional()) {
        inst->setCanCommit();
        instQueue.insertNonSpec(inst);
        ++iewStats.dispNonSpecInsts;
    } else {
        instQueue.insert(inst);
    }
}

void
IEW::executeInsts()
{
    // Freeze the execution batch before any completion can enqueue work.
    for (auto remaining = instQueue.openExecution(); remaining; --remaining) {
        auto inst = instQueue.getInstToExecute();
        ppExecute->notify(inst);
        if (inst->isSquashed()) {
            inst->setExecuted();
            inst->setCanCommit();
            ++iewStats.executedInstStats.numSquashedInsts;
            continue;
        }
        if (inst->isMemRef()) {
            Fault fault;
            if (inst->isAtomic() || inst->isStore())
                fault = ldstQueue.executeStore(inst);
            else if (inst->isLoad())
                fault = ldstQueue.executeLoad(inst);
            else
                panic("Unexpected memory type");

            if (inst->isTranslationDelayed() && fault == NoFault) {
                ldstQueue.deferTranslation(inst);
                continue;
            }
            if (inst->isLoad() &&
                (inst->isDataPrefetch() || inst->isInstPrefetch())) {
                inst->fault = NoFault;
            } else if (inst->isStore() && !inst->isAtomic() &&
                       (fault != NoFault || !inst->readPredicate() ||
                        !inst->isStoreConditional())) {
                inst->setExecuted();
                instToCommit(inst);
            }
        } else {
            // Preserve a fetch fault and results already evaluated by the FU.
            if (inst->getFault() == NoFault && !inst->wasEvaluatedByResource()) {
                inst->execute();
                if (!inst->readPredicate())
                    inst->forwardOldRegs();
            }
            inst->setExecuted();
            if (inst->completionNotBefore > curTick() &&
                inst->getFault() == NoFault)
                instQueue.wakeDependents(inst);
            instToCommit(inst);
        }
        updateExeInstStats(inst);
        checkMisprediction(inst, true);
        const auto tid = inst->threadNumber;
        if (ldstQueue.violation(tid)) {
            // Recovery compares the violating load with the redirect.
            auto violator = ldstQueue.getMemDepViolator(tid);
            squashDueToMemOrder(violator, tid, inst->isLoad() ?
                RecoveryCause::Snoop : RecoveryCause::MemoryOrdering);
            fetchRedirect[tid] = true;
            ++iewStats.memOrderViolationEvents;
        }
    }
    cpu->activityThisCycle();
}

void
IEW::publishResults(std::size_t &published)
{
    while (published < toCommit->insts.size()) {
        // Callbacks can append completions and reallocate the vector.
        const auto inst = toCommit->insts[published++];
        ++iewStats.instsToCommit[inst->threadNumber];
        ppToCommit->notify(inst);
        if (inst->isSquashed() || !inst->isExecuted() ||
            inst->getFault() != NoFault)
            continue;
        const ThreadID tid = inst->threadNumber;
        const int dependents = instQueue.wakeDependents(inst);
        for (int dest = 0; dest < inst->numDestRegs(); ++dest) {
            const auto reg = inst->renamedDestIdx(dest);
            // Misc-register dependents wake on architectural commit.
            if (reg->is(MiscRegClass) || reg->getNumPinnedWritesToComplete())
                continue;
            DPRINTF(IEW, "Setting Destination Register %i (%s)\n",
                    reg->index(), reg->className());
            scoreboard->setReg(reg);
        }
        if (dependents) {
            ++iewStats.producerInst[tid];
            iewStats.consumerInst[tid] += dependents;
        }
        ++iewStats.writebackCount[tid];
        if (inst->internalLoadValue)
            cpu->completeInternalLoadValue(inst);
        if (auto reg = inst->lastTemporaryOperand())
            cpu->releaseTemporaryEntry(reg);
    }
}

void
IEW::receiveRedirects()
{
    // Withdraw younger producers before delivering due endpoints. The
    // rename inbox is consumed later, including zero-delay arrivals.
    wroteFeedback = false;
    for (ThreadID tid : *activeThreads) {
        fetchRedirect[tid] = false;
        const auto &signal = fromCommit->commitInfo[tid];
        if (!signal.squash)
            continue;
        squash(tid);
        auto &feedback = toRename->iewInfo[tid];
        feedback.redirectObserved = signal.redirectEpoch;
        if (signal.squashAllArch)
            feedback.archSquashCompleted = signal.archSquashEpoch;
        if (dispatchStatus[tid] == Blocked ||
            dispatchStatus[tid] == Unblocking)
            toRename->iewUnblock[tid] = true;
        wroteFeedback = true;
        dispatchStatus[tid] = Squashing;
    }
    instQueue.fuPool()->processFreeUnits();
}

void
IEW::dispatchFromRename()
{
    for (ThreadID tid : *activeThreads)
        dispatch(tid);
    cpu->executionActivityStats.observe();
}

void
IEW::finishCycle()
{
    updateLSQNextCycle = false;

    // Retire feedback is sampled after this edge's grants. A replay or a
    // non-speculative release can first compete at the next selection.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const auto &signal = fromCommit->commitInfo[tid];
        // Retired stores and loads outlive suspension of the issuing thread.
        if (!signal.squash && !signal.robSquashing) {
            if (signal.doneSeqNum) {
                auto through = signal.doneSeqNum;
                ldstQueue.commitStores(through, tid);
                ldstQueue.commitLoads(through, tid);
                instQueue.commit(through, tid);
                updateLSQNextCycle = true;
            }
            if (signal.nonSpecSeqNum) {
                if (signal.strictlyOrdered) {
                    instQueue.replayMemInst(signal.strictlyOrderedLoad);
                    signal.strictlyOrderedLoad->setAtCommit();
                } else {
                    instQueue.scheduleNonSpec(signal.nonSpecSeqNum);
                }
            }
        }
        // Send only the credits actually released. In particular, moving a
        // store to the committed buffer cannot fund a new allocation.
        const auto [loads, stores] = ldstQueue.takeReturns(tid);
        if (loads || stores) {
            auto &feedback = toRename->iewInfo[tid];
            feedback.returnedLQ = loads;
            feedback.returnedSQ = stores;
            wroteFeedback = true;
        }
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
    const auto *prediction = inst->explicitPrediction();
    if (!prediction)
        return;

    // Resolution, comparison and recovery need the same successor.
    // Only a notice that crosses a stage boundary needs its own copy.
    auto next = inst->pcState().as<X86ISA::PCState>();
    inst->staticInst->advancePC(next);
    notifyBranchResolution(inst, next);
    if (!fetchRedirect[tid] ||
        !toCommit->squash[tid] ||
        toCommit->squashedSeqNum[tid] > inst->seqNum) {

        if ((!inst->isLoad() || inst->isExecuted()) && next != *prediction) {
            inst->executionBranchMispredicted =
                next.instAddr() != prediction->instAddr();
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
            squashDueToBranch(inst, tid, next);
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
IEW::notifyBranchResolution(const DynInstPtr &inst, const PCStateBase &next)
{
    if (!inst->isControl() || !inst->isExecuted() || inst->isSquashed() ||
        inst->getFault() != NoFault || inst->branch->sent)
        return;
    auto history = inst->branch->history.lock();
    if (!history || !history->valid || !history->needsResolution) return;
    toCommit->branchResolutions.push_back({
        inst, std::shared_ptr<const PCStateBase>(next.clone()),
        inst->branch->version,
        inst->isUncondCtrl() || inst->pcState().branching()});
    inst->branch->sent = true;
    wroteFeedback = true;
}

} // namespace o3
} // namespace gem5
