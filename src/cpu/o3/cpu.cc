/*
 * Copyright (c) 2011-2012, 2014, 2016, 2017, 2019-2020, 2024 Arm Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
 * Copyright (c) 2022-2023 The University of Edinburgh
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
 * Copyright (c) 2004-2006 The Regents of The University of Michigan
 * Copyright (c) 2011 Regents of the University of California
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

#include "mem/functional_mmu_controls.hh"
#include "cpu/o3/cpu.hh"

#include <algorithm>
#include <utility>

#include "cpu/activity.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/checker/thread_context.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/edge_timing.hh"
#include "cpu/o3/zero_idiom.hh"
#include "cpu/o3/stack_engine.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/mmu.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/ordering.hh"
#include "cpu/o3/sml/core_edge.hh"
#include "cpu/o3/thread_context.hh"
#include "cpu/simple_thread.hh"
#include "cpu/thread_context.hh"
#include "debug/Activity.hh"
#include "debug/Fetch.hh"
#include "debug/Drain.hh"
#include "debug/O3CPU.hh"
#include "debug/Quiesce.hh"
#include "debug/StackEngine.hh"
#include "enums/MemoryMode.hh"
#include "sim/cur_tick.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"
#include "sim/stat_control.hh"
#include "sim/system.hh"

namespace gem5
{

struct BaseCPUParams;

namespace o3
{

void
removeCommThreadInsts(ThreadID tid, IEWStruct &comm)
{
    auto last = std::remove_if(comm.insts.begin(), comm.insts.end(),
        [tid](const auto &inst) {
            return inst && inst->threadNumber == tid;
        });
    comm.insts.erase(last, comm.insts.end());
    comm.size = comm.insts.size();
}

struct CPU::EdgeActions
{
    CPU &cpu;

    void begin() { cpu.beginEdge(); }
    void receive()
    {
        cpu.commit.receiveTraps();
        cpu.iew.receiveRedirects();
        cpu.iew.ldstQueue.openPorts();
    }
    bool component() const { return cpu.frontend != nullptr; }
    void predict() { cpu.bac.offerTargets(); }
    void observeFetch() { cpu.fetch.receiveSignals(); }
    void supply() { cpu.fetch.supplyRename(); }
    void fetch() { cpu.fetch.requestBytes(); }
    void decode() { cpu.decode.offerDecoded(); }
    void allocate() { cpu.rename.allocate(); }
    void memory() { cpu.iew.ldstQueue.serviceReturns(); }
    bool executionDue() const
    {
        return cpu.iew.instQueue.nextExecutionDeadline() <= curTick();
    }
    void deliver() { cpu.iew.instQueue.deliver(); }
    void dispatch() { cpu.iew.dispatchFromRename(); }
    bool hasExecution() const { return cpu.iew.instQueue.readyCount() != 0; }
    void execute() { cpu.iew.executeInsts(); }
    void loads() { cpu.iew.ldstQueue.serviceLoads(); }
    void publish() { cpu.iew.writebackInsts(); }
    bool canSelect() const { return cpu.iew.instQueue.selectionReady(); }
    void select() { cpu.iew.instQueue.scheduleReadyInsts(); }
    void noIssue() { cpu.iew.instQueue.noIssue(); }
    void validate()
    {
        cpu.iqSelectionFinishedAt = curTick();
        cpu.iew.instQueue.validateReads();
    }
    void stores() { cpu.iew.ldstQueue.writebackStores(); }
    void returnCredits() { cpu.iew.finishCycle(); }
    bool active() const { return !cpu.activeThreads.empty(); }
    void redirect() { cpu.commit.resolveRedirects(); }
    void retire() { cpu.commit.retire(); }
    void complete()
    {
        cpu.commit.publish();
        for (ThreadID tid = 0; tid < cpu.numThreads; ++tid)
            cpu.uopsRetiredStats.sample(tid, uint64_t(cpu.curCycle()));
    }
    void settle() { cpu.settleEdge(); }
    bool timed() const { return cpu.nextEdge != MaxTick; }
    void arm() { cpu.arrangeEdge(); }
};

void
CPU::recordFrontendDelivery(const FrontendDeliveryInfo &record,
                            unsigned units, uint64_t cycle)
{
    recordFrontendDelivery(record.source, units, cycle);
    if (record.source == FrontendSource::Microcode) {
        const auto &inst = record.macroop ? record.macroop : record.instruction;
        if (inst->hasKnownMicrocodeIdentity() ||
            sequenced(orderingForm(*this, *inst)))
            idqStats.knownMicrocodeUnits += units;
        else
            idqStats.inferredMicrocodeUnits += units;
    }
}

void
CPU::tick()
{
    EdgeActions actions{*this};
    runCoreEdge(actions);
}

CPU::CPU(const BaseO3CPUParams &params)
    : BaseCPU(params), tmaEnabled(params.numThreads == 1),
      pauseServiceCycles(params.commit->params().pauseServiceCycles),
      mmu(params.mmu),
      tickEvent([this] { tick(); }, "O3CPU tick", false,
                Event::CPU_Tick_Pri),
      pipelineWakeEvent([this] { wakePipeline(true); },
                        "O3 clock change", false, Event::CPU_Tick_Pri - 1),
      threadExitEvent([this] { exitThreads(); }, "O3CPU exit threads", false,
                      Event::CPU_Exit_Pri),
#ifndef NDEBUG
      instcount(0),
#endif
      removeInstsThisCycle(false),
      bac(this, params),
      ftq(this, params),
      fetch(this, params),
      decode(this, params),
      rename(this, params),
      iew(this, params),
      commit(this, params),

      regFile(this, params.numPhysIntRegs, params.numPhysFloatRegs,
              params.numPhysVecRegs, params.numPhysVecPredRegs,
              params.numPhysMatRegs, params.numPhysCCRegs,
              params.isa[0]->regClasses()),

      freeList(name() + ".freelist", &regFile,
               params.rename->params().numPhysFloatRegEntries,
               params.rename->params().numPhysFloatWideEntries,
               params.rename->params().numPhysIntRegEntries),

      rob(this, params),

      scoreboard(name() + ".scoreboard", regFile.totalNumPhysRegs()),

      isa(numThreads, NULL),

      activityRec(name(), NumStages, params.backComSize + params.forwardComSize,
                  params.activity),

      globalSeqNum(params.stackEngine ? 2 : 1),
      stackRspShadow(numThreads, 0), stackRspPending(numThreads, false),
      globalFTSeqNum(1),
      system(params.system),
      lastRunningCycle(curCycle()),
      cpuStats(this),
      unhaltedClockStats(this),
      machineClearStats(this), recoveryStats(this),
      tmaStats(this, params.rename->params().width),
      branchInstStats(this), branchMispStats(this), instRetiredStats(this), misc2RetiredStats(this),
      memoryUopRetiredStats(this),
      frontendRetiredStats(this), decodeStats(this),
      icacheDataStats(this, "ICACHE_DATA"), icacheTagStats(this, "ICACHE_TAG"),
      loadBlockedStats(this),
      baClearStats(this),
      softwarePrefetchStats(this), fpArithmeticStats(this), fpDispatchedStats(this),
      integerVectorRetiredStats(this),
      uopsRetiredStats(this), idqStats(this),
      uopsIssuedStats(this), uopsExecutedStats(this), cycleActivityStats(this),
      ferrerCoherenceStats(this),
      uopsDispatchedStats(this), rsStats(this), executionActivityStats(this),
      dividerStats(this), moveEliminationStats(this),
      memoryInstRetiredStats(this), memoryLoadRetiredStats(this),
      memoryLoadL3HitRetiredStats(this), memoryLoadL3MissRetiredStats(this),
      memoryLoadCompletedStats(this)
{
    fatal_if(FullSystem && params.numThreads > 1,
            "SMT is not supported in O3 in full system mode currently.");
    constexpr auto pause_member = orderingDemand(OrderingForm::Pause, true, 1);
    fatal_if(pauseServiceCycles &&
             (params.rename->params().width < pause_member.allocationUnits ||
              params.commit->params().width < pause_member.retirementUnits),
             "Insufficient rename or commit width for SPR PAUSE service");
    fatal_if(params.frontend &&
             (params.commitToFetchDelay != Cycles(1) ||
              params.commitToRenameDelay != Cycles(1)),
             "SPR requires next-edge commit feedback to Fetch and Rename");
    fatal_if(params.frontend &&
             (!params.executionPorts || params.rename->params().width < 5 ||
              params.commit->params().width < 5),
             "Ordering service requires integer ports and five slots at "
             "rename and retirement");
    resultForwarding = params.resultForwarding;
    zeroIdiom = params.zeroIdiom;
    stackEngine = params.stackEngine;
    if (stackEngine) stackEngine->configure(params.numThreads);
    frontend = params.frontend;
    if (frontend) frontend->attachCPU(this);
    if (frontend) {
        frontend->configure(params.numThreads, params.rename->params().width, cacheLineSize());
        auto *x86_mmu = dynamic_cast<X86ISA::MMU *>(mmu);
        fatal_if(!x86_mmu, "Component frontend requires an x86 MMU");
        x86_mmu->onInstructionCodeInvalidation(
            [this] { fetch.invalidateTranslations(); });
        x86_mmu->onInstructionReplacement(
            [this](Addr page, unsigned shift) {
                frontend->replaceTranslation(page, shift);
            });
    }

    fatal_if(!FullSystem && params.numThreads < params.workload.size(),
            "More workload items (%d) than threads (%d) on CPU %s.",
            params.workload.size(), params.numThreads, name());

    if (!params.switched_out) {
        _status = Running;
    } else {
        _status = SwitchedOut;
    }

    if (params.checker) {
        BaseCPU *temp_checker = params.checker;
        checker = dynamic_cast<Checker<DynInstPtr> *>(temp_checker);
        checker->setIcachePort(&fetch.getInstPort());
        checker->setSystem(params.system);
    } else {
        checker = NULL;
    }

    if (!FullSystem) {
        thread.resize(numThreads);
        tids.resize(numThreads);
    }

    // The stages also need their CPU pointer setup.  However this
    // must be done at the upper level CPU because they have pointers
    // to the upper level CPU, and not this CPU.

    // Set up Pointers to the activeThreads list for each stage
    bac.setActiveThreads(&activeThreads);
    fetch.setActiveThreads(&activeThreads);
    decode.setActiveThreads(&activeThreads);
    rename.setActiveThreads(&activeThreads);
    iew.setActiveThreads(&activeThreads);
    commit.setActiveThreads(&activeThreads);

    // Connect each feedback receiver at its configured delay.
    bac.setFeedback(&feedback);
    fetch.setFeedback(&feedback);
    decode.setFeedback(&feedback);
    rename.setFeedback(&feedback);
    iew.setFeedback(&feedback);
    commit.setFeedback(&feedback);

    // Also setup each of the stages' queues.
    bac.setFetchTargetQueue(&ftq);
    fetch.setBACandFTQPtr(&bac, &ftq);
    fetch.setFetchQueue(&fetchQueue);
    decode.setFetchQueue(&fetchQueue);
    commit.setFetchQueue(&fetchQueue);
    decode.setDecodeQueue(&decodeQueue);
    fetch.setRenameQueue(&decodeQueue);
    rename.setDecodeQueue(&decodeQueue);
    rename.setRenameQueue(&renameQueue);
    iew.setRenameQueue(&renameQueue);
    iew.setIEWQueue(&iewQueue);
    bac.setIEWQueue(&iewQueue);
    commit.setIEWQueue(&iewQueue);
    commit.setRenameQueue(&renameQueue);

    commit.setIEWStage(&iew);
    rename.setIEWStage(&iew);
    rename.setCommitStage(&commit);

    ThreadID active_threads;
    if (FullSystem) {
        active_threads = 1;
    } else {
        active_threads = params.workload.size();

        if (active_threads > MaxThreads) {
            panic("Workload Size too large. Increase the 'MaxThreads' "
                  "constant in cpu/o3/limits.hh or edit your workload size.");
        }
    }

    // Make Sure That this a Valid Architeture
    assert(numThreads);
    const auto &regClasses = params.isa[0]->regClasses();

    panic_if(params.numPhysIntRegs <=
            numThreads * regClasses.at(IntRegClass)->numRegs() &&
            regClasses.at(IntRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysIntRegs\n");
    panic_if(params.numPhysFloatRegs <=
            numThreads * regClasses.at(FloatRegClass)->numRegs() &&
            regClasses.at(FloatRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysFloatRegs\n");
    panic_if(params.numPhysVecRegs <=
            numThreads * regClasses.at(VecRegClass)->numRegs() &&
            regClasses.at(VecRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysVecRegs\n");
    panic_if(params.numPhysVecPredRegs <=
            numThreads * regClasses.at(VecPredRegClass)->numRegs() &&
            regClasses.at(VecPredRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysVecPredRegs\n");
    panic_if(params.numPhysMatRegs <=
            numThreads * regClasses.at(MatRegClass)->numRegs() &&
            regClasses.at(MatRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysMatRegs\n");
    panic_if(params.numPhysCCRegs <=
            numThreads * regClasses.at(CCRegClass)->numRegs() &&
            regClasses.at(CCRegClass)->numRegs() != 0,
            "Not enough physical registers, consider increasing "
            "numPhysCCRegs\n");

    // Just make this a warning and go ahead anyway, to keep from having to
    // add checks everywhere.
    warn_if(regClasses.at(CCRegClass)->numRegs() == 0 &&
            params.numPhysCCRegs != 0,
            "Non-zero number of physical CC regs specified, even though\n"
            "    ISA does not use them.");

    rename.setScoreboard(&scoreboard);
    iew.setScoreboard(&scoreboard);

    // Setup the rename map for whichever stages need it.
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        isa[tid] = params.isa[tid];
        commitRenameMap[tid].init(regClasses, &regFile, &freeList);
        renameMap[tid].init(regClasses, &regFile, &freeList);
    }

    // Initialize rename map to assign physical registers to the
    // architectural registers for active threads only.
    for (ThreadID tid = 0; tid < active_threads; tid++) {
        for (auto type = (RegClassType)0; type <= CCRegClass;
                type = (RegClassType)(type + 1)) {
            PhysRegIdPtr previous = nullptr;
            RegIndex previous_group = 0;
            for (auto &id: *regClasses.at(type)) {
                // Note that we can't use the rename() method because we don't
                // want special treatment for the zero register at this point
                const auto group = id.regClass().regAllocationGroup(id);
                auto peer = type == FloatRegClass && group == previous_group ?
                    previous : nullptr;
                PhysRegIdPtr phys_reg = freeList.getReg(
                    type, peer, !id.regClass().isFunctional(id));
                renameMap[tid].setEntry(id, phys_reg);
                commitRenameMap[tid].setEntry(id, phys_reg);
                // Initial architectural values are ready before execution,
                // just like mappings installed by insertThread().
                scoreboard.setReg(phys_reg);
                previous = phys_reg;
                previous_group = group;
            }
        }
    }

    rename.setRenameMap(renameMap);
    commit.setRenameMap(commitRenameMap);
    rename.setFreeList(&freeList);

    // Setup the ROB for whichever stages need it.
    commit.setROB(&rob);

    lastActivatedCycle = 0;

    DPRINTF(O3CPU, "Creating O3CPU object.\n");

    // Setup any thread state.
    thread.resize(numThreads);

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (FullSystem) {
            // SMT is not supported in FS mode yet.
            assert(numThreads == 1);
            thread[tid] = new ThreadState(this, 0, NULL);
        } else {
            if (tid < params.workload.size()) {
                DPRINTF(O3CPU, "Workload[%i] process is %#x", tid,
                        thread[tid]);
                thread[tid] = new ThreadState(this, tid, params.workload[tid]);
            } else {
                //Allocate Empty thread so M5 can use later
                //when scheduling threads to CPU
                Process* dummy_proc = NULL;

                thread[tid] = new ThreadState(this, tid, dummy_proc);
            }
        }

        gem5::ThreadContext *tc;

        // Setup the TC that will serve as the interface to the threads/CPU.
        auto *o3_tc = new ThreadContext;

        tc = o3_tc;

        // If we're using a checker, then the TC should be the
        // CheckerThreadContext.
        if (params.checker) {
            tc = new CheckerThreadContext<ThreadContext>(o3_tc, checker);
        }

        o3_tc->cpu = this;
        o3_tc->thread = thread[tid];

        // Give the thread the TC.
        thread[tid]->tc = tc;

        // Add the TC to the CPU's list of TC's.
        threadContexts.push_back(tc);
        functional_arch::bindObserver(tc, &archObservers[tid]);
    }

    // O3CPU always requires an interrupt controller.
    if (!params.switched_out && interrupts.empty()) {
        fatal("O3CPU %s has no interrupt controller.\n"
              "Ensure createInterruptController() is called.\n", name());
    }
}

CPU::~CPU()
{
    for (ThreadID tid = 0; tid < threadContexts.size(); ++tid)
        functional_arch::unbindObserver(threadContexts[tid], &archObservers[tid]);
}

void
CPU::completeInternalLoadValue(const DynInstPtr &inst)
{
    auto &value = *inst->internalLoadValue;
    if (inst->staticInst->isFirstMicroop())
        value.producerComplete = true;
    else
        value.consumerComplete = true;
    if (value.producerComplete && value.consumerComplete) {
        if (auto reg = std::exchange(value.reg, nullptr))
            freeList.addReg(reg);
    }
}

void
CPU::regProbePoints()
{
    BaseCPU::regProbePoints();

    ppInstAccessComplete = new ProbePointArg<PacketPtr>(
            getProbeManager(), "InstAccessComplete");
    ppDataAccessComplete = new ProbePointArg<
        std::pair<DynInstPtr, PacketPtr>>(
                getProbeManager(), "DataAccessComplete");

    ftq.regProbePoints();
    bac.regProbePoints();
    fetch.regProbePoints();
    rename.regProbePoints();
    iew.regProbePoints();
    commit.regProbePoints();
}

bool
CPU::hasPendingCodeWrite(ThreadID tid, Addr physical_block)
{
    return iew.hasPendingCodeWrite(tid, physical_block);
}

void
CPU::noteCodeWrite(ThreadID tid, InstSeqNum after, Addr physical_block)
{
    // Future code fetches still check every older in-flight store. This
    // filter applies only to already translated code in this CPU.
    if (frontend && !frontend->mayContainCode(physical_block))
        return;
    bool matched = fetch.markCodeWrite(tid, after, physical_block);
    // Fetch appends in sequence order; StackSync is inserted immediately
    // before its following instruction. Older records cannot be marked.
    for (auto *inst = flightTail; inst; inst = inst->flightPrev) {
        if (inst->seqNum <= after)
            break;
        matched |= inst->markCodeWrite(tid, after, physical_block);
    }
    if (matched) {
        DPRINTF(Fetch, "[tid:%i] Code write line %#x after [sn:%llu] "
                "marked younger fetched instructions for replay\n",
                tid, physical_block, after);
        fetch.invalidateCode(physical_block);
        wakeCPU();
        activityThisCycle();
    }
}

CPU::CPUStats::CPUStats(CPU *cpu)
    : statistics::Group(cpu),
      ADD_STAT(timesIdled, statistics::units::Count::get(),
               "Number of times that the entire CPU went into an idle state "
               "and unscheduled itself"),
      ADD_STAT(skippedCycles, statistics::units::Cycle::get(),
               "Active cycles accounted without a core callback"),
      ADD_STAT(externalWaits, statistics::units::Count::get(),
               "Core waits with no internal deadline"),
      ADD_STAT(earlyWakeups, statistics::units::Count::get(),
               "External wakeups advancing the scheduled edge"),
      ADD_STAT(idleCycles, statistics::units::Cycle::get(),
               "Total number of cycles that the CPU has spent unscheduled due "
               "to idling"),
      ADD_STAT(quiesceCycles, statistics::units::Cycle::get(),
               "Total number of cycles that CPU has spent quiesced or waiting "
               "for an interrupt")
{
    // Register any of the O3CPU's stats here.
    timesIdled
        .prereq(timesIdled);

    idleCycles
        .prereq(idleCycles);

    quiesceCycles
        .prereq(quiesceCycles);
}

void
IEWStruct::clearThread(ThreadID tid)
{
    mispredictInst[tid] = nullptr;
    mispredPC[tid] = 0;
    squashedSeqNum[tid] = 0;
    pc[tid].reset();
    squash[tid] = branchMispredict[tid] = false;
    branchTaken[tid] = includeSquashInst[tid] = false;
    recoveryCause[tid] = RecoveryCause::None;
}

void
TimeStruct::clearThread(ThreadID tid)
{
    fetchInfo[tid] = {};
    bacInfo[tid] = {};
    decodeInfo[tid] = {};
    renameInfo[tid] = {};
    iewInfo[tid] = {};
    commitInfo[tid] = {};
    decodeBlock[tid] = decodeUnblock[tid] = false;
    renameBlock[tid] = renameUnblock[tid] = false;
    iewBlock[tid] = iewUnblock[tid] = false;
}

void
CPU::beginEdge()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        if (auto *observer = archObservers[tid]) observer->executed();
    DPRINTF(O3CPU, "\n\nO3CPU: Ticking main, O3CPU.\n");
    assert(!switchedOut());
    assert(drainState() != DrainState::Drained);
    panic_if(tickInProgress, "Reentrant O3 edge");
    tickInProgress = true;
    const uint64_t now = curCycle();
    if (parked) {
        const auto skipped = now > parkedAt ? now - parkedAt - 1 : 0;
        if (skipped) {
            cpuStats.skippedCycles += skipped;
            baseStats.numCycles += skipped;
            if (rename.pauseWait())
                unhaltedClockStats.PAUSE += skipped;
            rename.accountWait(skipped);
            iew.instQueue.sampleQueueOccupancy(skipped);
            iew.instQueue.noIssue(skipped);
            iew.ldstQueue.accountWait(skipped);
            frontend->accountWait(skipped, parkedReceiver);
            tmaStats.finishWait(now - 1);
            // TMA, load stalls and unhalted clocks use their own interval
            // boundaries, including a statistics cut while parked.
            executionActivityStats.account();
        }
        parked = false;
    }
    feedback.observe(now);
    fetchQueue.observe(now);
    decodeQueue.observe(now);
    renameQueue.observe(now);
    iewQueue.observe(now);

    for (ThreadID tid = 0; tid < numThreads; ++tid)
        flushStackRsp(tid);

    for (ThreadID tid = 0; tid < numThreads; ++tid)
        if (segmentContextSafe[tid] && !segmentContextNeedsRelease[tid])
            flushSegmentContextWrites(tid);

    ++baseStats.numCycles;
    updateCycleCounters(BaseCPU::CPU_STATE_ON);
}

void
CPU::settleEdge()
{
    // Publish once after all observers finish. Suspended threads may
    // still own signals or completions.
    const uint64_t now = curCycle();
    const auto release = [](auto &bundle) {
        assert(bundle.size >= 0 && bundle.size <= MaxWidth);
        std::fill_n(bundle.insts, bundle.size, nullptr);
        bundle.size = 0;
    };
    parkedReceiver = feedback.output().renameInfo[0];
    feedback.publish(now, true, [this](TimeStruct &wire) {
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            wire.clearThread(tid);
    });
    if (!frontend) {
        const auto &f = fetchQueue.output();
        fetchQueue.publish(now, f.size || f.fetchFault || f.clearFetchFault,
                           [](FetchStruct &wire) { wire = {}; });
    }
    decodeQueue.publish(now, decodeQueue.output().size, release);
    renameQueue.publish(now, renameQueue.output().size, release);
    auto &out = iewQueue.output();
    bool valid = out.size || !out.branchResolutions.empty();
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        valid |= out.squash[tid];
    iewQueue.publish(now, valid, [this](IEWStruct &wire) {
        wire.insts.clear();
        wire.size = 0;
        wire.branchResolutions.clear();
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            wire.clearThread(tid);
    });
    activityRec.advance();

    if (removeInstsThisCycle) {
        cleanUpRemovedInsts();
    }

    if (!FullSystem)
        updateThreadPriority();
    const bool drained = tryDrain();
    tickInProgress = false;
    nextEdge = MaxTick;
    if (_status == Idle && !drained && pendingAfterSuspend()) {
        nextEdge = clockEdge(Cycles(1));
        return;
    }
    if (drained || _status == SwitchedOut || _status == Idle ||
        (_status != Running && !activityRec.active())) {
        lastRunningCycle = curCycle();
        if (_status != SwitchedOut && !drained)
            ++cpuStats.timesIdled;
        return;
    }
    nextEdge = nextWork();
    if (nextEdge > clockEdge(Cycles(1))) {
        parkedAt = now;
        parked = true;
        if (nextEdge == MaxTick)
            ++cpuStats.externalWaits;
    }
}

bool
CPU::pendingAfterSuspend() const
{
    // Local completions used to have independent EventQueue entries.
    // Quiescing the last thread must still allow these owners to finish.
    return iew.instQueue.readyCount() ||
        iew.instQueue.nextExecutionDeadline() != MaxTick ||
        iew.ldstQueue.nextService() != MaxTick ||
        commit.nextTrap() != MaxTick || iewQueue.next() != MaxTick ||
        feedback.nextIf([this](const TimeStruct &wire) {
            for (ThreadID tid = 0; tid < numThreads; ++tid)
                if (wire.commitInfo[tid].doneSeqNum)
                    return true;
            return false;
        }) != MaxTick;
}

Tick
CPU::nextWork()
{
    const auto first = clockEdge(Cycles(1));
    // These are core-wide obligations. Local owners independently specify
    // their earliest service point, including a possible external wake.
    if (!frontend || numThreads != 1 || activeThreads.empty() ||
        drainState() != DrainState::Running || segmentContextNeedsRelease[0] ||
        (FullSystem && checkInterrupts(0)))
        return first;

    const uint64_t now = curCycle();
    auto at = [&](uint64_t cycle) {
        return cycle == MaxTick ? MaxTick :
            clockEdge(Cycles(cycle > now ? cycle - now : 1));
    };
    PipelineDeadlines work;
    // No other owner can advance an already immediate edge.
    work.frontend = at(bac.nextReady(now));
    if (work.frontend == first)
        return first;
    work.frontend = std::min(work.frontend,
        at(std::min(fetch.nextReady(now), frontend->nextReady(now))));
    if (work.frontend == first)
        return first;
    work.allocation = at(rename.nextReady(now));
    if (work.allocation == first)
        return first;
    work.dispatch = iew.nextDispatch();
    work.selection = iew.instQueue.nextSelectionDeadline();
    work.execution = iew.instQueue.nextExecutionDeadline();
    work.completion = iew.ldstQueue.nextService();
    work.retirement = commit.nextService();
    // Receiver samples are constant while stalled. A control message,
    // including a cancellation, must reach every inbox at its exact edge.
    work.delivery = at(std::min({fetchQueue.next(), decodeQueue.next(),
        renameQueue.next(), iewQueue.next(),
        feedback.nextIf([this](const TimeStruct &s) {
            return s.hasControl(0) || s.renameInfo[0] != parkedReceiver;
        })}));
    const Tick due = work.next(first);
    return due == MaxTick ? MaxTick :
        clockEdge(Cycles(divCeil(due - curTick(), clockPeriod())));
}

void
CPU::arrangeEdge()
{
    if (nextEdge != MaxTick) {
        if (!tickEvent.scheduled())
            schedule(tickEvent, nextEdge);
        else if (tickEvent.squashed() || tickEvent.when() > nextEdge)
            reschedule(tickEvent, nextEdge);
    }
}

void
CPU::init()
{
    BaseCPU::init();

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        // Set noSquashFromTC so that the CPU doesn't squash when initially
        // setting up registers.
        thread[tid]->noSquashFromTC = true;
    }

    // Clear noSquashFromTC.
    for (int tid = 0; tid < numThreads; ++tid)
        thread[tid]->noSquashFromTC = false;

    commit.setThreads(thread);
}

void
CPU::startup()
{
    BaseCPU::startup();
    for (auto *tc : threadContexts) functional_mmu::resume(tc);

    bac.startupStage();
    fetch.startupStage();
    decode.startupStage();
    iew.startupStage();
    rename.startupStage();
    commit.startupStage();
}

void
CPU::activateThread(ThreadID tid)
{
    unhaltedClockStats.setActive(tid, true);
    if (tid == 0) tmaStats.setActive(true);
    auto active_it = std::find(
            activeThreads.begin(), activeThreads.end(), tid);

    DPRINTF(O3CPU, "[tid:%i] Calling activate thread.\n", tid);
    assert(!switchedOut());

    if (active_it == activeThreads.end()) {
        DPRINTF(O3CPU, "[tid:%i] Adding to active threads list\n", tid);

        activeThreads.push_back(tid);
    }
}

void
CPU::deactivateThread(ThreadID tid)
{
    unhaltedClockStats.setActive(tid, false);
    if (tid == 0) tmaStats.setActive(false);
    // hardware transactional memory
    // shouldn't deactivate thread in the middle of a transaction
    assert(!commit.executingHtmTransaction(tid));

    //Remove From Active List, if Active
    auto active_it = std::find(
            activeThreads.begin(), activeThreads.end(), tid);

    DPRINTF(O3CPU, "[tid:%i] Calling deactivate thread.\n", tid);
    assert(!switchedOut());

    if (active_it != activeThreads.end()) {
        DPRINTF(O3CPU,"[tid:%i] Removing from active threads list\n",
                tid);
        activeThreads.erase(active_it);
    }

    bac.deactivateThread(tid);
    fetch.deactivateThread(tid);
    commit.deactivateThread(tid);
}

Counter
CPU::totalInsts() const
{
    Counter total(0);

    ThreadID size = thread.size();
    for (ThreadID i = 0; i < size; i++)
        total += thread[i]->numInst;

    return total;
}

Counter
CPU::totalOps() const
{
    Counter total(0);

    ThreadID size = thread.size();
    for (ThreadID i = 0; i < size; i++)
        total += thread[i]->numOp;

    return total;
}

void
CPU::activateContext(ThreadID tid)
{
    assert(!switchedOut());

    // Needs to set each stage to running as well.
    activateThread(tid);

    // We don't want to wake the CPU if it is drained. In that case,
    // we just want to flag the thread as active and schedule the tick
    // event from drainResume() instead.
    if (drainState() == DrainState::Drained)
        return;

    // If we are time 0 or if the last activation time is in the past,
    // schedule the next tick and wake up the fetch unit
    if (lastActivatedCycle == 0 || lastActivatedCycle < curTick()) {
        if (!tickInProgress) {
            const Tick due = clockEdge(
                Cycles(iqSelectionFinishedThisTick() ? 1 : 0));
            if (!tickEvent.scheduled())
                schedule(tickEvent, due);
            else if (tickEvent.squashed() || tickEvent.when() > due)
                reschedule(tickEvent, due);
        }

        // Be sure to signal that there's some activity so the CPU doesn't
        // deschedule itself.
        activityRec.activity();
        fetch.wakeFromQuiesce();

        Cycles cycles(curCycle() - lastRunningCycle);
        // @todo: This is an oddity that is only here to match the stats
        if (cycles != 0)
            --cycles;
        cpuStats.quiesceCycles += cycles;

        lastActivatedCycle = curTick();

        _status = Running;

        BaseCPU::activateContext(tid);
    }
}

void
CPU::suspendContext(ThreadID tid)
{
    DPRINTF(O3CPU,"[tid:%i] Suspending Thread Context.\n", tid);
    assert(!switchedOut());

    deactivateThread(tid);

    if (activeThreads.empty()) {
        cancelPipelineWake();
        lastRunningCycle = curCycle();
        _status = Idle;
        if (!pendingAfterSuspend())
            unscheduleTickEvent();
        else if (!tickInProgress)
            resumeTick();
    }

    DPRINTF(Quiesce, "Suspending Context\n");

    BaseCPU::suspendContext(tid);
}

void
CPU::haltContext(ThreadID tid)
{
    //For now, this is the same as deallocate
    DPRINTF(O3CPU,"[tid:%i] Halt Context called. Deallocating\n", tid);
    assert(!switchedOut());

    deactivateThread(tid);
    removeThread(tid);

    // If this was the last thread then unschedule the tick event.
    if (activeThreads.size() == 0) {
        cancelPipelineWake();
        if (tickEvent.scheduled())
        {
            unscheduleTickEvent();
        }
        lastRunningCycle = curCycle();
        _status = Idle;
    }
    updateCycleCounters(BaseCPU::CPU_STATE_SLEEP);
}

void
CPU::insertThread(ThreadID tid)
{
    DPRINTF(O3CPU,"[tid:%i] Initializing thread into CPU");
    // Will change now that the PC and thread state is internal to the CPU
    // and not in the ThreadContext.
    gem5::ThreadContext *src_tc;
    if (FullSystem)
        src_tc = system->threads[tid];
    else
        src_tc = tcBase(tid);

    //Bind Int Regs to Rename Map
    const auto &regClasses = isa[tid]->regClasses();

    for (auto type = (RegClassType)0; type <= CCRegClass;
            type = (RegClassType)(type + 1)) {
        PhysRegIdPtr previous = nullptr;
        RegIndex previous_group = 0;
        for (auto &id: *regClasses.at(type)) {
            const auto group = id.regClass().regAllocationGroup(id);
            auto peer = type == FloatRegClass && group == previous_group ?
                previous : nullptr;
            PhysRegIdPtr phys_reg = freeList.getReg(
                type, peer, !id.regClass().isFunctional(id));
            renameMap[tid].setEntry(id, phys_reg);
            scoreboard.setReg(phys_reg);
            previous = phys_reg;
            previous_group = group;
        }
    }

    //Copy Thread Data Into RegFile
    //copyFromTC(tid);

    //Set PC/NPC/NNPC
    pcState(src_tc->pcState(), tid);

    src_tc->setStatus(gem5::ThreadContext::Active);

    activateContext(tid);

    //Reset ROB/IQ/LSQ Entries
    commit.rob->resetEntries();
}

void
CPU::removeThread(ThreadID tid)
{
    DPRINTF(O3CPU,"[tid:%i] Removing thread context from CPU.\n", tid);

    // Copy Thread Data From RegFile
    // If thread is suspended, it might be re-allocated
    // copyToTC(tid);


    // @todo: 2-27-2008: Fix how we free up rename mappings
    // here to alleviate the case for double-freeing registers
    // in SMT workloads.

    // clear all thread-specific states in each stage of the pipeline
    // since this thread is going to be completely removed from the CPU
    commit.clearStates(tid);
    bac.clearStates(tid);
    fetch.clearStates(tid);
    decode.clearStates(tid);
    rename.clearStates(tid);
    iew.clearStates(tid);

    // at this step, all instructions in the pipeline should be already
    // either committed successfully or squashed. All thread-specific
    // queues in the pipeline must be empty.
    assert(iew.instQueue.getCount(tid) == 0);
    assert(iew.ldstQueue.getCount(tid) == 0);
    assert(commit.rob->isEmpty(tid));
    assert(ftq.isEmpty(tid));

    // Reset ROB/IQ/LSQ Entries

    // Commented out for now.  This should be possible to do by
    // telling all the pipeline stages to drain first, and then
    // checking until the drain completes.  Once the pipeline is
    // drained, call resetEntries(). - 10-09-06 ktlim
/*
    if (activeThreads.size() >= 1) {
        commit.rob->resetEntries();
        iew.resetEntries();
    }
*/
}

