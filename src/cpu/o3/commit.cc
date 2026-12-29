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
#include <limits>
#include <set>
#include <string>
#include <utility>

#include "arch/x86/faults.hh"
#include "arch/x86/pagetable_walker.hh"
#include "arch/x86/mmu.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/compiler.hh"
#include "base/loader/symtab.hh"
#include "base/logging.hh"
#include "cpu/base.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/exetrace.hh"
#include "arch/x86/instruction_action.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/stack_engine.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/o3/serial_service.hh"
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
      iewToCommitDelay(params.commit->params().fromIEW),
      commitToIEWDelay(params.iew->params().fromCommit),
      renameToROBDelay(params.rob->params().fromRename),
      fetchToCommitDelay(params.commitToFetchDelay),
      renameWidth(params.rename->params().width),
      commitWidth(params.commit->params().width),
      fullFenceServiceCycles(params.commit->params().fullFenceServiceCycles),
      lfenceServiceCycles(params.commit->params().lfenceServiceCycles),
      orderedTimestampServiceCycles(params.commit->params().orderedTimestampServiceCycles),
      numThreads(params.numThreads),
      drainPending(false),
      drainImminent(false),
      trapLatency(params.commit->params().trapLatency),
      userPageFaultLatency(params.commit->params().userPageFaultLatency),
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
    : statistics::Group(cpu->params().commit),
      ADD_STAT(status, statistics::units::Cycle::get(),
               "Commit status cycles"),
      ADD_STAT(commitSquashedInsts, statistics::units::Count::get(),
               "The number of squashed insts skipped by commit"),
      ADD_STAT(commitNonSpecStalls, statistics::units::Count::get(),
               "The number of times commit has been forced to stall to "
               "communicate backwards"),
      ADD_STAT(lockedBarrierCompletions, statistics::units::Count::get(),
               "Internal locked barriers released at in-order store drain"),
      ADD_STAT(interruptShadows, statistics::units::Count::get(),
               "Committed instructions opening an interrupt shadow"),
      ADD_STAT(interruptShadowWaitCycles, statistics::units::Cycle::get(),
               "Deliverable IRQ held through the instruction after STI"),
      ADD_STAT(userFaultStoreWaitCycles, statistics::units::Cycle::get(),
               "Commit waits for older stores with a user fault at ROB head"),
      ADD_STAT(mxcsrDrainWaitCycles, statistics::units::Cycle::get(),
               "ROB-head waits for prior stores at a user STMXCSR status read"),
      ADD_STAT(lockedValueReplays, statistics::units::Count::get(),
               "Watched loads retried at retirement due to a line write"),
      ADD_STAT(mxcsrChecks, statistics::units::Count::get(),
               "STMXCSR snapshots verified before retiring their first member"),
      ADD_STAT(mxcsrReplays, statistics::units::Count::get(),
               "STMXCSR retries after a change in retired MXCSR"),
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
    cpu->machineClearStats.pendingReturns[tid].clear();
    if (tid == 0)
        interruptShadow = false;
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

Tick
Commit::nextService(Tick execution) const
{
    // A blocked head may relinquish the clock only when another owner
    // (or the trap deadline) is responsible for the next notification.
    if (interrupt || ppCommitStall->hasListeners() || !rob->isDoneSquashing(0) ||
        commitStatus[0] == ROBSquashing || changedROBNumEntries[0] ||
        !lateCorrections[0].empty() || (checkEmptyROB[0] && rob->isEmpty(0)))
        return curTick();
    if (commitStatus[0] == TrapPending && trapDue[0] != MaxTick)
        return trapDue[0];
    if (redirect[0].pending() ||
        (commitStatus[0] != Running && commitStatus[0] != Idle))
        return curTick();
    if (rob->isEmpty(0))
        return MaxTick;
    const auto &head = rob->readHeadInst(0);
    if (head->isSquashed() || head->readyToCommit() || head->getFault())
        return curTick();
    if (head->isLoad() && head->savedRequest &&
        head->savedRequest->isSent() && !head->savedRequest->isComplete())
        return MaxTick;
    // Ordinary computation already granted cannot retire before the
    // first execution service. A younger deadline is a safe early wake.
    if (execution != MaxTick && head->isIssued() && !head->isExecuted() &&
        !head->isMemRef() && !head->isControl() && !head->isNonSpeculative())
        return execution;
    return curTick();
}

void
Commit::accountWait(uint64_t cycles)
{
    // Only the single-thread path parks. Every skipped retire() samples
    // zero slots and tests the head once, except while handling a trap.
    stats.status[commitStatus[0]] += cycles;
    if (commitStatus[0] != TrapPending)
        rob->countHeadChecks(cycles);
    while (cycles) {
        const auto count = std::min<uint64_t>(
            cycles, std::numeric_limits<int>::max());
        stats.numCommittedDist.sample(0, count);
        cycles -= count;
    }
}

