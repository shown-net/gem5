/*
 * Copyright 2014 Google, Inc.
 * Copyright (c) 2010-2014, 2017, 2020, 2025 ARM Limited
 * All rights reserved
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
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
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

#include "cpu/o3/commit.hh"

#include <algorithm>
#include <set>
#include <string>
#include <utility>

#include "base/compiler.hh"
#include "base/loader/symtab.hh"
#include "base/logging.hh"
#include "cpu/base.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/exetrace.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/stack_engine.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/o3/stage_link.hh"
#include "debug/Activity.hh"
#include "debug/Commit.hh"
#include "debug/Fetch.hh"
#include "debug/CommitRate.hh"
#include "debug/Drain.hh"
#include "debug/ExecFaulting.hh"
#include "debug/HtmCpu.hh"
#include "params/BaseO3CPU.hh"
#include "sim/faults.hh"
#include "sim/full_system.hh"

namespace gem5
{

namespace o3
{

// clang-format off
std::string Commit::CommitStats::statusStrings[ThreadStatusMax] = {
    "running",
    "idle",
    "robSquashing",
    "trapPending",
    "fetchTrapPending",
    "squashAfterPending",
};

std::string Commit::CommitStats::statusDefinitions[ThreadStatusMax] = {
    "Number of cycles commit is running",
    "Number of cycles commit is idle",
    "Number of cycles commit is squashing the ROB",
    "Number of cycles commit is processing a trap",
    "Number of cycles commit is processing a fetch trap",
    "Number of cycles commit is squashing instructions after a pending "
    "squash",
};
// clang-format on

void
Commit::clearRedirect(ThreadID tid)
{
    trapDue[tid] = MaxTick;
    redirect[tid].clear();
    squashAfterInst[tid] = nullptr;
}

Commit::Commit(CPU *_cpu, const BaseO3CPUParams &params)
    : commitPolicy(params.smtCommitPolicy),
      cpu(_cpu),
      iewToCommitDelay(params.iewToCommitDelay),
      commitToIEWDelay(params.commitToIEWDelay),
      renameToROBDelay(params.renameToROBDelay),
      fetchToCommitDelay(params.commitToFetchDelay),
      renameWidth(params.renameWidth),
      commitWidth(params.commitWidth),
      fullFenceServiceCycles(params.fullFenceServiceCycles),
      lfenceServiceCycles(params.lfenceServiceCycles),
      orderedTimestampServiceCycles(params.orderedTimestampServiceCycles),
      numThreads(params.numThreads),
      drainPending(false),
      drainImminent(false),
      trapLatency(params.trapLatency),
      canHandleInterrupts(true),
      avoidQuiesceLiveLock(false),
      stats(_cpu, this)
{
    if (commitWidth > MaxWidth)
        fatal("commitWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             commitWidth, static_cast<int>(MaxWidth));

    _status = Active;
    _nextStatus = Inactive;

    if (commitPolicy == CommitPolicy::RoundRobin) {
        //Set-Up Priority List
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            priority_list.push_back(tid);
        }
    }

    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        commitStatus[tid] = Idle;
        changedROBNumEntries[tid] = false;
        trapDue[tid] = MaxTick;
        pc[tid].reset(params.isa[0]->newPCState());
        youngestSeqNum[tid] = 0;
        lastCommitedSeqNum[tid] = 0;
        committedStores[tid] = false;
        checkEmptyROB[tid] = false;
        renameMap[tid] = nullptr;
        htmStarts[tid] = 0;
        htmStops[tid] = 0;
    }
    interrupt = NoFault;
}

std::string Commit::name() const { return cpu->name() + ".commit"; }

CommittedInstTypeView::CommittedInstTypeView(
        statistics::Group *parent, const char *name,
        const statistics::units::Base *unit, const char *desc)
    : DataWrapVec2d(parent, name, unit, desc)
{}

CommittedInstTypeView::~CommittedInstTypeView()
{
    if (cpu) {
        for (unsigned tid = 0; tid < x; ++tid)
            cpu->commitStats[tid]->committedInstType.setResetObserver(
                nullptr, nullptr, 0);
    }
}

CommittedInstTypeView &
CommittedInstTypeView::init(CPU *owner, unsigned threads, unsigned classes)
{
    fatal_if(check() || !owner || !threads || !classes,
             "Invalid committed instruction type view");
    cpu = owner;
    x = threads;
    y = classes;
    offsets.assign(x * y, 0);
    for (unsigned tid = 0; tid < x; ++tid)
        cpu->commitStats[tid]->committedInstType.setResetObserver(
            &CommittedInstTypeView::sourceReset, this, tid);
    info()->x = x;
    info()->y = y;
    setInit();
    return *this;
}

bool
CommittedInstTypeView::zero() const
{
    statistics::VCounter values;
    cpu->commitStats[0]->committedInstType.value(values);
    return values[0] + offsets[0] == 0;
}

statistics::Result
CommittedInstTypeView::total() const
{
    statistics::Result sum = 0;
    statistics::VCounter row;
    for (unsigned tid = 0; tid < x; ++tid) {
        cpu->commitStats[tid]->committedInstType.value(row);
        for (unsigned op = 0; op < y; ++op)
            sum += row[op] + offsets[tid * y + op];
    }
    return sum;
}

void
CommittedInstTypeView::prepare()
{
    auto &values = info()->cvec;
    values.resize(x * y);
    statistics::VCounter row;
    for (unsigned tid = 0; tid < x; ++tid) {
        cpu->commitStats[tid]->committedInstType.value(row);
        for (unsigned op = 0; op < y; ++op)
            values[tid * y + op] = row[op] + offsets[tid * y + op];
    }
}

void
CommittedInstTypeView::reset()
{
    statistics::VCounter row;
    for (unsigned tid = 0; tid < x; ++tid) {
        cpu->commitStats[tid]->committedInstType.value(row);
        for (unsigned op = 0; op < y; ++op)
            offsets[tid * y + op] = -row[op];
    }
}

void
CommittedInstTypeView::sourceReset(void *context, unsigned thread_id)
{
    auto &view = *static_cast<CommittedInstTypeView *>(context);
    statistics::VCounter row;
    view.cpu->commitStats[thread_id]->committedInstType.value(row);
    for (unsigned op = 0; op < view.y; ++op)
        view.offsets[thread_id * view.y + op] += row[op];
}

void
Commit::regProbePoints()
{
    ppPreCommit = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "PreCommit");
    ppCommit = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Commit");
    ppCommitMiscRegsApplied = new ProbePointArg<DynInstPtr>(
        cpu->getProbeManager(), "CommitMiscRegsApplied");
    ppCommitPCAdvanced = new ProbePointArg<DynInstPtr>(cpu->getProbeManager(), "CommitPCAdvanced");
    ppCommitStall = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "CommitStall");
    ppSquash = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Squash");
    ppKernelEntry = new ProbePointArg<KernelEntryEvent>(
            cpu->getProbeManager(), "KernelEntry");
}

Commit::CommitStats::CommitStats(CPU *cpu, Commit *commit)
    : statistics::Group(cpu, "commit"),
      ADD_STAT(status, statistics::units::Cycle::get(),
               "Commit status cycles"),
      ADD_STAT(commitSquashedInsts, statistics::units::Count::get(),
               "The number of squashed insts skipped by commit"),
      ADD_STAT(commitNonSpecStalls, statistics::units::Count::get(),
               "The number of times commit has been forced to stall to "
               "communicate backwards"),
      ADD_STAT(lockedBarrierCompletions, statistics::units::Count::get(),
               "Internal locked barriers released at in-order store drain"),
      ADD_STAT(userFaultStoreWaitCycles, statistics::units::Cycle::get(),
               "Commit waits for older stores with a user fault at ROB head"),
      ADD_STAT(userFaultsDelivered, statistics::units::Count::get(),
               "Architectural faults delivered from user execution"),
      ADD_STAT(branchMispredicts, statistics::units::Count::get(),
               "The number of times a branch was mispredicted"),
      ADD_STAT(numCommittedDist, statistics::units::Count::get(),
               "Number of insts commited each cycle"),
      ADD_STAT(amos, statistics::units::Count::get(),
               "Number of atomic instructions committed"),
      ADD_STAT(membars, statistics::units::Count::get(),
               "Number of memory barriers committed"),
      ADD_STAT(committedInstType, statistics::units::Count::get(),
               "Class of committed instruction"),
      ADD_STAT(commitEligibleSamples, statistics::units::Cycle::get(),
               "number cycles where commit BW limit reached")
{
    using namespace statistics;

    status.init(ThreadStatusMax).flags(statistics::pdf | statistics::nozero);
    for (int i = 0; i < ThreadStatusMax; ++i) {
        status.subname(i, statusStrings[i]);
        status.subdesc(i, statusDefinitions[i]);
    }
    commitSquashedInsts.prereq(commitSquashedInsts);
    commitNonSpecStalls.prereq(commitNonSpecStalls);
    branchMispredicts.prereq(branchMispredicts);

    numCommittedDist
        .init(0,commit->commitWidth,1)
        .flags(statistics::pdf);

    amos
        .init(cpu->numThreads)
        .flags(total);

    membars
        .init(cpu->numThreads)
        .flags(total);

    committedInstType
        .init(cpu, commit->numThreads, enums::Num_OpClass)
        .flags(total | pdf | dist);

    committedInstType.ysubnames(enums::OpClassStrings);
}

void
Commit::setThreads(std::vector<ThreadState *> &threads)
{
    thread = threads;
}

void
Commit::setFeedback(StageLink<TimeStruct> *tb_ptr)
{
    feedback = tb_ptr;

    // Setup wire to send information back to IEW.
    feedback->bind(toIEW);

    // Setup wire to read data from IEW (for the ROB).
    feedback->bind(robInfoFromIEW, iewToCommitDelay);
    feedback->bind(fromBAC, 1);
}

void
Commit::setFetchQueue(StageLink<FetchStruct> *fq_ptr)
{
    fetchQueue = fq_ptr;

    // Setup wire to get instructions from rename (for the ROB).
    fetchQueue->bind(fromFetch, fetchToCommitDelay);
}

void
Commit::setRenameQueue(StageLink<RenameStruct> *rq_ptr)
{
    renameQueue = rq_ptr;

    // Setup wire to get instructions from rename (for the ROB).
    renameQueue->bind(fromRename, renameToROBDelay);
}

void
Commit::setIEWQueue(StageLink<IEWStruct> *iq_ptr)
{
    iewQueue = iq_ptr;

    // Setup wire to get instructions from IEW.
    iewQueue->bind(fromIEW, iewToCommitDelay);
    iewQueue->bind(fromIEWResolution, 1);
}

void
Commit::setIEWStage(IEW *iew_stage)
{
    iewStage = iew_stage;
}

void
Commit::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
Commit::setRenameMap(UnifiedRenameMap::PerThreadUnifiedRenameMap& rm_ptr)
{
    for (ThreadID tid = 0; tid < numThreads; tid++)
        renameMap[tid] = &rm_ptr[tid];
}

void Commit::setROB(ROB *rob_ptr) { rob = rob_ptr; }

void
Commit::startupStage()
{
    rob->setActiveThreads(activeThreads);
    rob->resetEntries();

    // Broadcast the number of free entries.
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        toIEW->commitInfo[tid].usedROB = true;
        toIEW->commitInfo[tid].freeROBEntries = rob->numFreeEntries(tid);
        toIEW->commitInfo[tid].emptyROB = true;
    }

    // Commit must broadcast the number of free entries it has at the
    // start of the simulation, so it starts as active.
    cpu->activateStage(CPU::CommitIdx);

    cpu->activityThisCycle();
}

void
Commit::clearStates(ThreadID tid)
{
    if (auto reg = std::exchange(committedTemporary[tid], nullptr))
        cpu->releaseTemporaryEntry(reg);
    lateCorrections[tid].clear();
    commitStatus[tid] = Idle;
    changedROBNumEntries[tid] = false;
    checkEmptyROB[tid] = false;
    clearRedirect(tid);
    thread[tid]->trapPending = false;
    thread[tid]->noSquashFromTC = false;
    committedStores[tid] = false;
    pc[tid].reset(cpu->tcBase(tid)->getIsaPtr()->newPCState());
    lastCommitedSeqNum[tid] = 0;

    // Clear out any of this thread's instructions being sent to prior stages.
    cpu->feedback.visit([tid](TimeStruct &signals) {
        signals.commitInfo[tid] = {};
    });
}

void Commit::drain() { drainPending = true; }

void
Commit::drainResume()
{
    drainPending = false;
    drainImminent = false;
}

void
Commit::drainSanityCheck() const
{
    assert(isDrained());
    rob->drainSanityCheck();

    // hardware transactional memory
    // cannot drain partially through a transaction
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (executingHtmTransaction(tid)) {
            panic("cannot drain partially through a HTM transaction");
        }
    }
}

bool
Commit::isDrained() const
{
    /* Make sure no one is executing microcode. There are two reasons
     * for this:
     * - Hardware virtualized CPUs can't switch into the middle of a
     *   microcode sequence.
     * - The current fetch implementation will most likely get very
     *   confused if it tries to start fetching an instruction that
     *   is executing in the middle of a ucode sequence that changes
     *   address mappings. This can happen on for example x86.
     */
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (redirect[tid].pending() || !lateCorrections[tid].empty() ||
            commitStatus[tid] == SquashAfterPending)
            return false;
        if (pc[tid]->microPC() != 0)
            return false;
    }

    /* Make sure that all instructions have finished committing before
     * declaring the system as drained. We want the pipeline to be
     * completely empty when we declare the CPU to be drained. This
     * makes debugging easier since CPU handover and restoring from a
     * checkpoint with a different CPU should have the same timing.
     */
    return rob->isEmpty() &&
        interrupt == NoFault;
}