Fault
CPU::getInterrupts()
{
    // Check if there are any outstanding interrupts
    return interrupts[0]->getInterrupt();
}

void
CPU::processInterrupts(const Fault &interrupt)
{
    // Check for interrupts here.  For now can copy the code that
    // exists within isa_fullsys_traits.hh.  Also assume that thread 0
    // is the one that handles the interrupts.
    // @todo: Possibly consolidate the interrupt checking code.
    // @todo: Allow other threads to handle interrupts.

    assert(interrupt != NoFault);
    interrupts[0]->updateIntrInfo();

    DPRINTF(O3CPU, "Interrupt %s being handled\n", interrupt->name());
    trap(interrupt, 0, nullptr);
}

void
CPU::trap(const Fault &fault, ThreadID tid, const StaticInstPtr &inst)
{
    if (stackEngine) {
        DPRINTF(StackEngine,
                "[tid:%u] trap=%s logical-rsp=%#llx committed-delta=%lld\n",
                tid, fault->name(), getArchReg(X86ISA::int_reg::Rsp, tid),
                stackEngine->committedOffset(tid));
    }
    // Pass the thread's TC into the invoke method.
    fault->invoke(threadContexts[tid], inst);
}

void
CPU::serializeThread(CheckpointOut &cp, ThreadID tid) const
{
    thread[tid]->serialize(cp);
}

