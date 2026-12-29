/*
 * Copyright (c) 2011-2013, 2016-2020 ARM Limited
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
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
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

#ifndef __CPU_O3_CPU_HH__
#define __CPU_O3_CPU_HH__

#include <algorithm>
#include <array>
#include <iostream>
#include <list>
#include <map>
#include <queue>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arch/generic/pcstate.hh"
#include "base/statistics.hh"
#include "cpu/activity.hh"
#include "cpu/base.hh"
#include "cpu/o3/bac.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/commit.hh"
#include "cpu/o3/decode.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/execution_batch.hh"
#include "cpu/o3/fetch.hh"
#include "cpu/o3/frontend.hh"
#include "cpu/o3/free_list.hh"
#include "cpu/o3/ftq.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/rename.hh"
#include "cpu/o3/rep_service.hh"
#include "cpu/o3/rob.hh"
#include "cpu/o3/scoreboard.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/simple_thread.hh"
#include "cpu/o3/serial_service.hh"
#include "cpu/o3/stage_link.hh"
#include "cpu/o3/stage_params.hh"
#include "mem/demand_visibility.hh"
#include "params/BaseO3CPU.hh"
#include "sim/process.hh"

namespace gem5
{

template <class>
class Checker;
class ThreadContext;
class ResultForwarding;
namespace functional_arch { class Observer; }

class Checkpoint;
class Process;

namespace o3
{

class ThreadContext;
class ZeroIdiom;
class StackEngine;
class FrontendCoordinator;

/**
 * O3CPU class, has each of the stages (fetch through commit)
 * with stage links and one ordered service pass per clock edge.
 */
class CPU : public BaseCPU
{
  public:
    bool collectAddressAlias = false;
    bool collectFetchMisses = false;
    bool collectRetiredMemoryInstructions = false;
    bool collectRetiredTranslationDetails = false;
    bool collectRetiredLoadSources = false;
    bool collectLoadCompletions = false;
    bool collectLoadOperandWait = false;
    bool collectLoadStoreAddressWait = false;
    bool collectStoreStalls = true;
    void setCollectUniqueBranches(bool value)
    {
        bac.setCollectUniqueBranches(value);
    }
    // Enabled by the observer constructor before the first Execute request.
    bool instructionTranslationObservation = false;
    // Pure architectural snapshots; never enables marker/fusion behavior.
    bool coreFunctionalObservation = false;
    const Cycles pauseServiceCycles, pauseOverlapCycles;
    FrontendCoordinator *frontend = nullptr;
    ResultForwarding *resultForwarding = nullptr;
    ZeroIdiom *zeroIdiom = nullptr;
    StackEngine *stackEngine = nullptr;

    friend class ThreadContext;
    friend class InstructionQueue;
    friend class FUPool;

  public:
    enum Status
    {
        Running,
        Idle,
        Halted,
        Blocked,
        SwitchedOut
    };

    BaseMMU *mmu;
    using LSQRequest = gem5::o3::LSQRequest;

    using PerThreadUnifiedRenameMap =
        UnifiedRenameMap::PerThreadUnifiedRenameMap;

    /** Overall CPU status. */
    Status _status;

  private:

    /** Ordered services and their gem5 scheduling boundary. */
    template<class Core>
    friend void runCoreEdge(Core &cpu, Tick now);
    void tick();
    EventFunctionWrapper tickEvent;
    EventFunctionWrapper pipelineWakeEvent;
    bool parked = false;
    uint64_t lastAccounted = 0;
    TimeStruct::RenameComm parkedReceiver;
    Tick nextWork();
    void arrangeEdge(Tick next);
    void cancelPipelineWake();
    void resumeTick(bool changed_clock = false);
    bool pendingAfterSuspend() const;
    void resetLinks();

    /** The exit event used for terminating all ready-to-exit threads */
    EventFunctionWrapper threadExitEvent;

    /** Unschedule tick event, regardless of its current state. */
    void
    unscheduleTickEvent()
    {
        if (tickEvent.scheduled())
            tickEvent.squash();
    }

    /**
     * Check if the pipeline has drained and signal drain done.
     *
     * This method checks if a drain has been requested and if the CPU
     * has drained successfully (i.e., there are no instructions in
     * the pipeline). If the CPU has drained, it deschedules the tick
     * event and signals the drain manager.
     *
     * @return False if a drain hasn't been requested or the CPU
     * hasn't drained, true otherwise.
     */
    bool tryDrain();

    /**
     * Perform sanity checks after a drain.
     *
     * This method is called from drain() when it has determined that
     * the CPU is fully drained when gem5 is compiled with the NDEBUG
     * macro undefined. The intention of this method is to do more
     * extensive tests than the isDrained() method to weed out any
     * draining bugs.
     */
    void drainSanityCheck() const;

    /** Check if a system is in a drained state. */
    bool isCpuDrained() const;

  public:
    PARAMS(BaseO3CPU);
    /** Constructs a CPU with the given parameters. */
    CPU(const BaseO3CPUParams &params);
    ~CPU() override;

    std::array<functional_arch::Observer *, MaxThreads> archObservers{};

    ProbePointArg<PacketPtr> *ppInstAccessComplete;
    ProbePointArg<std::pair<DynInstPtr, PacketPtr> > *ppDataAccessComplete;

    /** Register probe points. */
    void regProbePoints() override;

    void
    demapPage(Addr vaddr, uint64_t asn)
    {
        mmu->demapPage(vaddr, asn);
    }

    void beginEdge();
    Tick settleEdge();

    /** Initialize the CPU */
    void init() override;

    void startup() override;
    void preDumpStats() override;
    void resetStats() override;
    void accountParked();

    /** Returns the Number of Active Threads in the CPU */
    int
    numActiveThreads()
    {
        return activeThreads.size();
    }

    /** Add Thread to Active Threads List */
    void activateThread(ThreadID tid);

    /** Remove Thread from Active Threads List */
    void deactivateThread(ThreadID tid);

    /** Setup CPU to insert a thread's context */
    void insertThread(ThreadID tid);

    /** Remove all of a thread's context from CPU */
    void removeThread(ThreadID tid);

    /** Count the Total Instructions Committed in the CPU. */
    Counter totalInsts() const override;

    /** Count the Total Ops (including micro ops) committed in the CPU. */
    Counter totalOps() const override;