bool
Commit::waitingForLoad() const
{
    if (rob->isEmpty(0) || !rob->isDoneSquashing(0) ||
        (commitStatus[0] != Running && commitStatus[0] != Idle) ||
        redirect[0].pending() || !lateCorrections[0].empty() || interrupt)
        return false;
    const auto &head = rob->readHeadInst(0);
    return head->isLoad() && !head->isSquashed() && !head->readyToCommit() &&
        head->getFault() == NoFault && head->savedRequest &&
        head->savedRequest->isSent() && !head->savedRequest->isComplete();
}

void
Commit::takeOverFrom()
{
    _status = Active;
    _nextStatus = Inactive;
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        commitStatus[tid] = Idle;
        changedROBNumEntries[tid] = false;
        clearRedirect(tid);
        lateCorrections[tid].clear();
    }
    rob->takeOverFrom();
}

void
Commit::deactivateThread(ThreadID tid)
{
    auto thread_it = std::find(
            priority_list.begin(), priority_list.end(), tid);

    if (thread_it != priority_list.end()) {
        priority_list.erase(thread_it);
    }
}

bool
Commit::executingHtmTransaction(ThreadID tid) const
{
    if (tid == InvalidThreadID)
        return false;
    else
        return (htmStarts[tid] > htmStops[tid]);
}

void
Commit::resetHtmStartsStops(ThreadID tid)
{
    if (tid != InvalidThreadID)
    {
        htmStarts[tid] = 0;
        htmStops[tid] = 0;
    }
}


void
Commit::updateStatus()
{
    // reset ROB changed variable
    for (ThreadID tid : *activeThreads) {
        changedROBNumEntries[tid] = false;

        // Also check if any of the threads has a trap pending
        if (commitStatus[tid] == TrapPending ||
            commitStatus[tid] == FetchTrapPending) {
            _nextStatus = Active;
        }
    }

    if (_nextStatus == Inactive && _status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");
        cpu->deactivateStage(CPU::CommitIdx);
    } else if (_nextStatus == Active && _status == Inactive) {
        DPRINTF(Activity, "Activating stage.\n");
        cpu->activateStage(CPU::CommitIdx);
    }

    _status = _nextStatus;
}

bool
Commit::changedROBEntries()
{
    for (ThreadID tid : *activeThreads) {
        if (changedROBNumEntries[tid]) {
            return true;
        }
    }

    return false;
}

size_t
Commit::numROBFreeEntries(ThreadID tid)
{
    return rob->numFreeEntries(tid);
}

void
Commit::generateTrapEvent(ThreadID tid, Fault inst_fault)
{
    DPRINTF(Commit, "Generating trap event for [tid:%i]\n", tid);

    Cycles latency = std::dynamic_pointer_cast<SyscallRetryFault>(inst_fault) ?
                     cpu->syscallRetryLatency : trapLatency;

    // hardware transactional memory
    if (inst_fault != nullptr &&
        std::dynamic_pointer_cast<GenericHtmFailureFault>(inst_fault)) {
        // TODO
        // latency = default abort/restore latency
        // could also do some kind of exponential back off if desired
    }

    redirect[tid].arm();
    trapDue[tid] = cpu->clockEdge(latency);
    thread[tid]->trapPending = true;
    toIEW->commitInfo[tid].trapPending = true;
}

void
Commit::generateTCEvent(ThreadID tid)
{
    DPRINTF(Commit, "Generating TC squash event for [tid:%i]\n", tid);

    redirect[tid].writeContext();
    cpu->wakePipeline();
}