void
CPU::unserializeThread(CheckpointIn &cp, ThreadID tid)
{
    if (stackEngine) stackEngine->reset(tid);
    thread[tid]->unserialize(cp);
}

DrainState
CPU::drain()
{
    // Deschedule any power gating event (if any)
    deschedulePowerGatingEvent();

    // If the CPU isn't doing anything, then return immediately.
    if (switchedOut())
        return DrainState::Drained;

    DPRINTF(Drain, "Draining...\n");

    // We only need to signal a drain to the commit stage as this
    // initiates squashing controls the draining. Once the commit
    // stage commits an instruction where it is safe to stop, it'll
    // squash the rest of the instructions in the pipeline and force
    // the fetch stage to stall. The pipeline will be drained once all
    // in-flight instructions have retired.
    commit.drain();

    // Wake the CPU and record activity so everything can drain out if
    // the CPU was not able to immediately drain.
    if (!isCpuDrained())  {
        // If a thread is suspended, wake it up so it can be drained
        for (auto t : threadContexts) {
            if (t->status() == gem5::ThreadContext::Suspended){
                DPRINTF(Drain, "Currently suspended so activate %i \n",
                        t->threadId());
                t->activate();
                // As the thread is now active, change the power state as well
                activateContext(t->threadId());
            }
        }

        resumeTick();
        activityRec.activity();

        DPRINTF(Drain, "CPU not drained\n");

        return DrainState::Draining;
    } else {
        DPRINTF(Drain, "CPU is already drained\n");
        cancelPipelineWake();
        if (tickEvent.scheduled())
            deschedule(tickEvent);

        resetLinks();
        drainSanityCheck();
        return DrainState::Drained;
    }
}