    /** Add Thread to Active Threads List. */
    void activateContext(ThreadID tid) override;

    /** Remove Thread from Active Threads List */
    void suspendContext(ThreadID tid) override;

    /** Remove Thread from Active Threads List &&
     *  Remove Thread Context from CPU.
     */
    void haltContext(ThreadID tid) override;

    /** Update The Order In Which We Process Threads. */
    void updateThreadPriority();

    /** Is the CPU draining? */
    bool isDraining() const { return drainState() == DrainState::Draining; }

    void serializeThread(CheckpointOut &cp, ThreadID tid) const override;
    void unserializeThread(CheckpointIn &cp, ThreadID tid) override;

    /** Insert tid to the list of threads trying to exit */
    void addThreadToExitingList(ThreadID tid);

    /** Is the thread trying to exit? */
    bool isThreadExiting(ThreadID tid) const;

    /**
     *  If a thread is trying to exit and its corresponding trap event
     *  has been completed, schedule an event to terminate the thread.
     */
    void scheduleThreadExitEvent(ThreadID tid);

    /** Terminate all threads that are ready to exit */
    void exitThreads();

  public:
    /** Starts draining the CPU's pipeline of all instructions in
     * order to stop all memory accesses. */
    DrainState drain() override;

    /** Resumes execution after a drain. */
    void drainResume() override;

    /**
     * Commit has reached a safe point to drain a thread.
     *
     * Commit calls this method to inform the pipeline that it has
     * reached a point where it is not executed microcode and is about
     * to squash uncommitted instructions to fully drain the pipeline.
     */
    void commitDrained(ThreadID tid);

    /** Switches out this CPU. */
    void switchOut() override;

    /** Takes over from another CPU. */
    void takeOverFrom(BaseCPU *oldCPU) override;

    void verifyMemoryMode() const override;

    /** Get the current instruction sequence number, and increment it. */
    unsigned instSeqStride() const { return stackEngine ? 2 : 1; }
    InstSeqNum nextInstSeq() const { return globalSeqNum; }

    bool hasPendingCodeWrite(ThreadID tid, Addr physical_block);
    void noteCodeWrite(ThreadID tid, InstSeqNum after, Addr physical_block);
    InstSeqNum getAndIncrementInstSeq()
    {
        const auto result = globalSeqNum;
        globalSeqNum += instSeqStride();
        return result;
    }

    /** Get the current fetch target sequence number, and increment it. */
    InstSeqNum
    getAndIncrementFTSeq()
    {
        return globalFTSeqNum++;
    }

    /** Traps to handle given fault. */
    void trap(const Fault &fault, ThreadID tid, const StaticInstPtr &inst);

    /** Returns the Fault for any valid interrupt. */
    Fault getInterrupts();

    /** Processes any an interrupt fault. */
    void processInterrupts(const Fault &interrupt);

    /** Halts the CPU. */
    void halt() { panic("Halt not implemented!\n"); }

    /** Register accessors.  Index refers to the physical register index. */

    /** Reads a miscellaneous register. */
    RegVal readMiscRegNoEffect(int misc_reg, ThreadID tid) const;

    /** Reads a misc. register, including any side effects the read
     * might have as defined by the architecture.
     */
    RegVal readMiscReg(int misc_reg, ThreadID tid);

    /** Sets a miscellaneous register. */
    void setMiscRegNoEffect(int misc_reg, RegVal val, ThreadID tid);

    /** Sets a misc. register, including any side effects the write
     * might have as defined by the architecture.
     */
    void setMiscReg(int misc_reg, RegVal val, ThreadID tid);

    RegVal getReg(PhysRegIdPtr phys_reg, ThreadID tid);
    void getReg(PhysRegIdPtr phys_reg, void *val, ThreadID tid);
    void *getWritableReg(PhysRegIdPtr phys_reg, ThreadID tid);

    void setReg(PhysRegIdPtr phys_reg, RegVal val, ThreadID tid);
    void setReg(PhysRegIdPtr phys_reg, const void *val, ThreadID tid);

    /** Architectural register accessors.  Looks up in the commit
     * rename table to obtain the true physical index of the
     * architected register first, then accesses that physical
     * register.
     */

    RegVal getArchReg(const RegId &reg, ThreadID tid);
    void getArchReg(const RegId &reg, void *val, ThreadID tid);
    void *getWritableArchReg(const RegId &reg, ThreadID tid);

    void setArchReg(const RegId &reg, RegVal val, ThreadID tid);
    void setArchReg(const RegId &reg, const void *val, ThreadID tid);

    /** Sets the commit PC state of a specific thread. */
    void pcState(const PCStateBase &new_pc_state, ThreadID tid);

    /** Reads the commit PC state of a specific thread. */
    const PCStateBase &pcState(ThreadID tid);

    /** Initiates a squash of all in-flight instructions for a given
     * thread.  The source of the squash is an external update of
     * state through the TC.
     */
    void squashFromTC(ThreadID tid);

    /** Function to add instruction onto the head of the list of the
     *  instructions.  Used when new instructions are fetched.
     */
    void addInst(const DynInstPtr &inst);
    void insertInstBefore(const DynInstPtr &inst, const DynInstPtr &before);

    /** Function to tell the CPU that an instruction has completed. */
    void instDone(ThreadID tid, const DynInstPtr &inst);

    /** Remove an instruction from the front end of the list.  There's
     *  no restriction on location of the instruction.
     */
    void removeFrontInst(const DynInstPtr &inst);

    /** Remove all instructions that are not currently in the ROB.
     *  There's also an option to not squash delay slot instructions.*/
    void removeInstsNotInROB(ThreadID tid);

    /** Remove all instructions younger than the given sequence number. */
    void removeInstsUntil(const InstSeqNum &seq_num, ThreadID tid);

    /** Removes the instruction pointed to by the iterator. */
    void squashInst(DynInst *inst, ThreadID tid);
    void queueInstRemoval(DynInst *inst);

    /** Cleans up all instructions on the remove list. */
    void cleanUpRemovedInsts();

    /** Debug function to print all instructions on the list. */
    void dumpInsts();

  public:
#ifndef NDEBUG
    /** Count of total number of dynamic instructions in flight. */
    int instcount;
#endif

    /** List of all the instructions in flight. */
    DynInstPtr flightHead;
    DynInst *flightTail = nullptr;
    bool instListEmpty() const { return !flightHead; }