void
Commit::squashAll(ThreadID tid)
{
    if (pc[tid]->microPC() == 0) {
        if (auto reg = std::exchange(committedTemporary[tid], nullptr))
            cpu->releaseTemporaryEntry(reg);
    }

    cpu->discardMemoryRetirement(tid);
    cpu->discardBranchRetirement(tid);
    cpu->discardRetirement(tid);
    // If we want to include the squashing instruction in the squash,
    // then use one older sequence number.
    // Hopefully this doesn't mess things up.  Basically I want to squash
    // all instructions of this thread.
    InstSeqNum squashed_inst = rob->isEmpty(tid) ?
        lastCommitedSeqNum[tid] : rob->readHeadInst(tid)->seqNum - 1;

    if (tid == 0) cpu->tmaStats.squashAfter(squashed_inst, false);

    // All younger instructions will be squashed. Set the sequence
    // number as the youngest instruction in the ROB (0 in this case.
    // Hopefully nothing breaks.)
    youngestSeqNum[tid] = lastCommitedSeqNum[tid];

    rob->squash(squashed_inst, tid);
    if (cpu->frontend)
        revokeRenameAfter(tid, squashed_inst);
    changedROBNumEntries[tid] = true;

    // Send back the sequence number of the squashed instruction.
    toIEW->commitInfo[tid].doneSeqNum = squashed_inst;

    // Send back the squash signal to tell stages that they should
    // squash.
    toIEW->commitInfo[tid].squash = true;
    toIEW->commitInfo[tid].squashAllArch = true;
    toIEW->commitInfo[tid].archSquashEpoch = ++cpu->segmentSquashEpoch[tid];
    toIEW->commitInfo[tid].archRetiredThrough = lastCommitedSeqNum[tid];

    // Send back the rob squashing signal so other stages know that
    // the ROB is in the process of squashing.
    toIEW->commitInfo[tid].robSquashing = true;

    toIEW->commitInfo[tid].mispredictInst = NULL;
    toIEW->commitInfo[tid].squashInst = NULL;

    set(toIEW->commitInfo[tid].pc, pc[tid]);
}

void
Commit::squashFromTrap(ThreadID tid)
{
    squashAll(tid);

    DPRINTF(Commit, "Squashing from trap, restarting at PC %s\n", *pc[tid]);

    thread[tid]->trapPending = false;
    thread[tid]->noSquashFromTC = false;
    toIEW->commitInfo[tid].trapPending = false;


    commitStatus[tid] = ROBSquashing;
    cpu->activityThisCycle();
}

void
Commit::squashFromTC(ThreadID tid)
{
    squashAll(tid);

    DPRINTF(Commit, "Squashing from TC, restarting at PC %s\n", *pc[tid]);

    thread[tid]->noSquashFromTC = false;
    assert(!thread[tid]->trapPending);

    commitStatus[tid] = ROBSquashing;
    cpu->activityThisCycle();

    // A context edit supersedes any pending squash-after instruction.
    squashAfterInst[tid] = nullptr;
}

void
Commit::squashFromSquashAfter(ThreadID tid)
{
    DPRINTF(Commit, "Squashing after squash after request, "
            "restarting at PC %s\n", *pc[tid]);

    squashAll(tid);
    // Make sure to inform the fetch stage of which instruction caused
    // the squash. It'll try to re-fetch an instruction executing in
    // microcode unless this is set.
    toIEW->commitInfo[tid].squashInst = squashAfterInst[tid];
    squashAfterInst[tid] = NULL;

    commitStatus[tid] = ROBSquashing;
    cpu->activityThisCycle();
}

void
Commit::squashAfter(ThreadID tid, const DynInstPtr &head_inst)
{
    DPRINTF(Commit, "Executing squash after for [tid:%i] inst [sn:%llu]\n",
            tid, head_inst->seqNum);

    assert(!squashAfterInst[tid] || squashAfterInst[tid] == head_inst);
    commitStatus[tid] = SquashAfterPending;
    squashAfterInst[tid] = head_inst;
}

void
Commit::tick()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (trapDue[tid] <= curTick()) {
            trapDue[tid] = MaxTick;
            redirect[tid].expire();
        }
    }
    wroteFeedback = false;
    _nextStatus = Inactive;

    if (activeThreads->empty()) {
        // A context can quiesce while older execution completions are still
        // in the IEW-to-commit transport. The inbox expires even on
        // this tick; retain their ready state before it advances, without
        // retiring work from an inactive thread.
        markCompletedInsts();
        return;
    }

    // Check if any of the threads are done squashing.  Change the
    // status if they are done.
    for (ThreadID tid : *activeThreads) {
        // Clear the bit saying if the thread has committed stores
        // this cycle.
        committedStores[tid] = false;

        if (commitStatus[tid] == ROBSquashing) {

            if (rob->isDoneSquashing(tid)) {
                commitStatus[tid] = Running;
            } else {
                DPRINTF(Commit,"[tid:%i] Still Squashing, cannot commit any"
                        " insts this cycle.\n", tid);
                rob->doSquash(tid);
                toIEW->commitInfo[tid].robSquashing = true;
                wroteFeedback = true;
            }
        }
    }

    commit();
    for (ThreadID tid : *activeThreads) {
        auto &signal = toIEW->commitInfo[tid];
        if (signal.squash)
            signal.redirectEpoch = ++redirectEpoch;
    }

    markCompletedInsts();

    for (ThreadID tid : *activeThreads) {
        if (!rob->isEmpty(tid) && rob->readHeadInst(tid)->readyToCommit()) {
            // The ROB has more instructions it can commit. Its next status
            // will be active.
            _nextStatus = Active;

            [[maybe_unused]] const DynInstPtr &inst = rob->readHeadInst(tid);

            DPRINTF(Commit,"[tid:%i] Instruction [sn:%llu] PC %s is head of"
                    " ROB and ready to commit\n",
                    tid, inst->seqNum, inst->pcState());

        } else if (!rob->isEmpty(tid)) {
            const DynInstPtr &inst = rob->readHeadInst(tid);

            ppCommitStall->notify(inst);

            DPRINTF(Commit,"[tid:%i] Can't commit, Instruction [sn:%llu] PC "
                    "%s is head of ROB and not ready\n",
                    tid, inst->seqNum, inst->pcState());
        }

        DPRINTF(Commit, "[tid:%i] ROB has %d insts & %d free entries.\n",
                tid, rob->countInsts(tid), rob->numFreeEntries(tid));
    }


    if (wroteFeedback) {
        DPRINTF(Activity, "Activity This Cycle.\n");
        cpu->activityThisCycle();
    }

    updateStatus();
}

void
Commit::handleInterrupt()
{
    // Verify that we still have an interrupt to handle
    if (!cpu->checkInterrupts(0)) {
        DPRINTF(Commit, "Pending interrupt is cleared by requestor before "
                "it got handled. Restart fetching from the orig path.\n");
        toIEW->commitInfo[0].clearInterrupt = true;
        interrupt = NoFault;
        avoidQuiesceLiveLock = true;
        return;
    }

    // Wait until all in flight instructions are finished before enterring
    // the interrupt.
    if (canHandleInterrupts && cpu->instListEmpty()) {
        // Squash or record that I need to squash this cycle if
        // an interrupt needed to be handled.
        DPRINTF(Commit, "Interrupt detected.\n");

        // Clear the interrupt now that it's going to be handled
        toIEW->commitInfo[0].clearInterrupt = true;

        assert(!thread[0]->noSquashFromTC);
        thread[0]->noSquashFromTC = true;

        if (cpu->checker) {
            cpu->checker->handlePendingInt();
        }

        // Re-read the interrupt at the acceptance point. Besides avoiding a
        // stale local copy, this gives probes the exact event that is about
        // to enter privileged execution.
        Fault accepted_interrupt = cpu->getInterrupts();
        ppKernelEntry->notify(KernelEntryEvent{
            uint32_t(cpu->cpuId()), 0, accepted_interrupt,
            KernelEntrySource::ExternalInterrupt, curTick(),
            cpu->clockPeriod(), cpu->inUserMode(0)});
        auto* arch_observer=cpu->archObservers[0];
        const auto arch_facts=arch_observer&&arch_observer->accepting()?accepted_interrupt->functionalBoundaryFacts(cpu->tcBase(0)):functional_arch::AcceptedFacts{};
        auto arch_scope=arch_observer?arch_observer->beginAccepted(accepted_interrupt.get(),arch_facts,{}):functional_arch::AcceptedInvocationScope{};
        cpu->processInterrupts(accepted_interrupt);
        arch_scope.seal();

        thread[0]->noSquashFromTC = false;

        commitStatus[0] = TrapPending;

        interrupt = NoFault;

        // Generate trap squash event.
        generateTrapEvent(0, interrupt);

        avoidQuiesceLiveLock = false;
    } else {
        DPRINTF(Commit, "Interrupt pending: instruction is %sin "
                "flight, ROB is %sempty\n",
                canHandleInterrupts ? "not " : "",
                cpu->instListEmpty() ? "" : "not " );
    }
}

void
Commit::propagateInterrupt()
{
    // Don't propagate intterupts if we are currently handling a trap or
    // in draining and the last observable instruction has been committed.
    if (redirect[0].pending() || interrupt || drainImminent)
        return;

    // Process interrupts if interrupts are enabled, not in PAL
    // mode, and no other traps or external squashes are currently
    // pending.
    // @todo: Allow other threads to handle interrupts.

    // Get any interrupt that happened
    interrupt = cpu->getInterrupts();

    // Tell fetch that there is an interrupt pending.  This
    // will make fetch wait until it sees a non PAL-mode PC,
    // at which point it stops fetching instructions.
    if (interrupt != NoFault)
        toIEW->commitInfo[0].interruptPending = true;
}