void
CPU::resetLinks()
{
    feedback.reset();
    fetchQueue.reset();
    decodeQueue.reset();
    renameQueue.reset();
    iewQueue.reset();
}

bool
CPU::tryDrain()
{
    if (drainState() != DrainState::Draining || !isCpuDrained())
        return false;

    if (tickEvent.scheduled())
        deschedule(tickEvent);

    cancelPipelineWake();
    resetLinks();

    DPRINTF(Drain, "CPU done draining, processing drain event\n");
    signalDrainDone();

    return true;
}

void
CPU::drainSanityCheck() const
{
    assert(isCpuDrained());
    bac.drainSanityCheck();
    fetch.drainSanityCheck();
    decode.drainSanityCheck();
    rename.drainSanityCheck();
    iew.drainSanityCheck();
    commit.drainSanityCheck();
}

bool
CPU::isCpuDrained() const
{
    bool drained = fetchQueue.next() == MaxTick &&
        decodeQueue.next() == MaxTick && renameQueue.next() == MaxTick &&
        iewQueue.next() == MaxTick;
    if (zeroIdiom && !zeroIdiom->empty()) drained = false;

    if (!instListEmpty() || !removeList.empty()) {
        DPRINTF(Drain, "Main CPU structures not drained.\n");
        drained = false;
    }

    if (!bac.isDrained()) {
        DPRINTF(Drain, "BAC not drained.\n");
        drained = false;
    }

    if (!fetch.isDrained()) {
        DPRINTF(Drain, "Fetch not drained.\n");
        drained = false;
    }

    if (!decode.isDrained()) {
        DPRINTF(Drain, "Decode not drained.\n");
        drained = false;
    }

    if (!rename.isDrained()) {
        DPRINTF(Drain, "Rename not drained.\n");
        drained = false;
    }

    if (!iew.isDrained()) {
        DPRINTF(Drain, "IEW not drained.\n");
        drained = false;
    }

    if (!commit.isDrained()) {
        DPRINTF(Drain, "Commit not drained.\n");
        drained = false;
    }

    return drained;
}