    /** List of all the instructions that will be removed at the end of this
     *  cycle.
     */
    std::queue<DynInst *> removeList;

#ifdef GEM5_DEBUG
    /** Debug structure to keep track of the sequence numbers still in
     * flight.
     */
    std::set<InstSeqNum> snList;
#endif

    /** Records if instructions need to be removed this cycle due to
     *  being retired or squashed.
     */
    bool removeInstsThisCycle;

  protected:
    /** The branch and PC address calculation stage. */
    BAC bac;

    /** The Fetch taget queue. */
    FTQ ftq;

    /** The fetch stage. */
    Fetch fetch;

    /** The decode stage. */
    Decode decode;

    /** The dispatch stage. */
    Rename rename;

    /** The issue/execute/writeback stages. */
    IEW iew;

    /** The commit stage. */
    Commit commit;

    /** The register file. */
    PhysRegFile regFile;

    /** The free list. */
    UnifiedFreeList freeList;

    /** The rename map. */
    PerThreadUnifiedRenameMap renameMap;

    /** The commit rename map. */
    PerThreadUnifiedRenameMap commitRenameMap;

    /** The re-order buffer. */
    ROB rob;

    /** Active Threads List */
    std::list<ThreadID> activeThreads;

    /**
     *  This is a list of threads that are trying to exit. Each thread id
     *  is mapped to a boolean value denoting whether the thread is ready
     *  to exit.
     */
    std::unordered_map<ThreadID, bool> exitingThreads;

    /** Integer Register Scoreboard */
    Scoreboard scoreboard;

    std::vector<BaseISA *> isa;

  public:
    bool renameRedirectPending(ThreadID tid) const
    { return rename.redirectPending(tid); }
    bool usesFoldedInput(const DynInstPtr &inst, uint64_t inputs) const
    { return rename.usesFoldedInput(inst, inputs); }
    void cancelFrontendDeliveries(ThreadID tid, InstSeqNum through)
    { rename.cancelDeliveriesAfter(tid, through); }

    /** Enum to give each stage a specific index, so when calling
     *  activateStage() or deactivateStage(), they can specify which stage
     *  is being activated/deactivated.
     */
    enum StageIdx
    {
        BACIdx,
        FetchIdx,
        DecodeIdx,
        RenameIdx,
        IEWIdx,
        CommitIdx,
        NumStages
    };

    void refreshPipelineWake();

    /** Feedback from later stages to earlier observers. */
    StageLink<TimeStruct> feedback;

    /** The fetch stage's instruction queue. */
    StageLink<FetchStruct> fetchQueue;

    /** The decode stage's instruction queue. */
    StageLink<DecodeStruct> decodeQueue;

    /** The rename stage's instruction queue. */
    StageLink<RenameStruct> renameQueue;

    /** The IEW stage's instruction queue. */
    StageLink<IEWStruct> iewQueue;

  private:
    /** The activity recorder; used to tell if the CPU has any
     * activity remaining or if it can go to idle and deschedule
     * itself.
     */
    ActivityRecorder activityRec;

  public:
    /** Records communication activity this cycle. */
    void activityThisCycle() { activityRec.activity(); }

    void
    releaseBranchCheckpoint(ThreadID tid, InstSeqNum sequence)
    {
        rename.releaseCheckpoint(tid, sequence);
    }

    /** Changes a stage's status to active within the activity recorder. */
    void
    activateStage(const StageIdx idx)
    {
        activityRec.activateStage(idx);
    }

    /** Changes a stage's status to inactive within the activity recorder. */
    void
    deactivateStage(const StageIdx idx)
    {
        activityRec.deactivateStage(idx);
    }

    /** Wakes the CPU, rescheduling the CPU if it's not already active. */
    void wakeCPU();
    void wakePipeline(bool changed_clock = false);
    void clockPeriodUpdated() override;

    virtual void wakeup(ThreadID tid) override;

    /** Gets a free thread id. Use if thread ids change across system. */
    ThreadID getFreeTid();

    /**
     * Get whether a thread is in user mode.
     *
     * @param tid The thread id
     * @return true if the thread is in user mode, false otherwise
     */
    bool inUserMode(ThreadID tid);

  public:
    /** Returns a pointer to a thread context. */
    gem5::ThreadContext *
    tcBase(ThreadID tid)
    {
        return thread[tid]->getTC();
    }

    /** The global sequence number counter. */
    InstSeqNum globalSeqNum;

    // Writable ThreadContext access to RSP exposes the logical, not PRF, value.
    std::vector<RegVal> stackRspShadow;
    std::vector<bool> stackRspPending;
    void flushStackRsp(ThreadID tid);

    // A writable ThreadContext view must survive until its caller has
    // returned. Materialization waits for architectural squash before it
    // changes speculative mappings or any shared physical register.
    struct SegmentContextWrite { RegVal value = 0; bool pending = false; };
    std::array<std::map<RegId, SegmentContextWrite>, MaxThreads> segmentContextWrites;
    std::array<bool, MaxThreads> segmentContextSafe{};
    std::array<bool, MaxThreads> segmentContextNeedsRelease{};
    std::array<uint64_t, MaxThreads> segmentSquashEpoch{};
    std::array<uint64_t, MaxThreads> segmentSquashRequired{};
    std::array<uint64_t, MaxThreads> segmentSquashCompleted{};
    std::array<InstSeqNum, MaxThreads> segmentRetiredThrough{};
    bool flushSegmentContextWrites(ThreadID tid);
    bool compactSegmentContext(ThreadID tid);
    void noteSegmentContextWrite(ThreadID tid);
    void segmentContextSquashed(ThreadID tid, uint64_t epoch, InstSeqNum retired)
    {
        segmentContextSafe[tid] = segmentContextNeedsRelease[tid] = true;
        segmentSquashRequired[tid] = epoch;
        segmentRetiredThrough[tid] = retired;
    }

    /** The global FT sequence number counter. */
    FTSeqNum globalFTSeqNum;

    /** Pointer to the checker, which can dynamically verify
     * instruction results at run time.  This can be set to NULL if it
     * is not being used.
     */
    gem5::Checker<DynInstPtr> *checker;

    /** Pointer to the system. */
    System *system;

    /** Pointers to all of the threads in the CPU. */
    std::vector<ThreadState *> thread;