void
Commit::commit()
{
    if (FullSystem) {
        // Check if we have a interrupt and get read to handle it
        if (cpu->checkInterrupts(0))
            propagateInterrupt();
    }

    ////////////////////////////////////
    // Check for any possible squashes, handle them first
    ////////////////////////////////////

    int num_squashing_threads = 0;
    for (ThreadID tid : *activeThreads) {
        stats.status[commitStatus[tid]]++;
        const auto redirect_cause = redirect[tid].consume();
        const bool architectureSquash =
            redirect_cause != CommitRedirect::Cause::None ||
            commitStatus[tid] == SquashAfterPending;
        if (redirect_cause == CommitRedirect::Cause::Trap) {
            squashFromTrap(tid);

            // The exit syscall's trap has now reached the commit boundary.
            if (cpu->isThreadExiting(tid))
                cpu->scheduleThreadExitEvent(tid);
        } else if (redirect_cause == CommitRedirect::Cause::Context) {
            assert(commitStatus[tid] != TrapPending);
            squashFromTC(tid);
        } else if (commitStatus[tid] == SquashAfterPending) {
            // A squash from the previous cycle of the commit stage (i.e.,
            // commitInsts() called squashAfter) is pending. Squash the
            // thread now.
            squashFromSquashAfter(tid);
        }

        const auto &bac = fromBAC->bacInfo[tid];
        auto &pending = lateCorrections[tid];
        if (bac.correctionInst && bac.correctionTarget) {
            LateCorrection correction{bac.correctionInst,
                std::unique_ptr<PCStateBase>(bac.correctionTarget->clone()),
                bac.correctionVersion};
            auto position = std::upper_bound(pending.begin(), pending.end(), correction,
                [](const LateCorrection &a, const LateCorrection &b) {
                    return a.inst->seqNum < b.inst->seqNum;
                });
            pending.insert(position, std::move(correction));
        }
        while (!pending.empty()) {
            auto history = pending.front().inst->predictionTransaction.lock();
            if (!pending.front().inst->isSquashed() && !pending.front().inst->staleCode &&
                history && history->valid &&
                history->predictionVersion == pending.front().version)
                break;
            toIEW->commitInfo[tid].releaseLateSequences.push_back(pending.front().inst->seqNum);
            pending.pop_front();
        }
        if (architectureSquash) pending.clear();
        if (!pending.empty()) wroteFeedback = true;

        bool recovery = fromIEW->squash[tid];
        InstSeqNum recoverySeq = fromIEW->squashedSeqNum[tid];
        DynInstPtr recoveryInst = fromIEW->mispredictInst[tid];
        const PCStateBase *recoveryTarget = fromIEW->pc[tid].get();
        bool recoveryTaken = fromIEW->branchTaken[tid];
        bool includeRecovery = fromIEW->includeSquashInst[tid];
        RecoveryCause recoveryCause = fromIEW->recoveryCause[tid];
        bool predictionCorrection = false;
        uint64_t correctionVersion = 0;

        for (const auto &resolution : fromIEWResolution->branchResolutions) {
            const auto &inst = resolution.instruction;
            if (!inst || inst->threadNumber != tid || inst->isSquashed()) continue;
            inst->commitResolutionObserved = true;
            inst->commitResolutionTaken = resolution.taken;
            inst->commitResolutionVersion = resolution.predictionVersion;
            set(inst->commitResolutionTarget, *resolution.target);
        }

        // IEW may have compared an older visible prediction. If that old
        // comparison reported a miss but the now-visible prediction equals
        // the actual target, its squash is superseded.
        if (recovery && recoveryInst && recoveryInst->commitResolutionObserved &&
            recoveryInst->commitResolutionVersion != recoveryInst->predictionVersion &&
            *recoveryInst->commitResolutionTarget == recoveryInst->readPredTarg() &&
            recoveryInst->commitResolutionTaken == recoveryInst->readPredTaken())
            recovery = false;

        if (!pending.empty() && rob->findInst(tid, pending.front().inst->seqNum) &&
            (!recovery || pending.front().inst->seqNum < recoverySeq)) {
            auto &candidate = pending.front();
            recovery = true;
            recoverySeq = candidate.inst->seqNum;
            recoveryInst = candidate.inst;
            recoveryTarget = candidate.target.get();
            recoveryTaken = true;
            includeRecovery = false;
            recoveryCause = RecoveryCause::FrontendBranch;
            predictionCorrection = true;
            correctionVersion = candidate.version;
            if (candidate.inst->commitResolutionObserved) {
                recoveryTarget = candidate.inst->commitResolutionTarget.get();
                recoveryTaken = candidate.inst->commitResolutionTaken;
                recoveryCause = RecoveryCause::Branch;
                predictionCorrection = false;
            }
        }
        // Real resolution for the same branch wins over its late prediction.
        // A later notice can also reveal that IEW executed the older version.
        for (const auto &resolution : fromIEWResolution->branchResolutions) {
            const auto &inst = resolution.instruction;
            if (!inst || inst->threadNumber != tid || inst->isSquashed()) continue;
            const bool sameCorrection = predictionCorrection && inst->seqNum == recoverySeq;
            auto history = inst->predictionTransaction.lock();
            const bool noTargetMismatch = history && history->valid &&
                history->noTargetTaken &&
                (*resolution.target != inst->readPredTarg() ||
                 resolution.taken != inst->readPredTaken());
            const bool changedSinceExecution =
                resolution.predictionVersion != inst->predictionVersion &&
                (*resolution.target != inst->readPredTarg() ||
                 resolution.taken != inst->readPredTaken());
            if (!sameCorrection && !changedSinceExecution && !noTargetMismatch) continue;
            if (recovery && recoverySeq < inst->seqNum) continue;
            recovery = true;
            recoverySeq = inst->seqNum;
            recoveryInst = inst;
            recoveryTarget = resolution.target.get();
            recoveryTaken = resolution.taken;
            includeRecovery = false;
            recoveryCause = RecoveryCause::Branch;
            predictionCorrection = false;
        }

        // Squashed sequence number must be older than youngest valid
        // instruction in the ROB. This prevents squashes from younger
        // instructions overriding squashes from older instructions.
        if (recovery && recoveryTarget && !architectureSquash &&
            commitStatus[tid] != TrapPending &&
            recoverySeq <= youngestSeqNum[tid]) {

            if (recoveryInst) {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to branch mispred "
                    "PC:%#x [sn:%llu]\n",
                    tid,
                    recoveryInst->pcState().instAddr(), recoverySeq);
            } else {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to order violation [sn:%llu]\n",
                    tid, recoverySeq);
            }

            DPRINTF(Commit, "[tid:%i] Redirecting to PC %#x\n",
                    tid, *recoveryTarget);

            commitStatus[tid] = ROBSquashing;

            // If we want to include the squashing instruction in the squash,
            // then use one older sequence number.
            const InstSeqNum cause_seq = recoverySeq;
            DynInstPtr oracle_cause_inst = recoveryInst;
            if (!oracle_cause_inst) {
                oracle_cause_inst = rob->findInst(tid, cause_seq);
            }
            InstSeqNum squashed_inst = cause_seq;
            std::unique_ptr<PCStateBase> redirect_pc(recoveryTarget->clone());

            if (includeRecovery) {
                squashed_inst--;
                auto preceding = rob->findInst(tid, squashed_inst);
                if (preceding && preceding->stackSync) --squashed_inst;
            }

            if (oracle_cause_inst && oracle_cause_inst->allocationGroup &&
                (includeRecovery ||
                 squashed_inst < oracle_cause_inst->allocationGroup->end)) {
                // Recovery cannot preserve half of a shared allocation unit.
                // Re-fetch the architectural instruction from its first op.
                const auto group = oracle_cause_inst->allocationGroup;
                if (recoveryInst && recoveryInst->isControl()) {
                    auto &info = toIEW->commitInfo[tid];
                    info.replayBranch = true;
                    info.replayBranchPC = oracle_cause_inst->pcState().instAddr();
                    info.replayBranchTaken = recoveryTaken ||
                        oracle_cause_inst->isUncondCtrl();
                    set(info.replayBranchTarget, *recoveryTarget);
                }
                auto leader = rob->findInst(tid, group->leader);
                squashed_inst = group->leader - 1;
                auto preceding = rob->findInst(tid, squashed_inst);
                if (preceding && preceding->stackSync) --squashed_inst;
                redirect_pc->set(leader ? leader->pcState().instAddr() :
                                         oracle_cause_inst->pcState().instAddr());
            }

            auto resolvedHistory = recoveryInst ?
                recoveryInst->predictionTransaction.lock() :
                branch_prediction::BPredUnit::HistoryHandle{}.lock();
            const bool lateActualCorrection = !predictionCorrection && recoveryInst &&
                recoveryInst->commitResolutionObserved && resolvedHistory &&
                resolvedHistory->predictionVersion != recoveryInst->commitResolutionVersion;
            const auto cause = (predictionCorrection ||
                (lateActualCorrection && !recoveryInst->executionBranchMispredicted)) ?
                RecoveryCause::FrontendBranch :
                recoveryInst ? RecoveryCause::Branch : recoveryCause;
            const bool confirmed_branch_mispredict = recoveryInst &&
                cause == RecoveryCause::Branch &&
                recoveryInst->executionBranchMispredicted;
            cpu->recoveryStats.accept(tid, cause_seq, cause,
                                      confirmed_branch_mispredict);
            const bool known_speculation = confirmed_branch_mispredict ||
                (cause != RecoveryCause::Branch &&
                 cause != RecoveryCause::FrontendBranch &&
                 cause != RecoveryCause::UnknownBranch &&
                 cause != RecoveryCause::Microcode &&
                 cause != RecoveryCause::None);
            if (tid == 0) cpu->tmaStats.squashAfter(
                squashed_inst, known_speculation, confirmed_branch_mispredict,
                !known_speculation);

            // All younger instructions will be squashed. Set the sequence
            // number as the youngest instruction in the ROB.
            youngestSeqNum[tid] = squashed_inst;

            rob->squash(squashed_inst, tid);
            if (cpu->frontend)
                revokeRenameAfter(tid, squashed_inst);
            changedROBNumEntries[tid] = true;

            toIEW->commitInfo[tid].doneSeqNum = squashed_inst;

            toIEW->commitInfo[tid].squash = true;

            // Send back the rob squashing signal so other stages know that
            // the ROB is in the process of squashing.
            toIEW->commitInfo[tid].robSquashing = true;

            toIEW->commitInfo[tid].mispredictInst = recoveryInst;
            toIEW->commitInfo[tid].branchTaken = recoveryTaken;
            toIEW->commitInfo[tid].predictionCorrection = predictionCorrection;
            toIEW->commitInfo[tid].lateActualCorrection = lateActualCorrection;
            toIEW->commitInfo[tid].squashInst =
                                    rob->findInst(tid, squashed_inst);
            if (toIEW->commitInfo[tid].mispredictInst) {
                if (toIEW->commitInfo[tid].mispredictInst->isUncondCtrl()) {
                     toIEW->commitInfo[tid].branchTaken = true;
                }
                if (!predictionCorrection &&
                    (!toIEW->commitInfo[tid].lateActualCorrection ||
                     recoveryInst->executionBranchMispredicted))
                    ++stats.branchMispredicts;
            }

            if (predictionCorrection && recoveryInst &&
                squashed_inst >= recoveryInst->seqNum) {
                recoveryInst->setPredTarg(*recoveryTarget);
                recoveryInst->setPredTaken(recoveryTaken);
                recoveryInst->predictionVersion = correctionVersion;
            }
            if (!pending.empty() && pending.front().inst->seqNum == cause_seq)
                pending.pop_front();

            set(toIEW->commitInfo[tid].pc, *redirect_pc);
        }

        if (commitStatus[tid] == ROBSquashing) {
            num_squashing_threads++;
        }
    }

    // If commit is currently squashing, then it will have activity for the
    // next cycle. Set its next status as active.
    if (num_squashing_threads) {
        _nextStatus = Active;
    }

    // Rename may restart after restoring its mappings while the ROB continues
    // visiting invalid old-path records. Receive every bounded message here;
    // otherwise it expires in the stage link and leaks its reservations.
    getInsts();

    if (num_squashing_threads != numThreads) {
        // Try to commit any instructions.
        commitInsts();
    }

    //Check for any activity
    for (ThreadID tid : *activeThreads) {
        if (changedROBNumEntries[tid]) {
            toIEW->commitInfo[tid].usedROB = true;
            toIEW->commitInfo[tid].freeROBEntries = rob->numFreeEntries(tid);

            wroteFeedback = true;
            changedROBNumEntries[tid] = false;
            if (rob->isEmpty(tid))
                checkEmptyROB[tid] = true;
        }

        // ROB is only considered "empty" for previous stages if: a)
        // ROB is empty, b) there are no outstanding stores, c) IEW
        // stage has received any information regarding stores that
        // committed.
        // c) is checked by making sure to not consider the ROB empty
        // on the same cycle as when stores have been committed.
        // @todo: Make this handle multi-cycle communication between
        // commit and IEW.
        if (checkEmptyROB[tid] && rob->isEmpty(tid) &&
            !iewStage->hasStoresToWB(tid) && !committedStores[tid]) {
            checkEmptyROB[tid] = false;
            toIEW->commitInfo[tid].usedROB = true;
            toIEW->commitInfo[tid].emptyROB = true;
            toIEW->commitInfo[tid].freeROBEntries = rob->numFreeEntries(tid);
            wroteFeedback = true;
        }

    }
}