void
CPU::commitDrained(ThreadID tid)
{
    bac.drainStall(tid);
    fetch.drainStall(tid);
}

void
CPU::drainResume()
{
    if (switchedOut())
        return;

    DPRINTF(Drain, "Resuming...\n");
    verifyMemoryMode();

    for (auto *tc : threadContexts) functional_mmu::resume(tc);
    bac.drainResume();
    fetch.drainResume();
    commit.drainResume();

    _status = Idle;
    for (ThreadID i = 0; i < thread.size(); i++) {
        if (thread[i]->status() == gem5::ThreadContext::Active) {
            DPRINTF(Drain, "Activating thread: %i\n", i);
            activateThread(i);
            _status = Running;
        }
    }

    assert(!tickEvent.scheduled());
    if (_status == Running)
        schedule(tickEvent, nextCycle());

    // Reschedule any power gating event (if any)
    schedulePowerGatingEvent();
}

void
CPU::switchOut()
{
    DPRINTF(O3CPU, "Switching out\n");
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        unhaltedClockStats.setActive(tid, false);
    tmaStats.setActive(false);
    cancelPipelineWake();
    BaseCPU::switchOut();

    activityRec.reset();

    _status = SwitchedOut;

    if (checker)
        checker->switchOut();
}

void
CPU::takeOverFrom(BaseCPU *oldCPU)
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        functional_mmu::lifecycle(threadContexts[tid]);
        if (auto *observer = archObservers[tid]) observer->lifecycle();
    }
    if (stackEngine)
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            stackEngine->reset(tid);
    BaseCPU::takeOverFrom(oldCPU);

    bac.takeOverFrom();
    fetch.takeOverFrom();
    decode.takeOverFrom();
    rename.takeOverFrom();
    iew.takeOverFrom();
    commit.takeOverFrom();
    for (auto *tc : threadContexts) functional_mmu::resume(tc);

    assert(!tickEvent.scheduled());

    auto *oldO3CPU = dynamic_cast<CPU *>(oldCPU);
    if (oldO3CPU)
        globalSeqNum = oldO3CPU->globalSeqNum;
    if (stackEngine && (globalSeqNum & 1)) ++globalSeqNum;

    lastRunningCycle = curCycle();
    _status = Idle;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        if (auto *observer = archObservers[tid]) observer->completedTakeover();
}