    /** Threads Scheduled to Enter CPU */
    std::list<int> cpuWaitList;

    /** The cycle that the CPU was last running, used for statistics. */
    Cycles lastRunningCycle;

    /** The tick event is being serviced and must not be scheduled again now. */
    bool tickInProgress = false;
    Tick iqSelectionFinishedAt = MaxTick;

    /** The cycle that the CPU was last activated by a new thread*/
    Tick lastActivatedCycle;

    /** Mapping for system thread id to cpu id */
    std::map<ThreadID, unsigned> threadMap;

    /** Available thread ids in the cpu*/
    std::vector<ThreadID> tids;

    /** CPU pushRequest function, forwards request to LSQ. */
    Fault
    pushRequest(const DynInstPtr& inst, bool isLoad, uint8_t *data,
                unsigned int size, Addr addr, Request::Flags flags,
                uint64_t *res, AtomicOpFunctorPtr amo_op = nullptr,
                const std::vector<bool>& byte_enable=std::vector<bool>())

    {
        return iew.ldstQueue.pushRequest(inst, isLoad, data, size, addr,
                flags, res, std::move(amo_op), byte_enable);
    }

    Fault
    writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size)
    {
        return iew.ldstQueue.writeStoreData(inst, data, size);
    }

    /** Used by the fetch unit to get a hold of the instruction port. */
    Port &
    getInstPort() override
    {
        return fetch.getInstPort();
    }

    /** Get the dcache port (used to find block size for translations). */
    Port &
    getDataPort() override
    {
        return iew.ldstQueue.getDataPort();
    }

    struct CPUStats : public statistics::Group
    {
        CPUStats(CPU *cpu);

        /** Stat for total number of times the CPU is descheduled. */
        statistics::Scalar timesIdled;
        statistics::Scalar skippedCycles;
        /** Stat for total number of cycles the CPU spends descheduled. */
        statistics::Scalar idleCycles;
        /** Stat for total number of cycles the CPU spends descheduled due to a
         * quiesce operation or waiting for an interrupt. */
        statistics::Scalar quiesceCycles;
    } cpuStats;

    struct UnhaltedClockStats : public statistics::Group
    {
        explicit UnhaltedClockStats(CPU *cpu);
        void setActive(ThreadID tid, bool active);
        void account();
        void preDumpStats() override;
        void resetStats() override;
        CPU *owner;
        std::array<bool, MaxThreads> running{};
        std::array<uint64_t, MaxThreads> lastCycle{};
        std::array<Tick, MaxThreads> lastTick{};
        statistics::Scalar THREAD, REF_TSC, PAUSE_INST, PAUSE, C0_WAIT;
        void accountPause(uint64_t cycles)
        {
            PAUSE += cycles;
            C0_WAIT += cycles;
        }
        statistics::Scalar DISTRIBUTED, ONE_THREAD_ACTIVE, REF_DISTRIBUTED;
    } unhaltedClockStats;

    struct InterruptStats : public statistics::Group
    {
        explicit InterruptStats(CPU *cpu);
        void sample(ThreadID tid);
        void preDumpStats() override;
        void resetStats() override;
        CPU *owner;
        statistics::Scalar RECEIVED, MASKED, PENDING_AND_MASKED;
        std::array<bool, MaxThreads> masked{}, pending{};
        std::array<uint64_t, MaxThreads> edge{};
    } interruptStats;

    struct AssistStats : public statistics::Group
    {
        explicit AssistStats(CPU *cpu);
        statistics::Scalar PAGE_FAULT, FP;
    } assistStats;

    struct TopdownStats : public statistics::Group {
        explicit TopdownStats(CPU *cpu);
        const unsigned width;
        statistics::Scalar SLOTS, BACKEND_BOUND_SLOTS, MEMORY_BOUND_SLOTS;
        statistics::Scalar BAD_SPEC_SLOTS, BR_MISPREDICT_SLOTS;
        statistics::Scalar revokedSlots, recoverySlots;
        void blocked(uint64_t cycles, bool memory);
        void speculative(uint64_t slots, bool branch, bool recovery);
    } topdownStats;

    struct MachineClearStats : public statistics::Group {
        explicit MachineClearStats(CPU *cpu);
        statistics::Scalar COUNT, MEMORY_ORDERING;
        statistics::Scalar snoop, SMC, other, orderingCandidates;
        struct Resume {
            Addr pc;
            bool user;
        };
        std::array<std::vector<Resume>, MaxThreads> pendingReturns;
        void enter(ThreadID tid, Addr pc, bool user);
        void retire(ThreadID tid, const StaticInst &op, Addr pc, bool user);
    } machineClearStats;
    struct RecoveryStats : public statistics::Group {
        explicit RecoveryStats(CPU *cpu);
        CPU *owner;
        enum class Phase { Idle, Recovering, Resteering };
        struct Episode {
            Phase phase = Phase::Idle;
            RecoveryCause cause = RecoveryCause::None;
            InstSeqNum sequence = 0;
            InstSeqNum restartSequence = ~InstSeqNum(0);
            bool sawAllocatorSquash = false;

            bool branchSlots() const
            {
                return cause == RecoveryCause::Branch ||
                       cause == RecoveryCause::Direction;
            }
        };
        std::array<Episode, MaxThreads> episodes{};
        // IEW delivery and IQ grant can both occur after Rename has
        // allocated. A direct delivery need never receive an IQ grant.
        std::array<InstSeqNum, MaxThreads> deliveryFloor{}, issueFloor{};
        std::array<RecoverySignal, MaxThreads> signals{};
        uint64_t lastCycle = 0;
        statistics::Scalar RECOVERY_CYCLES, CLEAR_RESTEER_CYCLES;
        statistics::Scalar CLEARS_COUNT, UNKNOWN_BRANCH_CYCLES, UOP_DROPPING;
        statistics::Scalar superseded;
        statistics::Scalar accepted, acceptedBranch, acceptedUnknown;
        statistics::Scalar resteerToAllocation, firstAllocations;
        statistics::Scalar firstDeliveries, deliverySuperseded;
        statistics::Scalar resteerToIssue, firstIssues;
        statistics::Scalar issueSuperseded;
        void account();
        void accept(ThreadID tid, InstSeqNum sequence, RecoveryCause cause);
        void allocatorState(ThreadID tid, bool squashing);
        void revoked(ThreadID tid, unsigned slots);
        void restarted(ThreadID tid);
        void allocated(const DynInstPtr &inst);
        void delivered(const DynInstPtr &inst);
        void issued(const DynInstPtr &inst);
        bool branchRecovery(ThreadID tid) const;
        bool pending(ThreadID tid) const;
        void preDumpStats() override;
        void resetStats() override;
    } recoveryStats;

    struct BranchInstStats : public statistics::Group
    {
        explicit BranchInstStats(CPU *cpu);
        statistics::Scalar ALL_BRANCHES, ALL_BRANCHES_USER;
        statistics::Scalar COND, INDIRECT, NEAR_RETURN;
        statistics::Scalar COND_TAKEN, COND_NTAKEN, NEAR_CALL, NEAR_TAKEN;
        statistics::Scalar FAR_BRANCH, unresolvedDirection;
    } branchInstStats;

    struct BranchMispStats : public statistics::Group
    {
        explicit BranchMispStats(CPU *cpu);
        statistics::Scalar ALL_BRANCHES, COND, INDIRECT, RET;
        statistics::Scalar COND_TAKEN, COND_NTAKEN, INDIRECT_CALL, NEAR_TAKEN;
    } branchMispStats;

    struct InstRetiredStats : public statistics::Group
    {
        explicit InstRetiredStats(CPU *cpu);
        statistics::Scalar ANY, NOP, MACRO_FUSED;
        statistics::Scalar REP_ITERATION, repProgressUpdates, repProgressElements;
        statistics::Scalar repOrdinaryElements;
        statistics::Scalar repAdditionalCopyLines;
    } instRetiredStats;
    struct Misc2RetiredStats : public statistics::Group {
        explicit Misc2RetiredStats(CPU *cpu);
        statistics::Scalar LFENCE;
    } misc2RetiredStats;
    struct MemoryUopRetiredStats : public statistics::Group {
        explicit MemoryUopRetiredStats(CPU *cpu);
        statistics::Scalar ANY, modelLoad, modelStore, modelAtomic, modelPrefetch;
    } memoryUopRetiredStats;
    struct LoadLatencyStats : public statistics::Group {
        explicit LoadLatencyStats(CPU *cpu);
        void retire(const DynInstPtr &inst, Tick period);
        statistics::Scalar STORE_SAMPLE, eligible, missingTiming;
        statistics::Scalar LOAD_LATENCY;
        // The powers of two are catalog events. Intermediate points
        // bracket forwarding, completion and queueing boundaries.
        static constexpr unsigned cut[] = {
            2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
            22, 23, 24, 28, 32, 40, 48, 56, 64, 96, 128, 160, 192, 224,
            256, 288, 320, 384, 448, 512, 1024, 2048
        };
        std::array<std::unique_ptr<statistics::Scalar>, std::size(cut)> greater;
    } loadLatencyStats;
    struct FrontendRetiredStats : public statistics::Group {
        explicit FrontendRetiredStats(CPU *cpu);
        statistics::Scalar ANY_DSB_MISS, DSB_MISS;
        statistics::Scalar L1I_MISS, L2_MISS, ITLB_MISS, STLB_MISS;
        statistics::Scalar UNKNOWN_BRANCH, LATENCY_GE_2_BUBBLES_GE_1;
        statistics::Scalar MS_FLOWS;
        statistics::Scalar LATENCY_GE_1, LATENCY_GE_2, LATENCY_GE_4;
        statistics::Scalar LATENCY_GE_8, LATENCY_GE_16, LATENCY_GE_32;
        statistics::Scalar LATENCY_GE_64, LATENCY_GE_128;
        statistics::Scalar LATENCY_GE_256, LATENCY_GE_512;
    } frontendRetiredStats;
    struct DecodeStats : public statistics::Group {
        explicit DecodeStats(CPU *cpu);
        statistics::Scalar LCP, MS_BUSY;
        statistics::Group instDecoded, uopsDecoded, idqBubbles, switches;
        statistics::Scalar DECODERS, DEC0_UOPS, CORE, zeroDelivery;
        statistics::Scalar CYCLES_FE_WAS_OK, PENALTY_CYCLES;
        // Rename advertises the normal receiver first. A live control
        // store can supply it later on the same edge, before sampling.
        std::optional<unsigned> deficit;
        void count(unsigned missing, uint64_t cycles);
        void sample();
    } decodeStats;
    struct IcacheStallStats : public statistics::Group {
        explicit IcacheStallStats(CPU *cpu);
        CPU *owner;
        statistics::Group data, tag;
        statistics::Scalar dataStalls, dataPeriods, tagStalls;
        statistics::Scalar isb, tagTranslation, fullRefills;
        void preDumpStats() override;
    } icacheStallStats;
    struct LoadBlockedStats : public statistics::Group {
        explicit LoadBlockedStats(CPU *cpu);
        CPU *owner;
        statistics::Scalar ADDRESS_ALIAS, STORE_FORWARD, sqForwardChecksBlocked;
        statistics::Scalar bufferForwardChecksBlocked;
        statistics::Scalar distinctBlockedLoads, publicationWaits;
        statistics::Scalar publicationWaitCycles, publicationReissues;
        statistics::Scalar modelUnresolvedStoreWaits;
        statistics::Scalar modelPhysicalUnknown;
        statistics::Scalar modelSplitCompletionDelayed;
        statistics::Scalar modelSplitAssemblyQueued, modelSplitAssemblyDispatched;
        statistics::Scalar modelSplitAssemblySquashed;
        statistics::Scalar modelSplitResourceAcquired, modelSplitResourceReleased;
        statistics::Scalar NO_SR, modelSplitResourceLive;
        statistics::Scalar modelSplitResourceCancelled;
        void preDumpStats() override;
    } loadBlockedStats;
    struct BaClearStats : public statistics::Group {
        explicit BaClearStats(CPU *cpu);
        statistics::Scalar ANY;
    } baClearStats;
    struct SoftwarePrefetchStats : public statistics::Group {
        explicit SoftwarePrefetchStats(CPU *cpu);
        statistics::Scalar NTA, T0, T1_T2, PREFETCHW, ANY;
        statistics::Scalar modelFirstActions, modelRepeatedActions, modelRetiredHints;
    } softwarePrefetchStats;
    struct FpArithmeticStats : public statistics::Group {
        explicit FpArithmeticStats(CPU *cpu);
        statistics::Scalar SCALAR_DOUBLE, SCALAR_SINGLE;
        statistics::Scalar PACKED_128B_DOUBLE, PACKED_128B_SINGLE;
        statistics::Scalar SCALAR, VECTOR, FOUR_FLOPS;
        statistics::Scalar mxcsrDazFtz, mxcsrOther;
    } fpArithmeticStats;
    struct FpDispatchedStats : public statistics::Group {
        explicit FpDispatchedStats(CPU *cpu);
        statistics::Scalar PORT_0, PORT_1, PORT_5, unmappedActions;
    } fpDispatchedStats;
    struct IntegerVectorRetiredStats : public statistics::Group {
        explicit IntegerVectorRetiredStats(CPU *cpu);
        statistics::Scalar ADD_128, BIT_128;
    } integerVectorRetiredStats;

    struct UopsRetiredStats : public statistics::Group {
        explicit UopsRetiredStats(CPU *cpu);
        CPU *owner;
        statistics::Scalar SLOTS, CYCLES, STALLS;
        std::array<uint64_t, MaxThreads> sampledThrough{};
        void sample(ThreadID tid, uint64_t now);
        statistics::Scalar HEAVY, MS, completedGroups, interruptedGroups;
        statistics::Scalar faultInterruptedGroups, interruptedInstructions;
        std::array<ActionCycle, MaxThreads> activity{};
        void preDumpStats() override;
        void resetStats() override {
            statistics::Group::resetStats();
            activity = {};
        }
    } uopsRetiredStats;
    struct IdqStats : public statistics::Group {
        explicit IdqStats(CPU *cpu);
        statistics::Scalar MITE_UOPS, DSB_UOPS, MS_UOPS;
        statistics::Scalar MITE_CYCLES_ANY, MITE_CYCLES_OK;
        statistics::Scalar DSB_CYCLES_ANY, DSB_CYCLES_OK, MS_CYCLES_ANY;
        statistics::Vector msDeliveryCyclesGE;
        statistics::Scalar MS_SWITCHES, knownMicrocodeUnits;
        statistics::Scalar inferredMicrocodeUnits;
        std::array<ActionCycle, 3> activity{};
        ActionCycle msBusy;
        void resetStats() override {
            statistics::Group::resetStats();
            activity = {};
            msBusy = {};
        }
    } idqStats;
    struct UopsIssuedStats : public statistics::Group {
        explicit UopsIssuedStats(CPU *cpu);
        statistics::Scalar ANY, CYCLES;
        statistics::Vector deliveryCyclesGE;
        statistics::Scalar ratGroups, ratBypassSlots;
        statistics::Scalar iqReissues;
        std::array<ActionCycle, MaxThreads> activity{};
        void resetStats() override {
            statistics::Group::resetStats();
            activity = {};
        }
    } uopsIssuedStats;
    struct UopsExecutedStats : public statistics::Group {
        explicit UopsExecutedStats(CPU *cpu);
        CPU *owner;
        statistics::Scalar THREAD, CYCLES_GE_1, CYCLES_GE_2;
        statistics::Scalar CYCLES_GE_3, CYCLES_GE_4;
        statistics::Scalar CORE, CORE_CYCLES_GE_1, CORE_CYCLES_GE_2;
        statistics::Scalar CORE_CYCLES_GE_3, CORE_CYCLES_GE_4;
        statistics::Scalar STALLS, X87, unmappedPortActions;
        ActionCycle coreActivity;
        std::array<ActionCycle, MaxThreads> activity{};
        void preDumpStats() override;
        void resetStats() override {
            statistics::Group::resetStats();
            activity = {};
            coreActivity = {};
        }
    } uopsExecutedStats;
    struct CycleActivityStats : public statistics::Group {
        explicit CycleActivityStats(CPU *cpu);
        CPU *owner;
        bool collectDemandEvents = false;
        std::optional<bool> observedL1Fill;
        // L1 miss, L2 miss, LLC lookup miss, admitted, L1 unknown,
        // and demand reads confirmed to be waiting for memory at home.
        // The last pair tracks demand followers of prefetch L2/home misses.
        std::array<std::array<unsigned, 8>, MaxThreads> demandOutstanding{};
        std::array<DemandVisibility, MaxThreads> knownMisses;
        std::array<DemandVisibility, MaxThreads> parentMisses;
        statistics::Scalar STALLS_TOTAL, STALLS_L1D_MISS, STALLS_L2_MISS;
        statistics::Scalar STALLS_L3_MISS, CYCLES_L1D_MISS;
        statistics::Scalar modelPacketL1MissCycles;
        statistics::Scalar modelLlcLookupStalls, modelHomeReadCycles;
        statistics::Scalar modelHomeReadStalls, modelKnownReadCycles;
        statistics::Scalar modelMissingL2Send;
        statistics::Scalar CYCLES_L2_MISS, CYCLES_MEM_ANY;
        statistics::Scalar admittedLoadCycles, translationWithoutPacket;
        statistics::Scalar localLoadCycles;
        statistics::Scalar unresolvedL1Cycles, noActionUnresolvedL1Cycles;
        statistics::Scalar acceptedDemandPackets, completedDemandPackets;
        statistics::Scalar squashedDemandResponses, outstandingLoads;
        statistics::Scalar outstandingL1Misses, outstandingL2Misses, outstandingL3Misses;
        void demandChange(ThreadID tid, unsigned kind, int change, Tick notice);
        void preDumpStats() override;
        void resetStats() override;
    } cycleActivityStats;
    struct MemoryActivityStats : public statistics::Group {
        explicit MemoryActivityStats(CPU *cpu);
        statistics::Scalar CYCLES_L1D_MISS, STALLS_L1D_MISS;
        statistics::Scalar STALLS_L2_MISS, STALLS_L3_MISS;
    } memoryActivityStats;
    struct FerrerCoherenceStats : public statistics::Group {
        explicit FerrerCoherenceStats(CPU *cpu);
        CPU *owner;
        bool collect = false;
        // Memory, invalidation, forwarded GetX, forwarded GetS.
        std::array<std::array<unsigned, 4>, MaxThreads> outstanding{};
        statistics::Scalar eligible, FwdInv, FwdGetX, FwdGetS, Other, overlap;
        statistics::Scalar memoryPending, invalidationPending, getXPending, getSPending;
        void change(ThreadID tid, unsigned kind, int delta);
        void preDumpStats() override;
        void resetStats() override;
    } ferrerCoherenceStats;
    struct UopsDispatchedStats : public statistics::Group {
        explicit UopsDispatchedStats(CPU *cpu);
        statistics::Scalar PORT_0, PORT_1, PORT_2_3_10, PORT_4_9;
        statistics::Scalar PORT_5_11, PORT_6, PORT_7_8;
        statistics::Scalar modelForwardStore, modelForwardInteger;
    } uopsDispatchedStats;

    struct RsStats : public statistics::Group {
        explicit RsStats(CPU *cpu);
        CPU *owner;
        statistics::Scalar EMPTY, EMPTY_COUNT, modelEmptyStarts, modelEmptyActive,
            modelEmptyStoreFull;
        void preDumpStats() override;
    } rsStats;
    struct ExecutionActivityStats : public statistics::Group {
        explicit ExecutionActivityStats(CPU *cpu);
        CPU *owner;
        statistics::Scalar PORTS_UTIL_1, PORTS_UTIL_2, PORTS_UTIL_3, PORTS_UTIL_4;
        statistics::Scalar rsEmptyNoActionCycles, rsNonemptyNoActionCycles;
        statistics::Scalar BOUND_ON_LOADS, BOUND_ON_STORES, EXE_BOUND_0_PORTS;
        statistics::Scalar noActionLoadCompletionOnlyCycles;
        statistics::Scalar noActionFullStoreCycles, fullStoreNoResponse;
        statistics::Scalar loadTranslationCycles, loadAdmissionCycles;
        statistics::Scalar loadResponseCycles, loadCompletionCycles;
        statistics::Scalar noActionLoadTranslationCycles, noActionLoadAdmissionCycles;
        statistics::Scalar noActionLoadResponseCycles, noActionLoadCompletionCycles;
        statistics::Scalar noActionLoadOperandWaitCycles, noActionLoadOperandOnlyCycles;
        statistics::Scalar noActionLoadStoreAddressWaitCycles;
        struct Residency {
            unsigned loadStages = 0;
            bool nonempty = false;
            bool loadOperandWait = false;
            bool storesFull = false;
        };
        struct Sample {
            Residency queues;
            bool backendBlocked = false;
            bool memoryBlocked = false;
            bool storeBlocked = false;
            bool rsStateKnown = false;
            bool lastAccountedRsNonempty = false;
            unsigned actions = 0;
        };
        std::array<Sample, MaxThreads> samples{};
        Residency parkedQueues;
        Residency residency(ThreadID tid) const;
        void beginWait() { parkedQueues = residency(0); }
        uint64_t lastCycle = 0;
        bool valid = false;
        void accountUntil(uint64_t now);
        void account();
        void observe();
        void action(ThreadID tid);
        void preDumpStats() override;
        void resetStats() override;
    } executionActivityStats;
    struct DividerStats : public statistics::Group {
        explicit DividerStats(CPU *cpu);
        CPU *owner;
        unsigned integerBusy = 0, floatingBusy = 0;
        uint64_t lastCycle = 0;
        statistics::Scalar IDIV_ACTIVE, FPDIV_ACTIVE, DIV_ACTIVE;
        void account();
        void start(bool floating);
        void finish(bool floating);
        void preDumpStats() override;
        void resetStats() override;
    } dividerStats;

    void recordFrontendDelivery(const FrontendRecord &record,
                                unsigned units, uint64_t cycle);
    void recordFrontendDelivery(FrontendSource source, unsigned units,
                                uint64_t cycle);
    void recordMsBusy()
    {
        if (!idqStats.msBusy.add(uint64_t(curCycle()), 1))
            ++decodeStats.MS_BUSY;
    }
    bool serialSetup(ThreadID tid) const
    {
        return rename.awaitingDirection(tid) || iew.instQueue.serialBlocked(tid);
    }
    void recordAllocatedUops(unsigned count, const DynInstPtr &inst);
    void recordRatSlots(ThreadID tid, unsigned count);
    void recordMicrocodeProgress(ThreadID tid, SerialService::Progress p);
    void recordPortGrant(const DynInstPtr &inst, int port, bool internal = false);
    void recordExecutionStart(const DynInstPtr &inst);
    void completeInternalLoadValue(const DynInstPtr &inst);
    void releaseTemporaryEntry(PhysRegIdPtr reg) { freeList.releaseEntry(reg); }
    struct PendingRetirement {
        RepService rep;
        uint64_t repCompleted = 0;
        unsigned repControl = 0, repHeavy = 0;
        unsigned consumeHeavy(unsigned slots)
        {
            const unsigned count = std::min(repHeavy, slots);
            repHeavy -= count;
            return count;
        }
        InstSeqNum key = 0;
        unsigned members = 0;
        bool retiredUops = false;
        bool dsbMiss = false;
        // A sequential run in a missed 64-byte DSB region has one owner.
        Addr nextDsbMiss = MaxAddr;
        bool dsbRunExposed = false;
        unsigned emptyDeliveryGap = 0;
        uint8_t fetchMisses = 0;
        bool unknownBranch = false, afterBubbles = false;
        std::shared_ptr<bool> dsbMissExposed;
    };
    std::array<PendingRetirement, MaxThreads> pendingRetirement{};
    unsigned retireRepControl(ThreadID tid, unsigned available);
    void recordRetiredUops(const DynInstPtr &inst);
    void discardRetirement(ThreadID tid, bool fault = false);

    struct MoveEliminationStats : public statistics::Group
    {
        explicit MoveEliminationStats(CPU *cpu);
        statistics::Scalar accepted, retired;
    } moveEliminationStats;

    struct MemoryInstRetiredStats : public statistics::Group
    {
        explicit MemoryInstRetiredStats(CPU *cpu);
        statistics::Scalar ALL_LOADS, ALL_LOADS_USER, ALL_STORES;
        statistics::Scalar softwarePrefetch, readModifyWrite;
        statistics::Scalar ANY, SPLIT_LOADS, SPLIT_STORES, LOCK_LOADS;
        statistics::Scalar modelMxcsrStores;
        statistics::Scalar STLB_MISS_LOADS, STLB_MISS_STORES;
        statistics::Scalar stlbLookupMissLoads, stlbLookupMissStores;
        statistics::Scalar stlbWalkFollowerLoads, stlbWalkBothLoads;
        statistics::Scalar stlbWalkFollowerStores, stlbWalkBothStores;
        statistics::Scalar ALL_STORES_USER, ALL_STORES_NONUSER, ALL_STORES_MIXED;
    } memoryInstRetiredStats;
    struct StoreRetiredStats : public statistics::Group
    {
        explicit StoreRetiredStats(CPU *cpu);
        statistics::Scalar L2_HIT, readyBeforeRelease;
        statistics::Scalar inFlightAtRelease, afterRelease;
    } storeRetiredStats;
    struct MemoryLoadRetiredStats : public statistics::Group
    {
        explicit MemoryLoadRetiredStats(CPU *cpu);
        statistics::Scalar L1_HIT, L1_HIT_NO_FORWARD, L1_OBSERVED_HIT;
        statistics::Scalar L1_MISS, L2_HIT, L2_MISS, L3_HIT, L3_MISS, FB_HIT;
        statistics::Scalar L1_HIT_GAP, L1_MISS_GAP, FB_HIT_GAP;
        statistics::Scalar L2_HIT_GAP, L2_MISS_GAP, L3_HIT_GAP, L3_MISS_GAP;
        statistics::Scalar sourceL1I, sourceL3Merged, sourceL3Fallback;
        statistics::Scalar storeForward, sourceIncompleteResponse;
        statistics::Vector sharedFillServiceSource;
        statistics::Vector terminalReasons;
        statistics::Scalar sourceUnobservedL1, sourceMixedLocalEvents;
        statistics::Scalar sourceSequencerShared, sourceOtherTerminal;
        statistics::Scalar sourcePermissionUpgrade, sourceRemoteSupply;
        statistics::Scalar sourcePrefetchInFlight;
        statistics::Scalar sourceL2AssociationGap, sourceL3AssociationGap;
    } memoryLoadRetiredStats;
    struct MemoryLoadL3HitRetiredStats : public statistics::Group
    {
        explicit MemoryLoadL3HitRetiredStats(CPU *cpu);
        statistics::Scalar XSNP_FWD, XSNP_NONE, XSNP_NO_FWD;
        statistics::Scalar XSNP_FWD_GAP, XSNP_NONE_GAP, XSNP_NO_FWD_GAP;
        statistics::Scalar cleanPeer;
    } memoryLoadL3HitRetiredStats;
    struct MemoryLoadL3MissRetiredStats : public statistics::Group
    {
        explicit MemoryLoadL3MissRetiredStats(CPU *cpu);
        statistics::Scalar LOCAL_DRAM, sourceUnclassified, LOCAL_DRAM_GAP;
    } memoryLoadL3MissRetiredStats;
    struct MemoryLoadCompletedStats : public statistics::Group
    {
        explicit MemoryLoadCompletedStats(CPU *cpu);
        statistics::Scalar L1_MISS_ANY;
    } memoryLoadCompletedStats;
    // Read-only samples at installation and at marker retirement. The
    // intervening instructions may service a pending guest interrupt.
    struct FirstReadStats : public statistics::Group
    {
        FirstReadStats(CPU *cpu, unsigned code_blocks);
        void record(const DynInstPtr &inst, uint8_t source);
        static constexpr unsigned MaxRows = 65536;
        static constexpr unsigned MaxFetch = 4096;
        static constexpr unsigned RecentFills = 128;
        const unsigned codeBlocks;
        statistics::Vector2d samples, fetchMisses, sharedFills, codeLines;
        statistics::Scalar dropped, fetchDropped;
        struct Tags
        {
            std::unordered_set<Addr> readable, l2Tags;
            std::unordered_map<Addr, uint8_t> homeTags;
            std::map<Addr, Addr> dtlb, stlb;
            bool cacheObserved = false, l2Observed = false, homeObserved = false;
            uint16_t mask(Addr va, Addr pa) const;
        } atStart;
        std::optional<Tags> atRestore;
        std::unordered_set<Addr> lines, pages;
        unsigned rows = 0, responses = 0;
        uint64_t fills = 0;
        Tick start = 0;
    };
    std::optional<FirstReadStats> firstReads;
    struct PendingMemoryRetirement {
        bool load = false, store = false;
        bool prefetch = false;
        bool splitLoad = false, splitStore = false, lockedLoad = false;
        bool stlbMissLoad = false, stlbMissStore = false;
        bool stlbWalkLeaderLoad = false, stlbWalkFollowerLoad = false;
        bool stlbWalkLeaderStore = false, stlbWalkFollowerStore = false;
        bool storeUserSeen = false, storeNonuserSeen = false;
        bool physicalL1Hit = false, l1HitWithoutForward = false;
        uint8_t sources = 0, sourceGaps = 0;
        uint8_t sharedFillSources = 0, l3Suppliers = 0;
        uint8_t missingSources = 0, missingSuppliers = 0;
        bool mergedL3 = false, fallbackL3 = false;
        bool sequencerShared = false, unobservedL1 = false, otherTerminal = false;
        uint32_t terminalReasons = 0;
        bool permissionUpgrade = false, remoteSupply = false;
        bool prefetchInFlight = false;
    };
    std::array<PendingMemoryRetirement, MaxThreads> pendingMemoryRetirement{};
    bool memoryObservationActive = false;
    void beginMemoryObservation();
    void endMemoryObservation();
    void recordMemoryRetirement(const DynInstPtr &inst);
    void recordCompletedLoad(const DynInstPtr &inst);
    bool iqSelectionFinishedThisTick() const
    { return iqSelectionFinishedAt == curTick(); }
    void releaseMemoryRetirement(const DynInstPtr &inst, bool squashed = false);
    void discardMemoryRetirement(ThreadID tid) { pendingMemoryRetirement[tid] = {}; }

    void recordBranchRetirement(const DynInstPtr &inst);
    struct PendingBranchRetirement {
        bool resolved = false, taken = false, mispredicted = false;
    };
    std::array<PendingBranchRetirement, MaxThreads> pendingBranchRetirement{};
    void discardBranchRetirement(ThreadID tid)
    { pendingBranchRetirement[tid] = {}; }

  public:

    // hardware transactional memory
    void htmSendAbortSignal(ThreadID tid, uint64_t htm_uid,
                            HtmFailureFaultCause cause) override;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_CPU_HH__