void
Commit::commitInsts()
{
    ////////////////////////////////////
    // Handle commit
    // Note that commit will be handled prior to putting new
    // instructions in the ROB so that the ROB only tries to commit
    // instructions it has in this current cycle, and not instructions
    // it is writing in during this cycle.  Can't commit and squash
    // things at the same time...
    ////////////////////////////////////

    DPRINTF(Commit, "Trying to commit instructions in the ROB.\n");

    unsigned num_committed = 0;
    ThreadID follow_thread = InvalidThreadID;
    InstSeqNum following_retirement = 0;

    DynInstPtr head_inst;

    // Commit as many instructions as possible until the commit bandwidth
    // limit is reached, or it becomes impossible to commit any more.
    while (num_committed < commitWidth || follow_thread != InvalidThreadID) {
        // hardware transactionally memory
        // If executing within a transaction,
        // need to handle interrupts specially

        ThreadID commit_thread = follow_thread != InvalidThreadID ?
            follow_thread : getCommittingThread();

        // Check for any interrupt that we've already squashed for
        // and start processing it.
        if (interrupt != NoFault) {
            // If inside a transaction, postpone interrupts
            if (executingHtmTransaction(commit_thread)) {
                cpu->clearInterrupts(0);
                toIEW->commitInfo[0].clearInterrupt = true;
                interrupt = NoFault;
                avoidQuiesceLiveLock = true;
            } else {
                handleInterrupt();
            }
        }

        // ThreadID commit_thread = getCommittingThread();

        if (commit_thread == -1 || !rob->isHeadReady(commit_thread))
            break;

        head_inst = rob->readHeadInst(commit_thread);
        if (!lateCorrections[commit_thread].empty()) {
            const auto cause = lateCorrections[commit_thread].front().inst->seqNum;
            const auto group = head_inst->allocationGroup;
            if (head_inst->seqNum == cause ||
                (group && group->leader <= cause && cause <= group->end))
                break;
        }
        if (follow_thread != InvalidThreadID &&
            head_inst->retirementKey() != following_retirement) {
            follow_thread = InvalidThreadID;
            following_retirement = 0;
        }
        // A retirement slot is charged once, when its final functional member
        // retires. Reserve this cycle's bandwidth before starting the group.
        if (!head_inst->isSquashed() && num_committed +
                head_inst->retirementGroupSlots() > commitWidth)
            break;
        // A commit-gated head (for example a strictly ordered fused load)
        // must reach commitHead to receive execution permission. That path
        // returns without retiring it; require the whole group to be ready
        // only once the head has executed, before any member can retire.
        if (!head_inst->retirementGroupEnd() && !head_inst->isSquashed() &&
            !head_inst->staleCode &&
            head_inst->isExecuted() && head_inst->getFault() == NoFault) {
            bool fault_ready = false;
            const bool group_ready =
                rob->retirementGroupReady(head_inst, fault_ready);
            // A faulting interior member must still reach the trap path when
            // a dependent final member cannot produce a result.
            if (!group_ready && !fault_ready)
                break;
        }

        ThreadID tid = head_inst->threadNumber;

        assert(tid == commit_thread);

        DPRINTF(Commit,
                "Trying to commit head instruction, [tid:%i] [sn:%llu]\n",
                tid, head_inst->seqNum);

        // If the head instruction is squashed, it is ready to retire
        // (be removed from the ROB) at any time.
        if (head_inst->isSquashed()) {

            DPRINTF(Commit, "Retiring squashed instruction from "
                    "ROB.\n");

            rob->retireHead(commit_thread);
            follow_thread = InvalidThreadID;
            following_retirement = 0;

            ++stats.commitSquashedInsts;
            // Notify potential listeners that this instruction is squashed
            ppSquash->notify(head_inst);
            cpu->releaseMemoryRetirement(head_inst, true);

            // Record that the number of ROB entries has changed.
            changedROBNumEntries[tid] = true;
        // Inst at head of ROB cannot execute because the CPU
        // does not know how to (lack of FU). This is a misconfiguration,
        // so panic.
        } else if (head_inst->noCapableFU() &&
            head_inst->getFault() == NoFault)  {
            panic("CPU cannot execute [sn:%llu] op_class: %s but"
                  " did not trigger a fault. Do you need to update"
                  " the configuration and add a functional unit for"
                  " that op class?\n",
                  head_inst->seqNum,
                  enums::OpClassStrings[head_inst->opClass()]);
        } else {
            set(pc[tid], head_inst->pcState());

            // Notify before commitHead updates the committed rename map.  A
            // privilege-return consumer can therefore sample the syscall
            // return register before the first user instruction overwrites
            // it.  This probe is observational and must not mutate state.
            ppPreCommit->notify(head_inst);

            // Try to commit the head instruction.
            bool commit_success = commitHead(head_inst, num_committed);

            if (commit_success) {
                if (head_inst->eliminatedMove) {
                    // Older source producers have retired. Materialize the
                    // functional result for observers without writing a new
                    // PRF value or creating a new readiness dependency.
                    head_inst->prepareResultValues(12, curTick());
                    head_inst->evaluateResultValues(curTick());
                    ++cpu->moveEliminationStats.retired;
                } else if (head_inst->renameValue.published() &&
                           head_inst->staticInst->isZeroExtendingGprMove()) {
                    ++cpu->moveEliminationStats.retired;
                }
                const unsigned retired_slots = head_inst->retirementSlots();
                num_committed += retired_slots;
                follow_thread = !head_inst->retirementGroupEnd() ?
                    commit_thread : InvalidThreadID;
                following_retirement = follow_thread != InvalidThreadID ?
                    head_inst->retirementKey() : 0;
                cpu->tmaStats.onRetire(head_inst);
                cpu->recordRetiredUops(head_inst);
                cpu->recordBranchRetirement(head_inst);
                cpu->recordMemoryRetirement(head_inst);
                cpu->commitStats[tid]
                    ->committedInstType[head_inst->opClass()]++;
                ppCommit->notify(head_inst);
                cpu->releaseMemoryRetirement(head_inst);

                // hardware transactional memory

                // update nesting depth
                if (head_inst->isHtmStart())
                    htmStarts[tid]++;

                // sanity check
                if (head_inst->inHtmTransactionalState()) {
                    assert(executingHtmTransaction(tid));
                } else {
                    assert(!executingHtmTransaction(tid));
                }

                // update nesting depth
                if (head_inst->isHtmStop())
                    htmStops[tid]++;

                changedROBNumEntries[tid] = true;

                // Set the doneSeqNum to the youngest committed instruction.
                toIEW->commitInfo[tid].doneSeqNum = head_inst->seqNum;
                if (head_inst->holdsRenameAtFence())
                    toIEW->commitInfo[tid].retiredRenameFence =
                        head_inst->seqNum;
                if (head_inst->staticInst->isArchitecturalPause() &&
                    (!head_inst->isMicroop() || head_inst->isLastMicroop()))
                    toIEW->commitInfo[tid].retiredPause = head_inst->seqNum;

                if (tid == 0)
                    canHandleInterrupts = !head_inst->isDelayedCommit() &&
                        head_inst->retirementGroupEnd();

                // at this point store conditionals should either have
                // been completed or predicated false
                assert(!head_inst->isStoreConditional() ||
                       head_inst->isCompleted() ||
                       !head_inst->readPredicate());

                // Updates misc. registers.
                head_inst->updateMiscRegs();
                if (head_inst->numDestRegs(MiscRegClass)) {
                    iewStage->wakeCommittedMiscRegDependents(head_inst);
                }
                ppCommitMiscRegsApplied->notify(head_inst);

                // Check instruction execution if it successfully commits and
                // is not carrying a fault.
                if (cpu->checker && !head_inst->stackSync) {
                    cpu->checker->verify(head_inst);
                }

                cpu->traceFunctions(pc[tid]->instAddr());

                head_inst->staticInst->advancePC(*pc[tid]);
                ppCommitPCAdvanced->notify(head_inst);

                // Keep track of the last sequence number commited
                lastCommitedSeqNum[tid] = head_inst->seqNum;

                // If this is an instruction that doesn't play nicely with
                // others squash everything and restart fetch
                if (head_inst->isSquashAfter())
                    squashAfter(tid, head_inst);

                if (drainPending) {
                    if (pc[tid]->microPC() == 0 && interrupt == NoFault &&
                        !thread[tid]->trapPending) {
                        // Last architectually committed instruction.
                        // Squash the pipeline, stall fetch, and use
                        // drainImminent to disable interrupts
                        DPRINTF(Drain, "Draining: %i:%s\n", tid, *pc[tid]);
                        squashAfter(tid, head_inst);
                        cpu->commitDrained(tid);
                        drainImminent = true;
                    }
                }

                bool onInstBoundary = !head_inst->isMicroop() ||
                                      head_inst->isLastMicroop() ||
                                      !head_inst->isDelayedCommit();

                if (onInstBoundary) {
                    int count = 0;
                    Addr oldpc;
                    // Make sure we're not currently updating state while
                    // handling PC events.
                    assert(!thread[tid]->noSquashFromTC &&
                           !thread[tid]->trapPending);
                    do {
                        oldpc = pc[tid]->instAddr();
                        thread[tid]->pcEventQueue.service(
                                oldpc, thread[tid]->getTC());
                        count++;
                    } while (oldpc != pc[tid]->instAddr());
                    if (count > 1) {
                        DPRINTF(Commit,
                                "PC skip function event, stopping commit\n");
                        break;
                    }
                }

                // Check if an instruction just enabled interrupts and we've
                // previously had an interrupt pending that was not handled
                // because interrupts were subsequently disabled before the
                // pipeline reached a place to handle the interrupt. In that
                // case squash now to make sure the interrupt is handled.
                //
                // If we don't do this, we might end up in a live lock
                // situation.
                if (!interrupt && avoidQuiesceLiveLock &&
                    onInstBoundary && cpu->checkInterrupts(0))
                    squashAfter(tid, head_inst);
            } else {
                DPRINTF(Commit, "Unable to commit head instruction PC:%s "
                        "[tid:%i] [sn:%llu].\n",
                        head_inst->pcState(), tid ,head_inst->seqNum);
                break;
            }
        }
    }

    DPRINTF(CommitRate, "%i\n", num_committed);
    stats.numCommittedDist.sample(num_committed);

    if (num_committed == commitWidth) {
        stats.commitEligibleSamples++;
    }
}