void
CPU::verifyMemoryMode() const
{
    if (!system->isTimingMode()) {
        fatal("The O3 CPU requires the memory system to be in "
              "'timing' mode.\n");
    }
}

RegVal
CPU::readMiscRegNoEffect(int misc_reg, ThreadID tid) const
{
    return isa[tid]->readMiscRegNoEffect(misc_reg);
}

RegVal
CPU::readMiscReg(int misc_reg, ThreadID tid)
{
    executeStats[tid]->numMiscRegReads++;
    return isa[tid]->readMiscReg(misc_reg);
}

void
CPU::setMiscRegNoEffect(int misc_reg, RegVal val, ThreadID tid)
{
    isa[tid]->setMiscRegNoEffect(misc_reg, val);
}

void
CPU::setMiscReg(int misc_reg, RegVal val, ThreadID tid)
{
    executeStats[tid]->numMiscRegWrites++;
    isa[tid]->setMiscReg(misc_reg, val);
}

RegVal
CPU::getReg(PhysRegIdPtr phys_reg, ThreadID tid)
{
    switch (phys_reg->classValue()) {
      case IntRegClass:
        executeStats[tid]->numIntRegReads++;
        break;
      case FloatRegClass:
        executeStats[tid]->numFpRegReads++;
        break;
      case CCRegClass:
        executeStats[tid]->numCCRegReads++;
        break;
      case VecRegClass:
      case VecElemClass:
        executeStats[tid]->numVecRegReads++;
        break;
      case VecPredRegClass:
        executeStats[tid]->numVecPredRegReads++;
        break;
      default:
        break;
    }
    return regFile.getReg(phys_reg);
}

void
CPU::getReg(PhysRegIdPtr phys_reg, void *val, ThreadID tid)
{
    switch (phys_reg->classValue()) {
      case IntRegClass:
        executeStats[tid]->numIntRegReads++;
        break;
      case FloatRegClass:
        executeStats[tid]->numFpRegReads++;
        break;
      case CCRegClass:
        executeStats[tid]->numCCRegReads++;
        break;
      case VecRegClass:
      case VecElemClass:
        executeStats[tid]->numVecRegReads++;
        break;
      case VecPredRegClass:
        executeStats[tid]->numVecPredRegReads++;
        break;
      default:
        break;
    }
    regFile.getReg(phys_reg, val);
}

void *
CPU::getWritableReg(PhysRegIdPtr phys_reg, ThreadID tid)
{
    switch (phys_reg->classValue()) {
      case VecRegClass:
        executeStats[tid]->numVecRegWrites++;
        break;
      case VecPredRegClass:
        executeStats[tid]->numVecPredRegWrites++;
        break;
      default:
        break;
    }
    return regFile.getWritableReg(phys_reg);
}

void
CPU::setReg(PhysRegIdPtr phys_reg, RegVal val, ThreadID tid)
{
    switch (phys_reg->classValue()) {
      case IntRegClass:
        executeStats[tid]->numIntRegWrites++;
        break;
      case FloatRegClass:
        executeStats[tid]->numFpRegWrites++;
        break;
      case CCRegClass:
        executeStats[tid]->numCCRegWrites++;
        break;
      case VecRegClass:
      case VecElemClass:
        executeStats[tid]->numVecRegWrites++;
        break;
      case VecPredRegClass:
        executeStats[tid]->numVecPredRegWrites++;
        break;
      default:
        break;
    }
    regFile.setReg(phys_reg, val);
}

void
CPU::setReg(PhysRegIdPtr phys_reg, const void *val, ThreadID tid)
{
    switch (phys_reg->classValue()) {
      case IntRegClass:
        executeStats[tid]->numIntRegWrites++;
        break;
      case FloatRegClass:
        executeStats[tid]->numFpRegWrites++;
        break;
      case CCRegClass:
        executeStats[tid]->numCCRegWrites++;
        break;
      case VecRegClass:
      case VecElemClass:
        executeStats[tid]->numVecRegWrites++;
        break;
      case VecPredRegClass:
        executeStats[tid]->numVecPredRegWrites++;
        break;
      default:
        break;
    }
    regFile.setReg(phys_reg, val);
}

void
CPU::noteSegmentContextWrite(ThreadID tid)
{
    if (_status == SwitchedOut || drainState() == DrainState::Drained) {
        segmentContextSafe[tid] = true;
    }
}

bool
CPU::compactSegmentContext(ThreadID tid)
{
    // At a fully recovered architectural boundary, collapse a committed
    // segmented value into one of its exclusively held physical versions.
    // This releases any other version no longer referenced and can make room
    // for a context write to a whole register sharing a split source.
    for (const auto &[key, mapping] : renameMap[tid].segmentedEntries()) {
        const RegId reg = key;
        const auto current = mapping;
        const auto committed = commitRenameMap[tid].segments(reg);
        if (committed.sources.size() != current.sources.size()) continue;
        bool equal = true;
        for (const auto &part : current.sources) {
            const auto found = std::find_if(committed.sources.begin(),
                committed.sources.end(), [&](const auto &candidate) {
                    return candidate.reg == part.reg && candidate.mask == part.mask;
                });
            equal &= found != committed.sources.end();
        }
        if (!equal) continue;
        PhysRegIdPtr target = nullptr;
        RegVal value = 0;
        Tick ready = 0;
        for (const auto &part : current.sources) {
            value |= regFile.getReg(part.reg) & part.mask;
            ready = std::max(ready, part.reg->valueReadyAt());
            if (part.reg->numRenameReferences() == 1 && !part.reg->isPinned())
                target = part.reg;
        }
        if (!target) continue;
        if (resultForwarding) resultForwarding->forgetMaterialized(target);
        regFile.setReg(target, value);
        renameMap[tid].setEntry(reg, target);
        commitRenameMap[tid].setEntry(reg, target);
        target->replaceValueReady(ready);
        scoreboard.setReg(target);
        for (const auto &part : current.sources)
            if (part.reg != target) freeList.addReg(part.reg);
        return true;
    }
    return false;
}

bool
CPU::flushSegmentContextWrites(ThreadID tid)
{
    auto &writes = segmentContextWrites[tid];
    if (!segmentContextSafe[tid] && _status != SwitchedOut)
        return std::none_of(writes.begin(), writes.end(),
            [](const auto &entry) { return entry.second.pending; });
    for (auto it = writes.begin(); it != writes.end();) {
        if (!it->second.pending) { ++it; continue; }
        const auto &flat = it->first;
        const auto old = renameMap[tid].segments(flat);
        PhysRegIdPtr target = nullptr;
        for (const auto &part : old.sources) {
            if (part.reg->numRenameReferences() == 1 && !part.reg->isPinned()) {
                target = part.reg;
                break;
            }
        }
        const auto type = flat.classValue();
        const auto has_room = [&] {
            return freeList.numFreeRegs(type) &&
                (type == IntRegClass ? freeList.numFreeIntEntries() :
                                      freeList.numFreeFloatEntries());
        };
        while (!target && !has_room() && compactSegmentContext(tid)) {
            for (const auto &part : old.sources) {
                if (part.reg->numRenameReferences() == 1 && !part.reg->isPinned()) {
                    target = part.reg;
                    break;
                }
            }
        }
        const bool reuse = target;
        if (!target) {
            if (!has_room())
                return false;
            // A pinned old mapping must never turn this materialization
            // into an in-place rename. Allocate an independent version.
            target = freeList.getReg(type);
            target->setNumPinnedWrites(0);
            target->setNumPinnedWritesToComplete(0);
        }
        RegVal value = it->second.value;
        if (stackEngine &&
            flat == X86ISA::int_reg::Rsp.flatten(*isa[tid]))
            value -= uint64_t(stackEngine->committedOffset(tid));
        if (resultForwarding) resultForwarding->forgetMaterialized(target);
        regFile.setReg(target, value);
        renameMap[tid].setEntry(flat, target);
        commitRenameMap[tid].setEntry(flat, target);
        target->replaceValueReady(curTick());
        scoreboard.setReg(target);
        for (const auto &part : old.sources)
            if (!reuse || part.reg != target) freeList.addReg(part.reg);
        it->second.pending = false;
        ++it;
    }
    segmentContextSafe[tid] = false;
    return true;
}

void
CPU::flushStackRsp(ThreadID tid)
{
    if (!stackRspPending[tid]) return;
    const auto rsp = X86ISA::int_reg::Rsp.flatten(*isa[tid]);
    const auto physical = commitRenameMap[tid].lookup(rsp);
    regFile.setReg(physical, stackRspShadow[tid] -
                   uint64_t(stackEngine->committedOffset(tid)));
    stackRspPending[tid] = false;
}