void
Commit::takeOverFrom()
{
    interruptShadow = false;
    _status = Active;
    _nextStatus = Inactive;
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        cpu->machineClearStats.pendingReturns[tid].clear();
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
Commit::generateTrapEvent(ThreadID tid, Fault inst_fault, bool user_fault)
{
    DPRINTF(Commit, "Generating trap event for [tid:%i]\n", tid);

    Cycles latency = std::dynamic_pointer_cast<SyscallRetryFault>(inst_fault) ?
                     cpu->syscallRetryLatency : trapLatency;

    // Only the accepted #PF changes the redirect edge. Older outstanding
    // translations may finish before squash. A replay has no kernel entry.
    if (user_fault && userPageFaultLatency &&
        dynamic_cast<X86ISA::PageFault *>(inst_fault.get()))
        latency = userPageFaultLatency;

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
Commit::squashAll(ThreadID tid, bool resume_macro)
{
    if (pc[tid]->microPC() == 0) {
        if (auto reg = std::exchange(committedTemporary[tid], nullptr))
            cpu->releaseTemporaryEntry(reg);
    }

    // A segment update can restart fetch partway through the *same*
    // macro. The already retired stack reads still belong to it.
    if (!resume_macro) {
        cpu->discardMemoryRetirement(tid);
        cpu->discardBranchRetirement(tid);
        cpu->discardRetirement(tid);
    }
    // If we want to include the squashing instruction in the squash,
    // then use one older sequence number.
    // Hopefully this doesn't mess things up.  Basically I want to squash
    // all instructions of this thread.
    InstSeqNum squashed_inst = rob->isEmpty(tid) ?
        lastCommitedSeqNum[tid] : rob->readHeadInst(tid)->seqNum - 1;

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

    const auto &member = squashAfterInst[tid];
    const bool resume = member && member->isMicroop() &&
        !member->isLastMicroop() && pc[tid]->microPC() != 0 &&
        pc[tid]->instAddr() == member->pcState().instAddr();
    squashAll(tid, resume);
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
Commit::receiveTraps()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (trapDue[tid] <= curTick()) {
            trapDue[tid] = MaxTick;
            redirect[tid].expire();
        }
    }
    wroteFeedback = false;
    _nextStatus = Inactive;
}

void
Commit::acceptInterrupt()
{
    interruptShadow = false;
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
}

void
Commit::notifyPendingInterrupt()
{
    if (!FullSystem || redirect[0].pending() || interrupt ||
        drainImminent || !cpu->checkInterrupts(0))
        return;
    // Keep fetching through the instruction following STI. HLT itself
    // still observes an APIC request and cannot lose its wakeup.
    if (interruptShadow) {
        ++stats.interruptShadowWaitCycles;
        return;
    }
    interrupt = cpu->getInterrupts();
    if (interrupt)
        toIEW->commitInfo[0].interruptPending = true;
}

void
Commit::resolveRedirects()
{
    for (ThreadID tid : *activeThreads) {
        committedStores[tid] = false;
        notifyPendingInterrupt();
        if (commitStatus[tid] == ROBSquashing) {
            if (rob->isDoneSquashing(tid)) {
                commitStatus[tid] = Running;
            } else {
                rob->doSquash(tid);
                toIEW->commitInfo[tid].robSquashing = true;
                wroteFeedback = true;
            }
        }
        stats.status[commitStatus[tid]]++;
        const auto cause = redirect[tid].consume();
        if (cause == CommitRedirect::Cause::Trap) {
            squashFromTrap(tid);
            if (cpu->isThreadExiting(tid))
                cpu->scheduleThreadExitEvent(tid);
            lateCorrections[tid].clear();
        } else if (cause == CommitRedirect::Cause::Context) {
            squashFromTC(tid);
            lateCorrections[tid].clear();
        } else if (commitStatus[tid] == SquashAfterPending) {
            squashFromSquashAfter(tid);
            lateCorrections[tid].clear();
        } else {
            resolveSpeculation(tid);
        }
        if (commitStatus[tid] == ROBSquashing)
            _nextStatus = Active;
    }

    // Rename can restart before ROB invalidation finishes. Every message
    // has to leave its link exactly once, including during a sweep.
    admitReservations();
}

void
Commit::receiveLateCorrections(ThreadID tid)
{
    const auto &bac = fromBAC->bacInfo[tid];
    auto &pending = lateCorrections[tid];
    if (bac.correctionInst && bac.correctionTarget) {
        LateCorrection correction{bac.correctionInst,
            std::unique_ptr<PCStateBase>(bac.correctionTarget->clone()),
            bac.correctionVersion};
        const auto position = std::upper_bound(
            pending.begin(), pending.end(), correction,
            [](const LateCorrection &a, const LateCorrection &b) {
                return a.inst->seqNum < b.inst->seqNum;
            });
        pending.insert(position, std::move(correction));
    }

    // An older cut can invalidate several corrections. Release each of
    // their frontend holds, even if no live candidate survives this edge.
    if (!pending.empty())
        wroteFeedback = true;
    while (!pending.empty()) {
        const auto &first = pending.front();
        const auto history = first.inst->predictionTransaction.lock();
        if (!first.inst->isSquashed() && !first.inst->staleCode &&
            history && history->valid &&
            history->predictionVersion == first.version)
            break;
        toIEW->commitInfo[tid].releaseLateSequences.push_back(
            first.inst->seqNum);
        pending.pop_front();
    }
}

void
Commit::resolveSpeculation(ThreadID tid)
{
    receiveLateCorrections(tid);
    // Observe the whole bundle first. An older late prediction may have
    // its actual outcome on this edge, even if another branch wins in IEW.
    const auto &resolutions = fromIEWResolution->branchResolutions;
    for (const auto &resolution : resolutions) {
        const auto &inst = resolution.instruction;
        if (!inst || inst->threadNumber != tid || inst->isSquashed())
            continue;
        inst->commitResolutionObserved = true;
        inst->commitResolutionTaken = resolution.taken;
        inst->commitResolutionVersion = resolution.predictionVersion;
        set(inst->commitResolutionTarget, *resolution.target);
    }

    std::optional<Recovery> choice;
    if (fromIEW->squash[tid]) {
        // IEW may have compared an obsolete version of this prediction.
        const auto &inst = fromIEW->mispredictInst[tid];
        const bool superseded = inst && inst->commitResolutionObserved &&
            inst->commitResolutionVersion != inst->predictionVersion &&
            *inst->commitResolutionTarget == inst->readPredTarg() &&
            inst->commitResolutionTaken == inst->readPredTaken();
        if (!superseded) {
            choice = Recovery{fromIEW->squashedSeqNum[tid], inst,
                fromIEW->pc[tid].get(), fromIEW->branchTaken[tid],
                fromIEW->includeSquashInst[tid], fromIEW->recoveryCause[tid],
                std::nullopt};
        }
    }

    const auto &pending = lateCorrections[tid];
    if (!pending.empty()) {
        const auto &candidate = pending.front();
        const auto &inst = candidate.inst;
        if ((!choice || inst->seqNum < choice->seq) &&
            rob->findInst(tid, inst->seqNum)) {
            if (inst->commitResolutionObserved) {
                choice = Recovery{inst->seqNum, inst,
                    inst->commitResolutionTarget.get(),
                    inst->commitResolutionTaken, false, RecoveryCause::Branch,
                    std::nullopt};
            } else {
                choice = Recovery{inst->seqNum, inst, candidate.target.get(),
                    true, false, RecoveryCause::FrontendBranch,
                    candidate.version};
            }
        }
    }

    // A real outcome takes precedence over a correction for the same
    // sequence. Keep the oldest cut across this and both previous sources.
    for (const auto &notice : resolutions) {
        const auto &inst = notice.instruction;
        if (!inst || inst->threadNumber != tid || inst->isSquashed() ||
            (choice && choice->seq < inst->seqNum))
            continue;
        if (!(choice && choice->correction && inst->seqNum == choice->seq)) {
            const auto history = inst->predictionTransaction.lock();
            const bool compare_again =
                (history && history->valid && history->noTargetTaken) ||
                notice.predictionVersion != inst->predictionVersion;
            if (!compare_again || (*notice.target == inst->readPredTarg() &&
                                   notice.taken == inst->readPredTaken()))
                continue;
        }
        choice = Recovery{inst->seqNum, inst, notice.target.get(), notice.taken,
                          false, RecoveryCause::Branch, std::nullopt};
    }
    if (choice && choice->target && commitStatus[tid] != TrapPending &&
        choice->seq <= youngestSeqNum[tid])
        applyRecovery(tid, *choice);
}

void
Commit::applyRecovery(ThreadID tid, const Recovery &choice)
{
    const auto &recoveryInst = choice.inst;
    const auto *recoveryTarget = choice.target;
    const bool predictionCorrection = choice.correction.has_value();
    if (recoveryInst) {
        DPRINTF(Commit,
            "[tid:%i] Squashing due to branch mispred "
            "PC:%#x [sn:%llu]\n",
            tid,
            recoveryInst->pcState().instAddr(), choice.seq);
    } else {
        DPRINTF(Commit,
            "[tid:%i] Squashing due to order violation [sn:%llu]\n",
            tid, choice.seq);
    }

    DPRINTF(Commit, "[tid:%i] Redirecting to PC %#x\n",
            tid, *recoveryTarget);

    commitStatus[tid] = ROBSquashing;

    // If we want to include the squashing instruction in the squash,
    // then use one older sequence number.
    const InstSeqNum cause_seq = choice.seq;
    DynInstPtr oracle_cause_inst = recoveryInst;
    if (!oracle_cause_inst) {
        oracle_cause_inst = rob->findInst(tid, cause_seq);
    }
    InstSeqNum squashed_inst = cause_seq;
    std::unique_ptr<PCStateBase> redirect_pc(recoveryTarget->clone());

    if (choice.include) {
        squashed_inst--;
        auto preceding = rob->findInst(tid, squashed_inst);
        if (preceding && preceding->stackSync) --squashed_inst;
    }

    if (oracle_cause_inst && oracle_cause_inst->allocationGroup &&
        (choice.include ||
         squashed_inst < oracle_cause_inst->allocationGroup->end)) {
        // Recovery cannot preserve half of a shared allocation unit.
        // Re-fetch the architectural instruction from its first op.
        const auto group = oracle_cause_inst->allocationGroup;
        if (recoveryInst && recoveryInst->isControl()) {
            auto &info = toIEW->commitInfo[tid];
            info.replayBranch = true;
            info.replayBranchPC = oracle_cause_inst->pcState().instAddr();
            info.replayBranchTaken = choice.taken ||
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
        recoveryInst ? RecoveryCause::Branch : choice.cause;
    const bool confirmed_branch_mispredict = recoveryInst &&
        cause == RecoveryCause::Branch &&
        recoveryInst->executionBranchMispredicted;
    cpu->recoveryStats.accept(tid, cause_seq, cause);
    const bool known_speculation = confirmed_branch_mispredict ||
        (cause != RecoveryCause::Branch &&
         cause != RecoveryCause::FrontendBranch &&
         cause != RecoveryCause::UnknownBranch &&
         cause != RecoveryCause::Microcode &&
         cause != RecoveryCause::None);

    // All younger instructions will be squashed. Set the sequence
    // number as the youngest instruction in the ROB.
    youngestSeqNum[tid] = squashed_inst;

    auto &redirect = toIEW->commitInfo[tid];
    // A confirmed branch error or a machine clear restores the
    // speculative allocator. A frontend-only correction does not.
    redirect.restoreAllocator = known_speculation;
    redirect.directionMiss = confirmed_branch_mispredict &&
        recoveryInst->executionBranchResolved &&
        recoveryInst->executionBranchTaken != recoveryInst->readPredTaken() &&
        (recoveryInst->macroop ? recoveryInst->macroop :
            recoveryInst->staticInst)->isArchitecturalConditionalBranch();
    redirect.revokedGroups = rob->squash(squashed_inst, tid);
    if (cpu->frontend)
        revokeRenameAfter(tid, squashed_inst);
    changedROBNumEntries[tid] = true;

    redirect.doneSeqNum = squashed_inst;
    redirect.squash = true;
    redirect.robSquashing = true;
    redirect.mispredictInst = recoveryInst;
    redirect.branchTaken = choice.taken ||
        (recoveryInst && recoveryInst->isUncondCtrl());
    redirect.predictionCorrection = predictionCorrection;
    redirect.lateActualCorrection = lateActualCorrection;
    redirect.squashInst = rob->findInst(tid, squashed_inst);
    if (recoveryInst && !predictionCorrection &&
        (!lateActualCorrection || recoveryInst->executionBranchMispredicted))
        ++stats.branchMispredicts;

    if (predictionCorrection && recoveryInst &&
        squashed_inst >= recoveryInst->seqNum) {
        recoveryInst->setPredTarg(*recoveryTarget);
        recoveryInst->setPredTaken(choice.taken);
        recoveryInst->predictionVersion = *choice.correction;
    }
    auto &pending = lateCorrections[tid];
    if (!pending.empty() && pending.front().inst->seqNum == cause_seq)
        pending.pop_front();

    set(redirect.pc, *redirect_pc);
}

void
Commit::publish()
{
    // The inbox still expires on a quiesced thread. Retain ready results
    // without retiring instructions until the context is active again.
    if (activeThreads->empty()) {
        markCompletedInsts();
        return;
    }
    for (ThreadID tid : *activeThreads) {
        auto &signal = toIEW->commitInfo[tid];
        const bool changed = changedROBNumEntries[tid];
        if (changed) {
            changedROBNumEntries[tid] = false;
            checkEmptyROB[tid] = rob->isEmpty(tid);
        }
        // A store retired on this edge has not yet reached the SQ. Never
        // grant a serializing successor that provisional empty credit.
        const bool drained = checkEmptyROB[tid] && rob->isEmpty(tid) &&
            !committedStores[tid] && !iewStage->hasStoresToWB(tid);
        if (changed || drained) {
            signal.usedROB = true;
            signal.freeROBEntries = rob->numFreeEntries(tid);
            wroteFeedback = true;
        }
        if (drained) {
            checkEmptyROB[tid] = false;
            signal.emptyROB = true;
        }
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

bool
Commit::takePendingInterrupt()
{
    const bool transactional = executingHtmTransaction(0);
    if (transactional)
        cpu->clearInterrupts(0);
    if (transactional || !cpu->checkInterrupts(0)) {
        toIEW->commitInfo[0].clearInterrupt = true;
        interrupt = NoFault;
        avoidQuiesceLiveLock = true;
        return false;
    }
    if (interruptShadow || !canHandleInterrupts || !cpu->instListEmpty())
        return false;
    acceptInterrupt();
    return true;
}

bool
Commit::canRetireGroup(ThreadID tid, const DynInstPtr &head, unsigned used)
{
    if (!lateCorrections[tid].empty()) {
        const auto cause = lateCorrections[tid].front().inst->seqNum;
        const auto &group = head->allocationGroup;
        if (head->seqNum == cause ||
            (group && group->leader <= cause && cause <= group->end))
            return false;
    }
    if (used + head->retirementGroupSlots() > commitWidth)
        return false;

    // Check the group before its first member consumes a slot. Permission,
    // stale code and faults must still reach commitHead even when a later
    // member of the same instruction cannot produce a value.
    if (head->retirementGroupEnd() || head->staleCode ||
        !head->isExecuted() || head->getFault() != NoFault)
        return true;
    bool fault_ready = false;
    return rob->retirementGroupReady(head, fault_ready) || fault_ready;
}

void
Commit::finishRetirement(ThreadID tid, const DynInstPtr &head_inst)
{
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
    cpu->recordRetiredUops(head_inst);
    cpu->recordBranchRetirement(head_inst);
    cpu->recordMemoryRetirement(head_inst);
    cpu->commitStats[tid]
        ->committedInstType[head_inst->opClass()]++;
    ppCommit->notify(head_inst);
    cpu->releaseMemoryRetirement(head_inst);

    if (head_inst->isHtmStart())
        htmStarts[tid]++;

    if (head_inst->inHtmTransactionalState()) {
        assert(executingHtmTransaction(tid));
    } else {
        assert(!executingHtmTransaction(tid));
    }

    if (head_inst->isHtmStop())
        htmStops[tid]++;

    changedROBNumEntries[tid] = true;

    // Set the doneSeqNum to the youngest committed instruction.
    toIEW->commitInfo[tid].doneSeqNum = head_inst->seqNum;
    if (head_inst->holdsRenameAtFence() &&
        !(cpu->frontend && head_inst->staticInst->isArchitecturalLfence()))
        toIEW->commitInfo[tid].releasedRenameFence =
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

    if (tid == 0 && FullSystem && !head_inst->notAnInst() &&
        (!head_inst->isMicroop() || head_inst->isLastMicroop())) {
        interruptShadow = head_inst->numDestRegs(MiscRegClass) &&
            head_inst->staticInst->opensInterruptShadow(cpu->tcBase(tid));
        if (interruptShadow)
            ++stats.interruptShadows;
    }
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
    if (!cpu->machineClearStats.pendingReturns[tid].empty() &&
        head_inst->isLastMicroop() && head_inst->macroop &&
        !head_inst->notAnInst()) {
        cpu->machineClearStats.retire(tid, *head_inst->macroop,
                                     pc[tid]->instAddr(), cpu->inUserMode(tid));
    }
    ppCommitPCAdvanced->notify(head_inst);

    lastCommitedSeqNum[tid] = head_inst->seqNum;
}

bool
Commit::servicePCEvents(ThreadID tid)
{
    assert(!thread[tid]->noSquashFromTC && !thread[tid]->trapPending);
    bool redirected = false;
    for (;;) {
        const Addr oldpc = pc[tid]->instAddr();
        thread[tid]->pcEventQueue.service(oldpc, thread[tid]->getTC());
        if (oldpc == pc[tid]->instAddr())
            return redirected;
        redirected = true;
    }
}

void
Commit::retire()
{
    unsigned num_committed = 0;
    ThreadID drained = InvalidThreadID;
    ThreadID follow_thread = InvalidThreadID;
    while (num_committed < commitWidth || follow_thread != InvalidThreadID) {
        const ThreadID tid = follow_thread != InvalidThreadID ?
            follow_thread : getCommittingThread();
        if (interrupt != NoFault && takePendingInterrupt())
            break;
        if (tid == InvalidThreadID || !rob->isHeadReady(tid))
            break;

        // Hold a reference across retireHead and the commit probes.
        const DynInstPtr head_inst = rob->readHeadInst(tid);
        if (head_inst->isSquashed()) {
            rob->retireHead(tid);
            follow_thread = InvalidThreadID;
            ++stats.commitSquashedInsts;
            ppSquash->notify(head_inst);
            cpu->releaseMemoryRetirement(head_inst, true);
            changedROBNumEntries[tid] = true;
            continue;
        }
        if (!canRetireGroup(tid, head_inst, num_committed))
            break;
        // Internal control can retire during otherwise idle portions of
        // the REP sequence. Keep the final ISA member until all its work
        // has passed through the retirement ports.
        if (head_inst->isLastMicroop() &&
            cpu->pendingRetirement[tid].repControl &&
            follow_thread == InvalidThreadID)
            break;

        panic_if(head_inst->noCapableFU() && head_inst->getFault() == NoFault,
                 "No functional unit for [sn:%llu] op_class: %s",
                 head_inst->seqNum, enums::OpClassStrings[head_inst->opClass()]);
        set(pc[tid], head_inst->pcState());
        // Observe the previous committed map, including syscall return values.
        ppPreCommit->notify(head_inst);
        // Adjacent internal barriers and the prepared read may use the
        // same drained edge. No intervening store can have committed.
        if (!commitHead(head_inst, num_committed, drained == tid))
            break;
        drained = head_inst->isInternalLockedBarrier() ? tid : InvalidThreadID;

        const bool direction = cpu->frontend && head_inst->changesStringDirection();
        num_committed += head_inst->retirementSlots();
        follow_thread = head_inst->retirementGroupEnd() ? InvalidThreadID : tid;
        finishRetirement(tid, head_inst);

        if (drainPending && pc[tid]->microPC() == 0 &&
            !interrupt && !thread[tid]->trapPending) {
            squashAfter(tid, head_inst);
            cpu->commitDrained(tid);
            drainImminent = true;
        } else if (head_inst->isSquashAfter()) {
            squashAfter(tid, head_inst);
        } else if (direction) {
            // DF is now committed. Restart younger string consumers
            // with the new direction, never re-execute the flag write.
            applyRecovery(tid, {head_inst->seqNum, nullptr, pc[tid].get(),
                                false, false, RecoveryCause::Direction,
                                std::nullopt});
            break;
        }
        if (head_inst->isMicroop() && !head_inst->isLastMicroop() &&
            head_inst->isDelayedCommit())
            continue;
        if (servicePCEvents(tid))
            break;
        if (!interruptShadow && !interrupt && avoidQuiesceLiveLock &&
            cpu->checkInterrupts(0)) {
            squashAfter(tid, head_inst);
            break;
        }
    }

    for (ThreadID tid = 0; tid < numThreads && num_committed < commitWidth;
         ++tid) {
        if (cpu->pendingRetirement[tid].repControl)
            num_committed += cpu->retireRepControl(tid, commitWidth - num_committed);
    }
    DPRINTF(CommitRate, "%i\n", num_committed);
    stats.numCommittedDist.sample(num_committed);
    if (num_committed == commitWidth)
        ++stats.commitEligibleSamples;
}

bool
Commit::headServiceReady(const DynInstPtr &head)
{
    assert(head->isNonSpeculative() || head->isStoreConditional() ||
           head->isReadBarrier() || head->isWriteBarrier() ||
           head->isAtomic() || (head->isLoad() && head->strictlyOrdered()));

    const auto root = (head->macroop ? head->macroop :
                       head->staticInst)->decodeCost.ordering;
    const bool timestamp =
        head->staticInst->decodeCost.ordering == OrderingForm::Timestamp;
    const bool lfence = head->staticInst->isArchitecturalLfence();
    // A preceding read blocks younger allocation until LFENCE reaches
    // ROB-head service. While service overlaps the next allocation, the
    // execution fence still prevents any younger instruction issuing.
    if (cpu->frontend && lfence && !head->completionNotBefore)
        toIEW->commitInfo[head->threadNumber].releasedRenameFence =
            head->seqNum;
    if (!lfence && !timestamp) {
        // Draining can seal an NT group. Do this only for an eligible
        // head, before starting its service delay. Across SFENCE ordinary
        // WB publication already preserves store order.
        const bool fence = root == OrderingForm::StoreFence ||
                           root == OrderingForm::FullFence;
        const bool store_order = cpu->frontend &&
            root == OrderingForm::StoreFence;
        // The non-speculative status read sees the retired FP exceptions.
        // The store itself still follows normal translation and TSO rules.
        const bool mxcsr_read = cpu->frontend && head->isNonSpeculative() &&
            !head->isMemRef() && head->isMxcsrStore() &&
            cpu->inUserMode(head->threadNumber);
        const bool local = !head->inHtmTransactionalState() &&
            (store_order || (!fence && head->allowsBufferedStores()));
        if (iewStage->ldstQueue.waitForStoreDrain(head->threadNumber, fence,
                                                local)) {
            if (mxcsr_read)
                ++stats.mxcsrDrainWaitCycles;
            return false;
        }
    }

    Cycles latency(0);
    if (timestamp)
        latency = orderedTimestampServiceCycles;
    else if (lfence)
        latency = head->followsFullFence ? Cycles(0) : lfenceServiceCycles;
    else if (head->isFullMemBarrier() && root == OrderingForm::FullFence)
        latency = fullFenceServiceCycles;

    const bool ordered = timestamp && cpu->frontend;
    if (!latency && !ordered)
        return true;
    if (!head->completionNotBefore)
        head->completionNotBefore = cpu->clockEdge(latency);
    const bool ready = ordered ?
        iewStage->instQueue.timestampReady(head->seqNum,
                                          head->completionNotBefore) :
        curTick() >= head->completionNotBefore;
    if (!ready)
        cpu->activityThisCycle();
    return ready;
}

void
Commit::handleHeadFault(const DynInstPtr &head, bool first)
{
    const ThreadID tid = head->threadNumber;
    Fault fault = head->staleCode ? std::make_shared<ReExec>() : head->getFault();
    if (fault && head->inHtmTransactionalState() &&
        !std::dynamic_pointer_cast<GenericHtmFailureFault>(fault)) {
        DPRINTF(HtmCpu, "%s - fault (%s) encountered within transaction"
                        " - converting to GenericHtmFailureFault\n",
                head->staticInst->getName(), fault->name());
        fault = std::make_shared<GenericHtmFailureFault>(
            head->getHtmTransactionUid(), HtmFailureFaultCause::EXCEPTION);
    }

    // Clear tentative accounting even when another instruction retired
    // this cycle. Only the first slot can drain stores and deliver a fault.
    cpu->discardMemoryRetirement(tid);
    cpu->discardBranchRetirement(tid);
    cpu->discardRetirement(tid, true);
    const bool replay = dynamic_cast<ReExec *>(fault.get()) != nullptr;
    const bool user = !replay && cpu->inUserMode(tid);
    if (!first)
        return;
    if (iewStage->ldstQueue.waitForStoreDrain(tid)) {
        if (user)
            ++stats.userFaultStoreWaitCycles;
        return;
    }
    if (auto dirty = std::dynamic_pointer_cast<X86ISA::DirtyPageReplay>(fault);
        dirty && !dirty->done) {
        if (!dirty->issued)
            dirty->walker->startDirty(cpu->tcBase(tid), dirty);
        return;
    }
    if (auto check = std::dynamic_pointer_cast<X86ISA::PendingDataFault>(fault)) {
        if (!check->issued)
            check->walker->confirmFault(cpu->tcBase(tid), head->seqNum, check);
        if (!check->result)
            return;
        const bool retry = dynamic_cast<ReExec *>(check->result.get());
        acceptFault(head, check->result, retry, user && !retry);
        return;
    }
    acceptFault(head, fault, replay, user);
}

bool
Commit::commitHead(const DynInstPtr &head, unsigned inst_num, bool drained)
{
    if (!head->isExecuted() && !head->staleCode) {
        const bool locked = cpu->frontend && !head->getFault() &&
            !head->inHtmTransactionalState() &&
            (head->isInternalLockedBarrier() || head->lockedAddressProbe);
        if ((inst_num && !(drained && locked)) || !headServiceReady(head))
            return false;

        if (locked && head->isInternalLockedBarrier()) {
            if (!iewStage->instQueue.completeLockedBarrier(head)) {
                cpu->activityThisCycle();
                return false;
            }
            ++stats.lockedBarrierCompletions;
        } else if (locked) {
            // The probe already owns its IQ dependency record. Grant it
            // locally like the internal barrier. Reissue still arbitrates
            // for a port, translates again and checks the line in Ruby.
            head->clearCanCommit();
            iewStage->instQueue.scheduleNonSpec(head->seqNum);
            cpu->activityThisCycle();
            return false;
        } else {
            // Authorize execution, leaving the instruction at the head.
            auto &signal = toIEW->commitInfo[head->threadNumber];
            signal.nonSpecSeqNum = head->seqNum;
            head->clearCanCommit();
            if (head->isLoad() && head->strictlyOrdered() &&
                !head->lockedAddressProbe) {
                signal.strictlyOrdered = true;
                signal.strictlyOrderedLoad = head;
            } else {
                ++stats.commitNonSpecStalls;
            }
            return false;
        }
    }
    if (head->lockedReadInvalid && !head->staleCode && !head->getFault()) {
        ++stats.lockedValueReplays;
        head->replayCause = RecoveryCause::Snoop;
        head->getFault() = std::make_shared<ReExec>();
    }
    // Older status updates, including those retired earlier on this
    // edge, are now visible. No part of this macro has retired yet.
    // Leave ReExec attached if fault delivery has to wait for drains.
    if (head->verifyMxcsr && !head->staleCode && !head->getFault()) {
        ++stats.mxcsrChecks;
        if (head->sampledMxcsr != cpu->readMiscRegNoEffect(
                X86ISA::misc_reg::Mxcsr, head->threadNumber)) {
            ++stats.mxcsrReplays;
            head->getFault() = std::make_shared<ReExec>();
        }
    }
    if (head->staleCode || head->getFault()) {
        handleHeadFault(head, inst_num == 0);
        return false;
    }
    const auto upc = head->pcState().microPC();
    if (isRomMicroPC(upc) && X86ISA::isLongModeEntry(upc) &&
        cpu->inUserMode(head->threadNumber)) {
        // invoke() installed t1 before the trap squash. This first
        // non-faulting ROM member consumes it before any rewrite.
        auto *tc = cpu->tcBase(head->threadNumber);
        const auto vector = tc->getReg(X86ISA::intRegMicro(1));
        const auto program = cpu->frontend ?
            exceptionProgram(vector) : std::nullopt;
        using State = InstructionQueue::AssistState;
        const auto state = program ?
            iewStage->instQueue.serviceAtHead(head, *program) : State::Done;
        if (!program || state == State::Start) {
            if (auto *mmu = dynamic_cast<X86ISA::MMU *>(tc->getMMUPtr())) {
                if (auto *walker = mmu->getDataWalker())
                    walker->beginPrivilegeEntry(vector == 14);
            }
        }
        if (state != State::Done) {
            cpu->activityThisCycle();
            return false;
        }
    }
    if (cpu->frontend && head->isFirstMicroop() && head->macroop &&
        head->macroop->usesMicrocodeService() &&
        X86ISA::spr::userSystemCall(*head->macroop) &&
        iewStage->instQueue.serviceAtHead(head, systemCallProgram()) !=
            InstructionQueue::AssistState::Done) {
        cpu->activityThisCycle();
        return false;
    }
    if (head->divideAssist != StaticInst::DivideAssist::None) {
        // Preserve the completed DIVSD and its uncommitted MXCSR update.
        // Recover after it once. Re-executing the same divide on a generic
        // replay would re-detect its unchanged operands indefinitely.
        using State = InstructionQueue::AssistState;
        const bool tiny =
            head->divideAssist == StaticInst::DivideAssist::Underflow;
        const auto state = iewStage->instQueue.serviceAtHead(
            head, divideAssistProgram(tiny));
        if (state == State::Start) {
            assert(!head->allocationGroup ||
                   head->allocationGroup->end == head->seqNum);
            std::unique_ptr<PCStateBase> next(head->pcState().clone());
            head->staticInst->advancePC(*next);
            applyRecovery(head->threadNumber,
                {head->seqNum, nullptr, next.get(), false, false,
                 RecoveryCause::OtherMachine, std::nullopt});
            ++cpu->assistStats.FP;
        }
        if (state != State::Done) {
            cpu->activityThisCycle();
            return false;
        }
    }
    if (cpu->frontend && head->isLastMicroop() && head->macroop &&
        head->macroop->isArchitecturalFarBranch()) {
        using Return = X86ISA::spr::UserReturn;
        const auto path = X86ISA::spr::userReturn(*head->macroop);
        if (path != Return::None) {
            const auto program = farReturnProgram(path == Return::Interrupt);
            if (iewStage->instQueue.serviceAtHead(head, program) !=
                    InstructionQueue::AssistState::Done) {
                cpu->activityThisCycle();
                return false;
            }
            cpu->frontend->returned(head->seqNum);
        }
    }
    if (!head->isStore())
        head->setCompleted();
    commitState(head);
    return true;
}

void
Commit::acceptFault(const DynInstPtr &head_inst, Fault inst_fault,
                    bool is_reexecution, bool user_fault)
{
    const auto tid = head_inst->threadNumber;
    head_inst->setCompleted();

    if (!is_reexecution) {
        if (tid == 0)
            interruptShadow = false;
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
        // A code write can change the length and the micro-op sequence.
        // ReExec preserves the commit PC, so retry from an undecoded
        // architectural address. Ordinary data replays retain their uPC.
        if (head_inst->staleCode)
            pc[tid]->set(head_inst->pcState().instAddr());
        cpu->recoveryStats.accept(tid, head_inst->seqNum, cause);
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
    generateTrapEvent(tid, inst_fault, user_fault);
}

void
Commit::commitState(const DynInstPtr &head_inst)
{
    const auto tid = head_inst->threadNumber;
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
        if (head_inst->stackTrackedWrite || head_inst->stackSync)
            cpu->stackEngine->retire(tid, head_inst->seqNum);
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
Commit::admitReservations()
{
    // Consume every member of Rename's allocation group, even zero-cost
    // followers arriving during an active ROB sweep.
    for (int i = 0; i < fromRename->size; ++i) {
        const auto &inst = fromRename->insts[i];
        const auto tid = inst->threadNumber;
        if (inst->isSquashed() || commitStatus[tid] == TrapPending) {
            inst->setSquashed();
            rob->cancelReservation(inst);
            iewStage->instQueue.cancelReservation(inst);
            continue;
        }
        rob->insertInst(inst);
        changedROBNumEntries[tid] = true;
        youngestSeqNum[tid] = inst->seqNum;
        assert(rob->getThreadEntries(tid) <= rob->getMaxEntries(tid));
    }
}

void
Commit::markCompletedInsts()
{
    // Grab completed insts out of the IEW instruction queue, and mark
    // instructions completed within the ROB.
    for (const auto &inst : fromIEW->insts) {
        assert(inst);
        if (!inst->isSquashed()) {
            DPRINTF(Commit, "[tid:%i] Marking PC %s, [sn:%llu] ready "
                    "within ROB.\n",
                    inst->threadNumber, inst->pcState(), inst->seqNum);

            // Mark the instruction as ready to commit.
            if (inst->loadValueWritten && inst->loadCompleted == MaxTick)
                inst->loadCompleted = curTick();
            inst->setCanCommit();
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