bool
Commit::commitHead(const DynInstPtr &head_inst, unsigned inst_num)
{
    assert(head_inst);

    ThreadID tid = head_inst->threadNumber;

    // If the instruction is not executed yet, then it will need extra
    // handling.  Signal backwards that it should be executed.
    if (!head_inst->isExecuted() && !head_inst->staleCode) {
        // Make sure we are only trying to commit un-executed instructions we
        // think are possible.
        assert(head_inst->isNonSpeculative() || head_inst->isStoreConditional()
               || head_inst->isReadBarrier() || head_inst->isWriteBarrier()
               || head_inst->isAtomic()
               || (head_inst->isLoad() && head_inst->strictlyOrdered()));

        DPRINTF(Commit,
                "Encountered a barrier or non-speculative "
                "instruction [tid:%i] [sn:%llu] "
                "at the head of the ROB, PC %s.\n",
                tid, head_inst->seqNum, head_inst->pcState());

        // RDTSCP waits for older execution, including loads. Earlier stores
        // need only retire. An explicit preceding MFENCE still drains them.
        const bool is_lfence = head_inst->staticInst->isArchitecturalLfence();
        const bool timestamp = head_inst->staticInst->timingTrait ==
            StaticInst::TimingTrait::OrderedTimestamp;
        const bool stores_pending = inst_num == 0 && !is_lfence &&
            !timestamp && iewStage->hasStoresToWB(tid);
        if (inst_num > 0 || stores_pending) {
            DPRINTF(Commit, "[tid:%i] [sn:%llu] %s\n", tid, head_inst->seqNum,
                    stores_pending ? "Waiting for all stores to write back."
                                   : "Waiting for the next commit cycle.");
            return false;
        }

        using Trait = StaticInst::TimingTrait;
        const auto root = (head_inst->macroop ? head_inst->macroop :
                           head_inst->staticInst)->timingTrait;
        if (head_inst->isWriteBarrier() &&
            (root == Trait::ArchitecturalFullFence ||
             root == Trait::ArchitecturalStoreFence) &&
            iewStage->ldstQueue.waitForStreamingWrites(tid)) {
            cpu->activityThisCycle();
            return false;
        }

        Cycles service_cycles(0);
        if (timestamp) {
            service_cycles = orderedTimestampServiceCycles;
        } else if (is_lfence) {
            // The preceding MFENCE and only rename-complete work have
            // already established local completion. Keep both real port
            // actions, without adding the independent local wait again.
            service_cycles = head_inst->executionFenceOnly ?
                Cycles(0) : lfenceServiceCycles;
        } else if (head_inst->isFullMemBarrier() &&
                   root == Trait::ArchitecturalFullFence) {
            // Architectural MFENCE starts service after older stores drain.
            service_cycles = fullFenceServiceCycles;
        }
        const bool internal_work = timestamp && cpu->frontend;
        if (service_cycles > Cycles(0) || internal_work) {
            if (!head_inst->completionNotBefore) {
                head_inst->completionNotBefore =
                    cpu->clockEdge(service_cycles);
            }
            const bool elapsed = curTick() >= head_inst->completionNotBefore;
            const bool ready = internal_work ?
                iewStage->instQueue.timestampReady(head_inst->seqNum, elapsed) :
                elapsed;
            if (!ready) {
                cpu->activityThisCycle();
                return false;
            }
        }

        if (cpu->frontend && head_inst->isInternalLockedBarrier() &&
            !head_inst->inHtmTransactionalState() &&
            head_inst->getFault() == NoFault) {
            iewStage->instQueue.completeLockedBarrier(head_inst);
            ++stats.lockedBarrierCompletions;
        } else {
            toIEW->commitInfo[tid].nonSpecSeqNum = head_inst->seqNum;
            head_inst->clearCanCommit();
            if (head_inst->isLoad() && head_inst->strictlyOrdered() &&
                !head_inst->lockedAddressProbe) {
                DPRINTF(Commit, "[tid:%i] [sn:%llu] "
                        "Strictly ordered load, PC %s.\n",
                        tid, head_inst->seqNum, head_inst->pcState());
                toIEW->commitInfo[tid].strictlyOrdered = true;
                toIEW->commitInfo[tid].strictlyOrderedLoad = head_inst;
            } else {
                ++stats.commitNonSpecStalls;
            }
            return false;
        }
    }

    // Check if the instruction caused a fault.  If so, trap.
    if (head_inst->staleCode) {
        DPRINTF(Fetch, "[tid:%i] Replaying stale code [sn:%llu] PC %s\n",
                tid, head_inst->seqNum, head_inst->pcState());
    }
    Fault inst_fault = head_inst->staleCode ?
        std::make_shared<ReExec>() : head_inst->getFault();

    // hardware transactional memory
    // if a fault occurred within a HTM transaction
    // ensure that the transaction aborts
    if (inst_fault != NoFault && head_inst->inHtmTransactionalState()) {
        // There exists a generic HTM fault common to all ISAs
        if (!std::dynamic_pointer_cast<GenericHtmFailureFault>(inst_fault)) {
            DPRINTF(HtmCpu, "%s - fault (%s) encountered within transaction"
                            " - converting to GenericHtmFailureFault\n",
            head_inst->staticInst->getName(), inst_fault->name());
            inst_fault = std::make_shared<GenericHtmFailureFault>(
                head_inst->getHtmTransactionUid(),
                HtmFailureFaultCause::EXCEPTION);
        }
        // If this point is reached and the fault inherits from the HTM fault,
        // then there is no need to raise a new fault
    }

    // Stores mark themselves as completed.
    if (!head_inst->isStore() && inst_fault == NoFault) {
        head_inst->setCompleted();
    }

    if (inst_fault != NoFault) {
        cpu->discardMemoryRetirement(tid);
        cpu->discardBranchRetirement(tid);
        cpu->discardRetirement(tid, true);
        DPRINTF(Commit, "Inst [tid:%i] [sn:%llu] PC %s has a fault\n",
                tid, head_inst->seqNum, head_inst->pcState());

        const bool is_reexecution = dynamic_cast<ReExec *>(inst_fault.get());
        const bool user_fault = !is_reexecution && cpu->inUserMode(tid);
        const bool stores_pending = iewStage->hasStoresToWB(tid);
        if (stores_pending || inst_num > 0) {
            if (user_fault && inst_num == 0)
                ++stats.userFaultStoreWaitCycles;
            DPRINTF(Commit,
                    "[tid:%i] [sn:%llu] "
                    "Stores outstanding, fault must wait.\n",
                    tid, head_inst->seqNum);
            return false;
        }

        head_inst->setCompleted();

        if (!is_reexecution) {
            if (auto reg = std::exchange(committedTemporary[tid], nullptr))
                cpu->releaseTemporaryEntry(reg);
        }

        // If instruction has faulted, let the checker execute it and
        // check if it sees the same fault and control flow.
        if (cpu->checker) {
            // Need to check the instruction before its fault is processed
            cpu->checker->verify(head_inst);
        }

        assert(!thread[tid]->noSquashFromTC);

        // Mark that we're in state update mode so that the trap's
        // execution doesn't generate extra squashes.
        thread[tid]->noSquashFromTC = true;

        // Execute the trap.  Although it's slightly unrealistic in
        // terms of timing (as it doesn't wait for the full timing of
        // the trap event to complete before updating state), it's
        // needed to update the state as soon as possible.  This
        // prevents external agents from changing any specific state
        // that the trap need.
        if (user_fault)
            ++stats.userFaultsDelivered;
        if (is_reexecution) {
            const auto cause = head_inst->staleCode ? RecoveryCause::Code :
                                                      head_inst->replayCause;
            cpu->recoveryStats.accept(tid, head_inst->seqNum, cause);
            if (tid == 0) cpu->tmaStats.squashAfter(
                head_inst->seqNum - 1, true, false);
        }
        ppKernelEntry->notify(KernelEntryEvent{
            uint32_t(cpu->cpuId()), tid, inst_fault,
            KernelEntrySource::SynchronousFault, curTick(),
            cpu->clockPeriod(), cpu->inUserMode(tid),
            uint32_t(cpu->tcBase(tid)->contextId()),head_inst->pcState().instAddr()});
        // ReExec is an internal replay signal, not an architectural entry;
        // its invoke() only retries the current PC. Keep the pipeline recovery
        // and its statistics, but do not serialize a fictitious fault boundary.
        auto* arch_observer = is_reexecution ? nullptr :
            cpu->archObservers[tid];
        auto arch_facts=arch_observer&&arch_observer->accepting()?inst_fault->functionalBoundaryFacts(cpu->tcBase(tid)):functional_arch::AcceptedFacts{};
        arch_facts.pc_known=true;arch_facts.pc=head_inst->pcState().instAddr();arch_facts.micro_pc=head_inst->pcState().microPC();
        arch_facts.carrier=head_inst->notAnInst()?1:0;
        auto arch_scope=arch_observer?arch_observer->beginAccepted(inst_fault.get(),arch_facts,head_inst->functionalMacroOrigin):functional_arch::AcceptedInvocationScope{};
        cpu->trap(inst_fault, tid,
                  head_inst->notAnInst() ? nullStaticInstPtr :
                      head_inst->staticInst);
        arch_scope.seal();

        // Exit state update mode to avoid accidental updating.
        thread[tid]->noSquashFromTC = false;

        commitStatus[tid] = TrapPending;

        DPRINTF(Commit,
            "[tid:%i] [sn:%llu] Committing instruction with fault\n",
            tid, head_inst->seqNum);
        if (head_inst->traceData) {
            // We ignore ReExecution "faults" here as they are not real
            // (architectural) faults but signal flush/replays.
            if (debug::ExecFaulting
                && dynamic_cast<ReExec*>(inst_fault.get()) == nullptr) {

                head_inst->traceData->setFaulting(true);
                head_inst->traceData->setFetchSeq(head_inst->seqNum);
                head_inst->traceData->setCPSeq(thread[tid]->numOp);
                head_inst->traceData->dump();
            }
            delete head_inst->traceData;
            head_inst->traceData = NULL;
        }

        // Generate trap squash event.
        generateTrapEvent(tid, inst_fault);
        return false;
    }

    updateComInstStats(head_inst);

    DPRINTF(Commit,
            "[tid:%i] [sn:%llu] Committing instruction with PC %s\n",
            tid, head_inst->seqNum, head_inst->pcState());

    if (head_inst->isReturn()) {
        DPRINTF(Commit,
                "[tid:%i] [sn:%llu] Return Instruction Committed PC %s \n",
                tid, head_inst->seqNum, head_inst->pcState());
    }

    // Update the commit rename map
    for (int i = 0; i < head_inst->numDestRegs(); i++) {
        if (head_inst->isInternalLoadDest(i))
            continue;
        if (head_inst->allocatesTemporaryEntry(i)) {
            assert(!committedTemporary[tid]);
            committedTemporary[tid] = head_inst->renamedDestIdx(i);
        }
        if (const auto *segments = head_inst->destSegments(i))
            renameMap[tid]->setSegments(head_inst->flattenedDestIdx(i),
                                           *segments);
        else
            renameMap[tid]->setEntry(head_inst->flattenedDestIdx(i),
                                     head_inst->renamedDestIdx(i));
    }
    if (const auto reg = head_inst->lastTemporaryOperand();
        reg && reg == committedTemporary[tid]) {
        committedTemporary[tid] = nullptr;
    }
    if (cpu->stackEngine) {
        cpu->stackEngine->retire(tid, head_inst->seqNum,
            head_inst->stackStateChanged, head_inst->stackDeltaAfter);
        if (head_inst->stackSync) cpu->stackEngine->noteSyncRetired();
    }

    // hardware transactional memory
    // the HTM UID is purely for correctness and debugging purposes
    if (head_inst->isHtmStart())
        iewStage->setLastRetiredHtmUid(tid, head_inst->getHtmTransactionUid());

    // Finally clear the head ROB entry.
    rob->retireHead(tid);

    head_inst->commitTick = curTick() - head_inst->fetchTick;

    if (head_inst->traceData) {
        head_inst->traceData->setFetchSeq(head_inst->seqNum);
        head_inst->traceData->setCPSeq(thread[tid]->numOp);
        head_inst->traceData->dump();
        delete head_inst->traceData;
        head_inst->traceData = NULL;
    }

    // If this was a store, record it for this cycle.
    if (head_inst->isStore() || head_inst->isAtomic())
        committedStores[tid] = true;

    // Return true to indicate that we have committed an instruction.
    return true;
}