RegVal
CPU::getArchReg(const RegId &reg, ThreadID tid)
{
    flushStackRsp(tid);
    const RegId flat = reg.flatten(*isa[tid]);
    if (UnifiedRenameMap::canTrackSegments(flat)) {
        const auto pending = segmentContextWrites[tid].find(flat);
        if (pending != segmentContextWrites[tid].end() && pending->second.pending)
            return pending->second.value;
    }
    PhysRegIdPtr phys_reg = commitRenameMap[tid].lookup(flat);
    RegVal value = regFile.getReg(phys_reg);
    if (commitRenameMap[tid].hasSegments(flat)) {
        const auto mapping = commitRenameMap[tid].segments(flat);
        value = 0;
        for (const auto &segment : mapping.sources)
            value |= regFile.getReg(segment.reg) & segment.mask;
    }
    if (stackEngine &&
        flat == X86ISA::int_reg::Rsp.flatten(*isa[tid]))
        value += uint64_t(stackEngine->committedOffset(tid));
    return value;
}

void
CPU::getArchReg(const RegId &reg, void *val, ThreadID tid)
{
    flushStackRsp(tid);
    const RegId flat = reg.flatten(*isa[tid]);
    if (UnifiedRenameMap::canTrackSegments(flat)) {
        *static_cast<RegVal *>(val) = getArchReg(reg, tid);
        return;
    }
    PhysRegIdPtr phys_reg = commitRenameMap[tid].lookup(flat);
    regFile.getReg(phys_reg, val);
    if (stackEngine &&
        flat == X86ISA::int_reg::Rsp.flatten(*isa[tid]))
        *static_cast<RegVal *>(val) += uint64_t(stackEngine->committedOffset(tid));
}

void *
CPU::getWritableArchReg(const RegId &reg, ThreadID tid)
{
    flushStackRsp(tid);
    const RegId flat = reg.flatten(*isa[tid]);
    PhysRegIdPtr phys_reg = commitRenameMap[tid].lookup(flat);
    if (UnifiedRenameMap::canTrackSegments(flat) &&
        (commitRenameMap[tid].hasSegments(flat) ||
         renameMap[tid].hasSegments(flat) ||
         commitRenameMap[tid].splitReferences(phys_reg) ||
         renameMap[tid].splitReferences(phys_reg) ||
         (segmentContextWrites[tid].count(flat) &&
          segmentContextWrites[tid].at(flat).pending))) {
        const RegVal value = getArchReg(reg, tid);
        auto &shadow = segmentContextWrites[tid][flat];
        shadow.value = value;
        shadow.pending = true;
        noteSegmentContextWrite(tid);
        if (_status != SwitchedOut && !thread[tid]->trapPending &&
            !thread[tid]->noSquashFromTC)
            squashFromTC(tid);
        return &shadow.value;
    }
    if (stackEngine &&
        flat == X86ISA::int_reg::Rsp.flatten(*isa[tid])) {
        stackRspShadow[tid] = regFile.getReg(phys_reg) +
            uint64_t(stackEngine->committedOffset(tid));
        stackRspPending[tid] = true;
        if (!thread[tid]->trapPending && !thread[tid]->noSquashFromTC)
            squashFromTC(tid);
        return &stackRspShadow[tid];
    }
    return regFile.getWritableReg(phys_reg);
}

void
CPU::setArchReg(const RegId &reg, RegVal val, ThreadID tid)
{
    flushStackRsp(tid);
    const RegId flat = reg.flatten(*isa[tid]);
    PhysRegIdPtr phys_reg = commitRenameMap[tid].lookup(flat);
    if (UnifiedRenameMap::canTrackSegments(flat) &&
        (commitRenameMap[tid].hasSegments(flat) ||
         renameMap[tid].hasSegments(flat) ||
         commitRenameMap[tid].splitReferences(phys_reg) ||
         renameMap[tid].splitReferences(phys_reg) ||
         (segmentContextWrites[tid].count(flat) &&
          segmentContextWrites[tid].at(flat).pending))) {
        auto &shadow = segmentContextWrites[tid][flat];
        shadow.value = val;
        shadow.pending = true;
        noteSegmentContextWrite(tid);
        return;
    }
    if (stackEngine &&
        flat == X86ISA::int_reg::Rsp.flatten(*isa[tid]))
        val -= uint64_t(stackEngine->committedOffset(tid));
    regFile.setReg(phys_reg, val);
}

void
CPU::setArchReg(const RegId &reg, const void *val, ThreadID tid)
{
    flushStackRsp(tid);
    const RegId flat = reg.flatten(*isa[tid]);
    if (UnifiedRenameMap::canTrackSegments(flat)) {
        setArchReg(reg, *static_cast<const RegVal *>(val), tid);
        return;
    }
    PhysRegIdPtr phys_reg = commitRenameMap[tid].lookup(flat);
    if (stackEngine &&
        flat == X86ISA::int_reg::Rsp.flatten(*isa[tid])) {
        regFile.setReg(phys_reg, *static_cast<const RegVal *>(val) -
                       uint64_t(stackEngine->committedOffset(tid)));
        return;
    }
    regFile.setReg(phys_reg, val);
}

const PCStateBase &
CPU::pcState(ThreadID tid)
{
    return commit.pcState(tid);
}

void
CPU::pcState(const PCStateBase &val, ThreadID tid)
{
    commit.pcState(val, tid);
}

void
CPU::squashFromTC(ThreadID tid)
{
    thread[tid]->noSquashFromTC = true;
    commit.generateTCEvent(tid);
}

void
CPU::addInst(const DynInstPtr &inst)
{
    assert(!inst->flightPrev && !inst->flightNext);
    inst->flightPrev = flightTail;
    if (flightTail)
        flightTail->flightNext = inst;
    else
        flightHead = inst;
    flightTail = inst.get();
}

void
CPU::insertInstBefore(const DynInstPtr &inst, const DynInstPtr &before)
{
    assert(!inst->flightPrev && !inst->flightNext);
    inst->flightPrev = before->flightPrev;
    inst->flightNext = before;
    if (before->flightPrev)
        before->flightPrev->flightNext = inst;
    else
        flightHead = inst;
    before->flightPrev = inst.get();
}

void
CPU::instDone(ThreadID tid, const DynInstPtr &inst)
{
    // Keep an instruction count.
    if (!inst->isMicroop() || inst->isLastMicroop()) {
        auto &state = *thread[tid];
        ++state.numInst;
        ++state.threadStats.numInsts;
        commitStats[tid]->numInstsNotNOP++;

        // Check for instruction-count-based events.
        auto &events = state.comInstEventQueue;
        if (const Event *head = events.getHead();
            head && head->when() <= state.numInst) {
            state.servicingInstCountEvents = true;
            events.serviceEvents(state.numInst);
            state.servicingInstCountEvents = false;
        }
    }

    if (inst->isMemRef()) {
        thread[tid]->threadStats.numMemRefs++;
    }

    thread[tid]->numOp++;
    thread[tid]->threadStats.numOps++;
    commitStats[tid]->numOpsNotNOP++;

    probeInstCommit(inst->staticInst, inst->pcState().instAddr());
}

void
CPU::removeFrontInst(const DynInstPtr &inst)
{
    if (inst->isSquashed()) tmaStats.onOtherSquash(inst);
    DPRINTF(O3CPU, "Removing committed instruction [tid:%i] PC %s "
            "[sn:%lli]\n",
            inst->threadNumber, inst->pcState(), inst->seqNum);

    queueInstRemoval(inst.get());
}

void
CPU::removeInstsNotInROB(ThreadID tid)
{
    DPRINTF(O3CPU, "Thread %i: Deleting instructions from instruction"
            " list.\n", tid);

    if (instListEmpty()) {
        return;
    }
    // Revoked resident members may leave the intrusive flight list before
    // the ROB finishes cleaning them. Its tail pointer is therefore not
    // necessarily a node in this list. Use the same stable sequence
    // boundary as other frontend cutoffs instead of searching for it.
    const InstSeqNum boundary = rob.isEmpty(tid) ? 0 :
        rob.readTailInst(tid)->seqNum;
    for (auto *inst = flightTail; inst && inst->seqNum > boundary;
         inst = inst->flightPrev)
        squashInst(inst, tid);
}

void
CPU::removeInstsUntil(const InstSeqNum &seq_num, ThreadID tid)
{
    // A frontend-only redirect can occur before any record materializes.
    if (instListEmpty()) return;

    DPRINTF(O3CPU, "Deleting instructions from instruction "
            "list that are from [tid:%i] and above [sn:%lli] (end=%lli).\n",
            tid, seq_num, flightTail->seqNum);
    for (auto *inst = flightTail; inst && inst->seqNum > seq_num;
         inst = inst->flightPrev)
        squashInst(inst, tid);
}

void
CPU::squashInst(DynInst *inst, ThreadID tid)
{
    if (inst->threadNumber == tid) {
        DPRINTF(O3CPU, "Squashing instruction, "
                "[tid:%i] [sn:%lli] PC %s\n",
                inst->threadNumber,
                inst->seqNum,
                inst->pcState());

        // Mark it as squashed.
        inst->setSquashed();
        queueInstRemoval(inst);
    }
}

void
CPU::queueInstRemoval(DynInst *inst)
{
    if (!inst->flightRemovalQueued) {
        inst->flightRemovalQueued = true;
        removeList.push(inst);
        removeInstsThisCycle = true;
    }
}

void
CPU::cleanUpRemovedInsts()
{
    while (!removeList.empty()) {
        DynInstPtr inst = removeList.front();
        if (inst->isSquashed())
            tmaStats.onOtherSquash(inst);
        DPRINTF(O3CPU, "Removing instruction, "
                "[tid:%i] [sn:%lli] PC %s\n",
                inst->threadNumber, inst->seqNum, inst->pcState());
        if (inst->flightPrev)
            inst->flightPrev->flightNext = inst->flightNext;
        else
            flightHead = inst->flightNext;
        if (inst->flightNext)
            inst->flightNext->flightPrev = inst->flightPrev;
        else
            flightTail = inst->flightPrev;
        inst->flightNext = nullptr;
        inst->flightPrev = nullptr;
        inst->flightRemovalQueued = false;
        removeList.pop();
    }

    removeInstsThisCycle = false;
}

void
CPU::dumpInsts()
{
    int num = 0;

    cprintf("Dumping Instruction List\n");

    for (auto *inst = flightHead.get(); inst; inst = inst->flightNext.get()) {
        cprintf("Instruction:%i\nPC:%#x\n[tid:%i]\n[sn:%lli]\nIssued:%i\n"
                "Squashed:%i\n\n",
                num, inst->pcState().instAddr(), inst->threadNumber,
                inst->seqNum, inst->isIssued(), inst->isSquashed());
        ++num;
    }
}

void
CPU::wakeCPU()
{
    if (!tickInProgress && !parked && activityRec.active() &&
        tickEvent.scheduled() && !tickEvent.squashed())
        return;
    resumeTick();
}

void
CPU::resumeTick(bool changed_clock)
{
    if (tickInProgress) {
        activityRec.activity();
        return;
    }
    const Tick reserved = tickEvent.scheduled() && !tickEvent.squashed() ?
        tickEvent.when() : MaxTick;
    const Tick due = PipelineDeadlines::wake(reserved, clockEdge(),
        clockPeriod(), iqSelectionFinishedThisTick(), changed_clock);
    if (reserved == due)
        return;
    if (parked) {
        if (due < reserved)
            ++cpuStats.earlyWakeups;
    } else if (reserved == MaxTick) {
        const Cycles cycles(curCycle() - lastRunningCycle);
        if (cycles > 1) {
            cpuStats.idleCycles += cycles - 1;
            baseStats.numCycles += cycles - 1;
        }
    }
    if (tickEvent.scheduled())
        reschedule(tickEvent, due);
    else
        schedule(tickEvent, due);
}

void
CPU::cancelPipelineWake()
{
    parked = false;
    if (pipelineWakeEvent.scheduled())
        deschedule(pipelineWakeEvent);
}

void
CPU::refreshPipelineWake()
{
    if (!tickInProgress && parked)
        wakePipeline();
}

void
CPU::wakePipeline(bool changed_clock)
{
    if (switchedOut() || drainState() == DrainState::Drained)
        return;
    if ((_status == Running && !activeThreads.empty()) ||
        (_status == Idle && !tickInProgress && pendingAfterSuspend()))
        resumeTick(changed_clock);
}

void
CPU::clockPeriodUpdated()
{
    // ClockDomain notifies members before installing its new period.
    // Recompute the first legal edge after the domain update returns.
    if (!pipelineWakeEvent.scheduled() &&
        (parked || tickInProgress ||
         (tickEvent.scheduled() && !tickEvent.squashed())))
        schedule(pipelineWakeEvent, curTick());
}

void
CPU::wakeup(ThreadID tid)
{
    if (thread[tid]->status() != gem5::ThreadContext::Suspended) {
        wakePipeline();
        return;
    }

    wakeCPU();

    DPRINTF(Quiesce, "Suspended Processor woken\n");
    threadContexts[tid]->activate();
}

ThreadID
CPU::getFreeTid()
{
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (!tids[tid]) {
            tids[tid] = true;
            return tid;
        }
    }

    return InvalidThreadID;
}

bool
CPU::inUserMode(ThreadID tid)
{
    return isa[tid]->inUserMode();
}

void
CPU::updateThreadPriority()
{
    if (activeThreads.size() > 1) {
        //DEFAULT TO ROUND ROBIN SCHEME
        //e.g. Move highest priority to end of thread list
        auto list_begin = activeThreads.begin();

        unsigned high_thread = *list_begin;

        activeThreads.erase(list_begin);

        activeThreads.push_back(high_thread);
    }
}

void
CPU::addThreadToExitingList(ThreadID tid)
{
    DPRINTF(O3CPU, "Thread %d is inserted to exitingThreads list\n", tid);

    // the thread trying to exit can't be already halted
    assert(tcBase(tid)->status() != gem5::ThreadContext::Halted);

    // make sure the thread has not been added to the list yet
    assert(exitingThreads.count(tid) == 0);

    // add the thread to exitingThreads list to mark that this thread is
    // trying to exit. The boolean value in the pair denotes if a thread is
    // ready to exit. The thread is not ready to exit until the corresponding
    // exit trap event is processed in the future. Until then, it'll be still
    // an active thread that is trying to exit.
    exitingThreads.emplace(std::make_pair(tid, false));
}

bool
CPU::isThreadExiting(ThreadID tid) const
{
    return exitingThreads.count(tid) == 1;
}

void
CPU::scheduleThreadExitEvent(ThreadID tid)
{
    assert(exitingThreads.count(tid) == 1);

    // exit trap event has been processed. Now, the thread is ready to exit
    // and be removed from the CPU.
    exitingThreads[tid] = true;

    // we schedule a threadExitEvent in the next cycle to properly clean
    // up the thread's states in the pipeline. threadExitEvent has lower
    // priority than tickEvent, so the cleanup will happen at the very end
    // of the next cycle after all pipeline stages complete their operations.
    // We want all stages to complete squashing instructions before doing
    // the cleanup.
    if (!threadExitEvent.scheduled()) {
        schedule(threadExitEvent, nextCycle());
    }
}

void
CPU::exitThreads()
{
    // there must be at least one thread trying to exit
    assert(exitingThreads.size() > 0);

    // terminate all threads that are ready to exit
    auto it = exitingThreads.begin();
    while (it != exitingThreads.end()) {
        ThreadID thread_id = it->first;
        bool readyToExit = it->second;

        if (readyToExit) {
            DPRINTF(O3CPU, "Exiting thread %d\n", thread_id);
            haltContext(thread_id);
            tcBase(thread_id)->setStatus(gem5::ThreadContext::Halted);
            it = exitingThreads.erase(it);
        } else {
            it++;
        }
    }
}

void
CPU::htmSendAbortSignal(ThreadID tid, uint64_t htm_uid,
        HtmFailureFaultCause cause)
{
    const Addr addr = 0x0ul;
    const int size = 8;
    const Request::Flags flags =
      Request::PHYSICAL|Request::STRICT_ORDER|Request::HTM_ABORT;

    // O3-specific actions
    iew.ldstQueue.resetHtmStartsStops(tid);
    commit.resetHtmStartsStops(tid);

    // notify l1 d-cache (ruby) that core has aborted transaction
    RequestPtr req =
        std::make_shared<Request>(addr, size, flags, _dataRequestorId);

    req->taskId(taskId());
    req->setContext(thread[tid]->contextId());
    req->setHtmAbortCause(cause);

    assert(req->isHTMAbort());

    PacketPtr abort_pkt = Packet::createRead(req);
    uint8_t *memData = new uint8_t[8];
    assert(memData);
    abort_pkt->dataStatic(memData);
    abort_pkt->setHtmTransactional(htm_uid);

    // TODO include correct error handling here
    if (!iew.ldstQueue.getDataPort().sendTimingReq(abort_pkt)) {
        panic("HTM abort signal was not sent to the memory subsystem.");
    }
}

} // namespace o3
} // namespace gem5