void
Commit::revokeRenameAfter(ThreadID tid, InstSeqNum through)
{
    // Commit and IEW read the same members at different edges. Invalidate
    // old-path arrivals while their transfer is still owned by the link.
    renameQueue->visit([=](const RenameStruct &batch) {
        for (int i = 0; i < batch.size; ++i) {
            const auto &inst = batch.insts[i];
            if (inst->threadNumber == tid && inst->seqNum > through)
                inst->setSquashed();
        }
    });
}

void
Commit::getInsts()
{
    DPRINTF(Commit, "Getting instructions from Rename stage.\n");

    // Read any renamed instructions and place them into the ROB.
    // Rename has already enforced the allocation-unit budget. A fused unit
    // can carry two functional records, so receive the complete message.
    int insts_to_process = fromRename->size;

    for (int inst_num = 0; inst_num < insts_to_process; ++inst_num) {
        const DynInstPtr &inst = fromRename->insts[inst_num];
        ThreadID tid = inst->threadNumber;

        if (!inst->isSquashed() && commitStatus[tid] != TrapPending) {
            changedROBNumEntries[tid] = true;

            DPRINTF(Commit, "[tid:%i] [sn:%llu] Inserting PC %s into ROB.\n",
                    tid, inst->seqNum, inst->pcState());

            rob->insertInst(inst);

            assert(rob->getThreadEntries(tid) <= rob->getMaxEntries(tid));

            youngestSeqNum[tid] = inst->seqNum;
        } else {
            rob->cancelReservation(inst);
            iewStage->instQueue.cancelReservation(inst);
            DPRINTF(Commit, "[tid:%i] [sn:%llu] "
                    "Instruction PC %s was squashed, skipping.\n",
                    tid, inst->seqNum, inst->pcState());
        }
    }
}

void
Commit::markCompletedInsts()
{
    // Grab completed insts out of the IEW instruction queue, and mark
    // instructions completed within the ROB.
    for (int inst_num = 0; inst_num < fromIEW->size; ++inst_num) {
        assert(fromIEW->insts[inst_num]);
        if (!fromIEW->insts[inst_num]->isSquashed()) {
            DPRINTF(Commit, "[tid:%i] Marking PC %s, [sn:%llu] ready "
                    "within ROB.\n",
                    fromIEW->insts[inst_num]->threadNumber,
                    fromIEW->insts[inst_num]->pcState(),
                    fromIEW->insts[inst_num]->seqNum);

            // Mark the instruction as ready to commit.
            fromIEW->insts[inst_num]->setCanCommit();
        }
    }
}

void
Commit::updateComInstStats(const DynInstPtr &inst)
{
    const ThreadID tid = inst->threadNumber;
    const bool in_user_mode = cpu->inUserMode(tid);

    // Count number of instructions, ensure we don't
    // double count Microops as insts.
    if (!inst->notAnInst() &&
        (!inst->isMicroop() || inst->isLastMicroop())) {
        cpu->commitStats[tid]->numInsts++;
        if (!cpu->reuseRetiredInstructionCount)
            ++cpu->instRetiredStats.ANY;
        const auto &architecture = inst->macroop ? inst->macroop : inst->staticInst;
        if (architecture->isArchitecturalNop())
            ++cpu->instRetiredStats.NOP;
        cpu->baseStats.numInsts++;
        if (in_user_mode) {
            cpu->commitStats[tid]->numUserInsts++;
        }
    }

    cpu->commitStats[tid]->numOps++;
    if (in_user_mode) {
        cpu->commitStats[tid]->numUserOps++;
    }

    // To match the old model, don't count nops and instruction
    // prefetches towards the total commit count.
    if (!inst->isNop() && !inst->isInstPrefetch()) {
        cpu->instDone(tid, inst);
    }

    //
    //  Control Instructions
    //
    cpu->commitStats[tid]->updateComCtrlStats(inst->staticInst);

    //
    //  Memory references
    //
    if (inst->isMemRef()) {
        cpu->commitStats[tid]->numMemRefs++;

        if (inst->isLoad()) {
            cpu->commitStats[tid]->numLoadInsts++;
        }

        if (inst->isStore() || inst->isAtomic()) {
            cpu->commitStats[tid]->numStoreInsts++;
        }
    }

    if (inst->isFullMemBarrier()) {
        stats.membars[tid]++;
    }

    // Integer Instruction
    if (inst->isInteger()) {
        cpu->commitStats[tid]->numIntInsts++;
    }

    // Floating Point Instruction
    if (inst->isFloating()) {
        cpu->commitStats[tid]->numFpInsts++;
    }
    // Vector Instruction
    if (inst->isVector()) {
        cpu->commitStats[tid]->numVecInsts++;
    }

    // Function Calls
    if (inst->isCall()) {
        cpu->commitStats[tid]->functionCalls++;
    }

    if (inst->isCall() || inst->isReturn()) {
        cpu->commitStats[tid]->numCallsReturns++;
    }
}

////////////////////////////////////////
//                                    //
//  SMT COMMIT POLICY MAINTAINED HERE //
//                                    //
////////////////////////////////////////
ThreadID
Commit::getCommittingThread()
{
    if (numThreads > 1) {
        // If a thread is exiting, we need to ensure that *all* of its
        // instructions will be retired in this cycle, because the
        // thread will be removed from the CPU at the end of this cycle.
        // To ensure this, we prioritize committing from exiting threads
        // before we consider other threads using the specified SMT
        // commit policy.
        for (ThreadID tid : *activeThreads) {
            if (cpu->isThreadExiting(tid) &&
                !rob->isEmpty(tid) &&
                (commitStatus[tid] == Running ||
                 commitStatus[tid] == Idle ||
                 commitStatus[tid] == FetchTrapPending)) {
                assert(rob->isHeadReady(tid) &&
                       rob->readHeadInst(tid)->isSquashed());
                return tid;
            }
        }

        switch (commitPolicy) {
          case CommitPolicy::RoundRobin:
            return roundRobin();

          case CommitPolicy::OldestReady:
            return oldestReady();

          default:
            return InvalidThreadID;
        }
    } else {
        assert(!activeThreads->empty());
        ThreadID tid = activeThreads->front();

        if (commitStatus[tid] == Running ||
            commitStatus[tid] == Idle ||
            commitStatus[tid] == FetchTrapPending) {
            return tid;
        } else {
            return InvalidThreadID;
        }
    }
}

ThreadID
Commit::roundRobin()
{
    auto pri_iter = priority_list.begin();
    auto end      = priority_list.end();

    while (pri_iter != end) {
        ThreadID tid = *pri_iter;

        if (commitStatus[tid] == Running ||
            commitStatus[tid] == Idle ||
            commitStatus[tid] == FetchTrapPending) {

            if (rob->isHeadReady(tid)) {
                priority_list.erase(pri_iter);
                priority_list.push_back(tid);

                return tid;
            }
        }

        pri_iter++;
    }

    return InvalidThreadID;
}

ThreadID
Commit::oldestReady()
{
    unsigned oldest = 0;
    unsigned oldest_seq_num = 0;
    bool first = true;

    for (ThreadID tid : *activeThreads) {
        if (!rob->isEmpty(tid) &&
            (commitStatus[tid] == Running ||
             commitStatus[tid] == Idle ||
             commitStatus[tid] == FetchTrapPending)) {

            if (rob->isHeadReady(tid)) {

                const DynInstPtr &head_inst = rob->readHeadInst(tid);

                if (first) {
                    oldest = tid;
                    oldest_seq_num = head_inst->seqNum;
                    first = false;
                } else if (head_inst->seqNum < oldest_seq_num) {
                    oldest = tid;
                    oldest_seq_num = head_inst->seqNum;
                }
            }
        }
    }

    if (!first) {
        return oldest;
    } else {
        return InvalidThreadID;
    }
}

} // namespace o3
} // namespace gem5
