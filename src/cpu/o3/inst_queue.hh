/*
 * Copyright (c) 2011-2012, 2014, 2025 Arm Limited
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

#ifndef __CPU_O3_INST_QUEUE_HH__
#define __CPU_O3_INST_QUEUE_HH__

#include <array>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <utility>
#include <vector>

#include "base/statistics.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/dep_graph.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/execution_batch.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/mem_dep_unit.hh"
#include "cpu/o3/ready_order.hh"
#include "cpu/o3/sml/stage_claim.hh"
#include "cpu/o3/internal_alu_work.hh"
#include "cpu/o3/serial_service.hh"
#include "cpu/op_class.hh"
#include "cpu/reg_class.hh"
#include "cpu/o3/stage_link.hh"
#include "enums/IQInsertionPolicy.hh"
#include "enums/SMTQueuePolicy.hh"
#include "mem/request.hh"
#include "sim/sim_object.hh"
#include "sim/eventq.hh"

namespace gem5
{

struct BaseO3CPUParams;
struct IQUnitParams;

namespace memory
{
class MemInterface;
} // namespace memory

namespace o3
{

class FUPool;
class IntegerDivider;
class CPU;
class IEW;
class TimedAction;
struct IntegerEndpoint;
struct OperandReadEndpoint;

class IQUnit : public SimObject
{
  public:
    IQUnit(const IQUnitParams &p);
    void setAllocationChangeFlag(bool &flag) { allocationChanged = &flag; }
    void setQueueIndex(unsigned index) { _queueIndex = index; }
    unsigned queueIndex() const { return _queueIndex; }

    void insert(const DynInstPtr &inst);
    void remove(const DynInstPtr &inst);
    unsigned releaseOneAction(const DynInstPtr &inst);
    void reserve(const DynInstPtr &inst);
    void cancelReservation(const DynInstPtr &inst);
    bool pendingAdmissions() const { return !reservations.empty(); }
    bool hasGroup(InstSeqNum group) const { return allocations.count(group); }
    unsigned reservationDemand(const DynInstPtr &inst) const;
    static constexpr unsigned NumCategories = 5;
    static constexpr unsigned LoadCategory = 1;
    static constexpr unsigned StoreDataCategory = 2;
    static constexpr unsigned MathCategory = 3;
    static constexpr unsigned LoadCategoryMask = 1u << LoadCategory;
    static constexpr unsigned StoreDataMask = 1u << StoreDataCategory;
    static constexpr unsigned MathCategoryMask = 1u << MathCategory;
    static constexpr unsigned StoreAddressMask = 1u << 4;
    static unsigned categoryMask(const DynInstPtr &inst);
    unsigned groupCategoryMask(InstSeqNum group) const;
    unsigned categoryFree(unsigned category) const;
    bool hasBatchRoom(unsigned width) const;
    bool hasCategoryRoom(const DynInstPtr &inst) const;
    unsigned groupMembers(InstSeqNum group) const { return allocations.at(group).members; }
    void cancelReservations(ThreadID tid, InstSeqNum through);

    unsigned
    numEntries() const
    {
        return _numEntries;
    }

    unsigned
    numFreeEntries() const
    {
        return _freeEntries;
    }

    unsigned
    numFreeEntries(ThreadID tid) const
    {
        return std::min(_freeEntries, maxEntries[tid] - count[tid]);
    }

    unsigned numFreeEntries(const DynInstPtr &inst) const;
    bool allows(const DynInstPtr &inst) const;
    bool allows(OpClass op_class) const;

    /** Returns the number of used entries for a thread. */
    unsigned
    getCount(ThreadID tid)
    {
        return count[tid];
    };
    // A load can retain the replay claim after its address has issued.
    // Only residents still waiting for a grant occupy an RS observation.
    unsigned getWaitingCount(ThreadID tid) const { return waitingCount[tid]; }
    void beginWaiting(ThreadID tid) { ++waitingCount[tid]; }
    void endWaiting(ThreadID tid)
    {
        assert(waitingCount[tid]);
        --waitingCount[tid];
    }

    /** Resets all instruction queue state. */
    void resetState();

    /** Resets max entries for all threads. */
    void resetEntries();

    /** Sets active threads list. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Number of entries needed for given amount of threads. */
    int entryAmount(ThreadID num_threads);

    FUPool *
    fuPool()
    {
        return _fuPool;
    }


  private:
    bool *allocationChanged = nullptr;
    unsigned _queueIndex = 0;

    /** IQ sharing policy for SMT. */
    SMTQueuePolicy iqPolicy;

    /** Number of Total Threads */
    ThreadID numThreads;

    /** Pointer to list of active threads. */
    std::list<ThreadID> *activeThreads;

    /** Number of free IQ entries left. */
    unsigned _freeEntries;

    /** The number of entries in the instruction queue. */
    unsigned _numEntries;
    statistics::Value occupiedSlots;

    /** Max IQ Entries Per Thread */
    unsigned maxEntries[MaxThreads];

    /** Per Thread IQ count */
    unsigned count[MaxThreads];
    std::array<unsigned, MaxThreads> waitingCount{};

    /** Function unit pool. */
    FUPool *_fuPool;
    std::array<bool, Num_OpClasses> admittedOpClasses{};
    std::array<unsigned, NumCategories> categoryCapacity{};
    std::array<unsigned, NumCategories> categoryUsed{};
    PendingClaims<DynInstPtr> reservations;
    struct SchedulerAllocation
    {
        ThreadID thread;
        unsigned slots;
        unsigned members;
        std::array<unsigned, NumCategories> categoryMembers{};
    };
    std::map<InstSeqNum, SchedulerAllocation> allocations;
    void releaseAllocation(const DynInstPtr &inst);
};

/**
 * A standard instruction queue class.  It holds ready instructions, in
 * order, in seperate priority queues to facilitate the scheduling of
 * instructions.  The IQ uses a separate linked list to track dependencies.
 * Similar to the rename map and the free list, it expects that
 * floating point registers have their indices start after the integer
 * registers (ie with 96 int and 96 fp registers, regs 0-95 are integer
 * and 96-191 are fp).  This remains true even for both logical and
 * physical register indices. The IQ depends on the memory dependence unit to
 * track when memory operations are ready in terms of ordering; register
 * dependencies are tracked normally. Right now the IQ also handles the
 * execution timing; this is mainly to allow back-to-back scheduling without
 * requiring IEW to be able to peek into the IQ. At the end of the execution
 * latency, the instruction is put into the queue to execute, where it will
 * have the execute() function called on it.
 * @todo: Make IQ able to handle multiple FU pools.
 */
class InstructionQueue
{
    friend class TimedAction;
    struct IQStats;
    // Before a first grant, the static binding and operand readiness suffice.
    // Only overlapping grants need distinct scratch storage. Splicing a
    // finished slot preserves its address and operand buffer capacity.
    std::list<TimedAction> activeActions, spareActions;
    struct ActionStep
    {
        DynInstPtr inst;
        TimedAction *action;
        void process();
    };
    struct FUCompletion
    {
        DynInstPtr inst;
        FUPool *freePool;
        int index;
        InstructionQueue *queue;
        void process();
    };
    struct ResultCompletion
    {
        DynInstPtr inst;
        InstructionQueue *queue;
        void process();
    };

    // Each family retains its own priority and cancellation rules.
    TimedAction &acquireAction(const DynInstPtr &inst);
    void releaseAction(const DynInstPtr &inst, TimedAction *action);
    EndpointQueue<ActionStep> actionSteps;
    // Selection can add next-edge checks before this edge is validated.
    // Keep both buckets allocated and compare absolute ticks across skips.
    struct ReadBatch
    {
        Tick due = MaxTick;
        std::vector<OperandReadEndpoint> records;
    };
    std::array<ReadBatch, 2> reads;
    unsigned firstRead = 0;
    EndpointQueue<FUCompletion> completions;
    EndpointQueue<ResultCompletion> resultCompletions;
    std::array<EndpointQueue<IntegerEndpoint>, 3> integerEndpoints;
    Tick nextInteger = MaxTick;
    Tick nextCandidate();
    Tick nextHint() const;

  public:
    // Typedef of iterator through the list of instructions.
    using ListIt = std::deque<DynInstPtr>::iterator;

    void scheduleInteger(IntegerEndpoint endpoint, Tick when);
    void scheduleRead(OperandReadEndpoint endpoint, Tick when);
    void scheduleCompletion(const DynInstPtr &inst);

    Tick nextSelectionDeadline();
    Tick nextExecutionDeadline() const;
    void deliver();
    void validateReads();
    bool selectionReady();
    void noIssue(uint64_t cycles = 1);
    unsigned openExecution();
    unsigned readyCount() const { return instsToExecute.size(); }
    void scheduleFpEnd(const DynInstPtr &inst, Tick when);
    void resumeTranslation(const DynInstPtr &inst);
    void recordCacheResume() { ++iqStats.cacheResumes; }
    void reserveExecutionFence(const DynInstPtr &inst);

    /** Constructs an IQ. */
    InstructionQueue(CPU *cpu_ptr, IEW *iew_ptr,
            const BaseO3CPUParams &params);

    /** Destructs the IQ. */
    ~InstructionQueue();

    /** Returns the name of the IQ. */
    std::string name() const;

    /** Resets all instruction queue state. */
    void resetState();

    /** Sets active threads list. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Sets the feedback link. */
    void setFeedback(StageLink<TimeStruct> *tb_ptr);

    /** Determine if we are drained. */
    bool isDrained() const;

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Takes over execution from another CPU's thread. */
    void takeOverFrom();

    /** Returns total number of free entries. */
    unsigned numFreeEntries();

    /** Returns number of free entries for a thread. */
    unsigned numFreeEntries(ThreadID tid);

    /** Returns number of free entries for a thread. */
    unsigned numFreeEntries(const DynInstPtr &inst);
    enum class Placement { Ready, LoadFull, VectorFull, StoreFull, MathFull,
                           StoreAddressFull, CapacityFull, Other };
    Placement checkPlacement(const std::vector<DynInstPtr> &insts,
                              std::vector<IQUnit *> *selection = nullptr);
    void countRejection(Placement why, uint64_t cycles = 1);
    bool hasBatchRoom(unsigned width) const
    {
        return iqs.size() != 1 || iqs[0]->hasBatchRoom(width);
    }
    bool categoryFull(unsigned category) const
    {
        return iqs.size() == 1 && !iqs[0]->categoryFree(category);
    }
    void reserve(const std::vector<DynInstPtr> &insts,
                 const std::vector<IQUnit *> &selection);
    bool hasReservation(const DynInstPtr &inst) const;
    void cancelReservation(const DynInstPtr &inst);
    void cancelReservations(ThreadID tid, InstSeqNum through);
    MemDepUnit &memoryDependence(ThreadID tid) { return memDepUnit[tid]; }

    /** Returns whether or not the IQ is full. */
    bool isFull();

    /** Returns whether or not the IQ is full for a specific thread.
     */
    bool isFull(ThreadID tid);

    /** Returns whether or not the IQ is full for a specific
     * instruction type (OpClass)
     */
    bool isFull(const DynInstPtr &inst);

    // Diagnostics sample actual queue reservations at the end of each IEW tick.
    void sampleQueueOccupancy(uint64_t cycles = 1);
    void recordAdmissionBlocked(const DynInstPtr &inst);

    /** Returns a vector of FU pools */
    std::vector<FUPool *> allFUPools();

    /** Returns if there are any ready instructions in the IQ. */
    bool hasReadyInsts() const;
    InstSeqNum oldestReadyDemandLoad(ThreadID tid) const;

    /** Find a compatible IQ (e.g. to insert the instruction) */
    IQUnit *findIQ(const DynInstPtr &inst);

    /** Inserts a new instruction into the IQ. */
    void insert(const DynInstPtr &new_inst);
    void insertValueProjection(const DynInstPtr &inst);

    /** Inserts a new, non-speculative instruction into the IQ. */
    void insertNonSpec(const DynInstPtr &new_inst);

    /** Inserts a memory or write barrier into the IQ to make sure
     *  loads and stores are ordered properly.
     */
    void insertBarrier(const DynInstPtr &barr_inst);

    /** Returns the oldest scheduled instruction, and removes it from
     * the list of instructions waiting to execute.
     */
    DynInstPtr getInstToExecute();

    /**
     * Records the instruction as the producer of a register without
     * adding it to the rest of the IQ.
     */
    void
    recordProducer(const DynInstPtr &inst)
    {
        addToProducers(inst);
    }

    void recordCompletedProducer(const DynInstPtr &inst);

    /** Process FU completion event. */
    void processFUCompletion(const DynInstPtr &inst, FUPool *fu_pool,
                             int fu_idx);
    void recordDivideAction(const DynInstPtr &inst, unsigned iq_index);

    /**
     * Schedules ready instructions, adding the ready ones (oldest first) to
     * the queue to execute.
     */
    void scheduleReadyInsts();
    void resolveRedirect(ThreadID tid, InstSeqNum branch);

    bool predictsLoadWakeup() const { return loadWakeupSelections != 0; }
    bool probesForwarding() const { return loadWakeupPredictionCycles != 0; }
    void predictLoadWakeup(const DynInstPtr &inst, const RequestPtr &request);
    void probeForwardConsumers(const DynInstPtr &load, bool &indirect);
    void validateOperand(OperandReadEndpoint &read);

    /** Schedules a single specific non-speculative instruction. */
    void scheduleNonSpec(const InstSeqNum &inst);
    bool completeLockedBarrier(const DynInstPtr &inst);
    bool timestampReady(InstSeqNum seq, Tick deadline);
    bool serialBlocked(ThreadID tid) const;
    const SerialService *serialService(ThreadID tid) const;
    bool serialActive(ThreadID tid) const { return serialService(tid); }
    bool directionReady(const DynInstPtr &inst, bool early);
    enum class AssistState { Start, Waiting, Done };
    AssistState serviceAtHead(const DynInstPtr &inst, SerialProgram program);

    /**
     * Commits all instructions up to and including the given sequence number,
     * for a specific thread.
     */
    void commit(const InstSeqNum &inst, ThreadID tid = 0);

    /** Complete memory dependencies and publish any remaining results. */
    int wakeDependents(const DynInstPtr &completed_inst,
                       bool complete_memory = true);

    /** Wakes all dependents waiting on a destination register. */
    int wakeDependents(PhysRegIdPtr dest_reg);

    /** Adds a ready memory instruction to the ready list. */
    void addReadyMemInst(const DynInstPtr &ready_inst);

    /**
     * Reschedules a memory instruction. It will be ready to issue once
     * replayMemInst() is called.
     */
    void rescheduleMemInst(const DynInstPtr &resched_inst);

    /** Replays a memory instruction. It must be rescheduled first. */
    void replayMemInst(const DynInstPtr &replay_inst);

    /** Replay only this instruction if it is still on the replay list. */
    bool replayOneMemInst(const DynInstPtr &replay_inst);

    /**
     * Squashes instructions for a thread. Squashing information is obtained
     * from the stage link.
     */
    void squash(ThreadID tid);

    /** Returns the number of used entries for a thread. */
    unsigned getCount(ThreadID tid) const;
    unsigned getWaitingCount(ThreadID tid) const;

    /** Debug function to print all instructions. */
    void printInsts();

  private:
    /** Does the actual squashing. */
    void doSquash(ThreadID tid);

    // Preserve the no-capable-FU path while respecting IQ routing filters.
    bool acceptsFU(IQUnit *iq, const DynInstPtr &inst) const;

    // Reacquire one existing scheduler credit for an older suspended action.
    IQUnit *findOrReclaimIQ(const DynInstPtr &inst);
    void restoreAllocation(IQUnit *iq, const DynInstPtr &inst);

    /////////////////////////
    // Various pointers
    /////////////////////////

    /** Pointer to the CPU. */
    CPU *cpu;

    /** Cache interface. */
    memory::MemInterface *dcacheInterface;

    /** Pointer to IEW stage. */
    IEW *iewStage;

    /** List of Instruction Queues */
    std::vector<IQUnit *> iqs;

    /** Insertion policy for routing instructions to IQs */
    IQInsertionPolicy insertionPolicy;

    /** The memory dependence unit, which tracks/predicts memory dependences
     *  between instructions.
     */
    MemDepUnit memDepUnit[MaxThreads];

    bool hasLocalWork() const;
    const Cycles dispatchToSelect;
    const Cycles redirectFeedback;
    PendingRedirects redirects[MaxThreads];
    const Cycles issueDelay;
    IntegerDivider *const divider;
    struct Issued { DynInstPtr inst; };
    EndpointQueue<Issued> issued;
    struct FpEnd
    {
        DynInstPtr inst;
        CPU *cpu;
        void process();
    };
    EndpointQueue<FpEnd> arithmeticEnds;
    void publishInteger();

    struct LoadPrediction
    {
        DynInstPtr inst;
        RequestPtr request;
        Tick lastSelection;
    };
    struct PredictedConsumer
    {
        DynInstPtr consumer;
        RegIndex source;
        bool secondChance;
    };
    std::vector<PredictedConsumer> predictions;

    const Cycles loadWakeupPredictionCycles;
    const unsigned loadWakeupSelections;
    // Ordinary predictions are scheduled independently of forwarding waits.
    EndpointQueue<LoadPrediction> loadPredictions;
    using StagedCandidates = std::multimap<Tick, DynInstPtr>;
    StagedCandidates stagedCandidates;
    std::map<InstSeqNum, StagedCandidates::iterator> stagedCandidateIndex;
    void scheduleStagedCandidate(const DynInstPtr &inst, Tick when);
    void cancelStagedCandidate(const DynInstPtr &inst);
    bool canSelectEarly(const DynInstPtr &inst) const;
    bool oneCycleResult(const DynInstPtr &inst, RegIndex source,
                        RegIndex dest) const;
    void collectPredictedConsumers();
    void collectCandidates();

    /** The feedback link. */
    StageLink<TimeStruct> *feedback;

    /** Commit feedback used by the IQ. */
    typename StageLink<TimeStruct>::Inbox fromCommit;

    //////////////////////////////////////
    // Instruction lists, ready queues, and ordering
    //////////////////////////////////////

    /** List of all the instructions in the IQ (some of which may be issued). */
    std::deque<DynInstPtr> instList[MaxThreads];

    /** List of instructions that are ready to be executed. */
    std::deque<DynInstPtr> instsToExecute;

    // These records remain owned by the bounded LSQ while waiting for an RS
    // credit. Waiting for data alone never adds an instruction to this list.
    std::list<DynInstPtr> admissionWaitMemInsts;
    bool admissionChanged = false;
    // Each pending projection belongs to an already reserved ROB entry.
    std::vector<DynInstPtr> readyValueProjections;
    // A fence blocks younger execution, while their bounded ROB/IQ
    // reservations can be acquired before the fence retires.
    std::deque<DynInstPtr> executionFences[MaxThreads];
    void releaseExecutionFences(ThreadID tid);
    bool executionFenceBlocks(const DynInstPtr &inst);
    std::vector<DynInstPtr> resourceDeferred;
    bool processingValueProjections = false;
    void completeValueProjections();

    /**
     * Struct for comparing entries to be added to the priority queue.
     * This gives reverse ordering to the instructions in terms of
     * sequence numbers: the instructions with smaller sequence
     * numbers (and hence are older) will be at the top of the
     * priority queue.
     */
    struct PqCompare
    {
        bool operator()(const DynInstPtr &lhs, const DynInstPtr &rhs) const;
    };

    typedef std::priority_queue<
        DynInstPtr, std::vector<DynInstPtr>, PqCompare> ReadyInstQueue;

    /** The heap key depends only on the operation's fixed dispatch
     *  properties. Suspending its scheduler credit never moves a member. */
    unsigned readyQueueFor(const DynInstPtr &inst);

    // First use of a new timed action can add a heap during a callback.
    // Existing heaps keep their addresses.
    std::deque<ReadyInstQueue> readyInsts;
    unsigned zeroSlotReady = 0;

    /** List of non-speculative instructions that will be scheduled
     *  once the IQ gets a signal from commit.  While it's redundant to
     *  have the key be a part of the value (the sequence number is stored
     *  inside of DynInst), when these instructions are woken up only
     *  the sequence number will be available.  Thus it is most efficient to be
     *  able to search by the sequence number alone.
     */
    std::map<InstSeqNum, DynInstPtr> nonSpecInsts;
    struct ActiveAluWork
    {
        DynInstPtr inst;
        // A speculative read releases its IQ entry when it issues.
        // The pool belongs to the CPU and outlives the internal work.
        FUPool *pool;
        InternalAluWork service;
        bool descendingString = false;
        ActiveAluWork(const DynInstPtr &owner, unsigned actions,
                      unsigned lanes = 1, FUPool *alu = nullptr);
    };
    std::map<InstSeqNum, ActiveAluWork> internalAluWork;
    struct ActiveSerial
    {
        DynInstPtr inst;
        FUPool *pool;
        SerialService service;
        bool direction = false;
    };
    std::map<InstSeqNum, ActiveSerial> serialWork;
    Cycles nextTscGrant = Cycles(0);

    typedef std::map<InstSeqNum, DynInstPtr>::iterator NonSpecMapIt;

    ReadyOrder listOrder;
    using ListOrderIt = ReadyOrder::Iterator;

    void popCandidate(ListOrderIt &it);
    void deferCandidate(ListOrderIt &order);
    struct IssueWait
    {
        // Only a closed service can stop compatible neighbours. A
        // candidate-specific path delay can survive a change of head.
        std::optional<Cycles> service;
        Tick candidate = MaxTick;
        bool forwarding = false;
    };
    std::optional<IssueWait> tryIssue(const DynInstPtr &inst,
                                      const PredictedConsumer *hint);
    void retainCandidate(ListOrderIt &order, const DynInstPtr &inst,
                         const IssueWait &wait);
    unsigned recordGrant(const DynInstPtr &inst);
    int matchSpecial(const DynInstPtr &inst, Tick &next, Cycles &retry,
                     Cycles &latency, Cycles &repInterval);
    void launchUnit(const DynInstPtr &inst, int unit, Cycles latency,
                    Cycles repInterval);
    void finishSelection(unsigned total_issued);
    bool selecting = false;
    void queueCandidate(const DynInstPtr &inst);
    void readyForExecution(const DynInstPtr &inst);

    DependencyGraph<DynInstPtr> dependGraph;

    //////////////////////////////////////
    // Various parameters
    //////////////////////////////////////

    /** Number of Total Threads*/
    ThreadID numThreads;

    /** The total number of instructions that can be issued in one cycle. */
    unsigned totalWidth;

    const Cycles rdpmcLatency;
    const Cycles rdpmcIssueInterval;
    Cycles nextRdpmcGrant = Cycles(0);

    struct IssueGrant
    {
        InstSeqNum owner = 0;
        Cycles next = Cycles(0);
    };
    IssueGrant repGrant[MaxThreads];
    IssueGrant tscGrant[MaxThreads];

    /** The number of physical registers in the CPU. */
    unsigned numPhysRegs;

    /** Number of instructions currently in flight to FUs */
    int wbOutstanding;

    /** Delay between commit stage and the IQ.
     *  @todo: Make there be a distinction between the delays within IEW.
     */
    Cycles commitToIEWDelay;

    /** The sequence number of the squashed instruction. */
    InstSeqNum squashedSeqNum[MaxThreads];

    /** A cache of the recently woken registers.  It is 1 if the register
     *  has been woken up recently, and 0 if the register has been added
     *  to the dependency graph and has not yet received its value.  It
     *  is basically a secondary scoreboard, and should pretty much mirror
     *  the scoreboard that exists in the rename map.
     */
    std::vector<bool> regScoreboard;

    /** Adds an instruction to the dependency graph, as a consumer. */
    bool addToDependents(const DynInstPtr &new_inst);

    /** Adds an instruction to the dependency graph, as a producer. */
    void addToProducers(const DynInstPtr &new_inst);

    /** Moves an instruction to the ready queue if it is ready. */
    void addIfReady(const DynInstPtr &inst);

    /** Debugging function to dump all the list sizes, as well as print
     *  out the list of nonspeculative instructions.  Should not be used
     *  in any other capacity, but it has no harmful sideaffects.
     */
    void dumpLists();

    /** Debugging function to dump out all instructions that are in the
     *  IQ.
     */
    void dumpInsts();

    struct IQStats : public statistics::Group
    {
        IQStats(CPU *cpu, const unsigned &total_width, unsigned queues);
        /** Stat for number of instructions added. */
        statistics::Scalar instsAdded;
        /** Stat for number of non-speculative instructions added. */
        statistics::Scalar nonSpecInstsAdded;

        statistics::Scalar instsIssued;
        statistics::Scalar iqLoadOnlyRejects;
        statistics::Scalar iqVectorOnlyRejects;
        statistics::Scalar iqStoreOnlyRejects;
        statistics::Scalar iqCapacityOnlyRejects, iqUnclassifiedRejects;
        statistics::Scalar iqMathOnlyRejects, iqStoreAddressOnlyRejects;
        statistics::Scalar executionFenceBlocked;
        statistics::Scalar explicitReadMisses, actionRegrants;
        statistics::Scalar loadHintGrants, secondLoadHintGrants;
        statistics::Scalar loadHintStarts, loadHintMisses, loadHintCancels;
        statistics::Scalar translationResumes, cacheResumes;
        statistics::Vector iqOccupancyEntryCycles, iqObservedCycles;
        statistics::Vector iqAdmissionBlocked, iqIssuedOps;
        /** Stat for number of squashed instructions that were ready to
         *  issue. */
        statistics::Scalar squashedInstsIssued;
        /** Stat for number of squashed instructions examined when
         *  squashing. */
        statistics::Scalar squashedInstsExamined;
        /** Stat for number of squashed instruction operands examined when
         * squashing.
         */
        statistics::Scalar squashedOperandsExamined;
        /** Stat for number of non-speculative instructions removed due to
         *  a squash.
         */
        statistics::Scalar squashedNonSpecRemoved;

        /** Distribution of the number of issue slots used per cycle. */
        statistics::Distribution numIssuedDist;

        /** Number of times an instruction could not be issued because a
         * FU was busy.
         */
        statistics::Vector statFuBusy;
        /** Stat for total number issued for each instruction type. */
        statistics::Vector2d issuedInstType;

        /** Number of instructions issued per cycle. */
        statistics::Formula issueRate;

        /** Number of times the FU was busy. */
        statistics::Vector fuBusy;
        /** Number of times the FU was busy per instruction issued. */
        statistics::Formula fuBusyRate;
    } iqStats;

   public:
    struct IQIOStats : public statistics::Group
    {
        IQIOStats(statistics::Group *parent);
        statistics::Scalar intInstQueueReads;
        statistics::Scalar intInstQueueWrites;
        statistics::Scalar intInstQueueWakeupAccesses;
        statistics::Scalar fpInstQueueReads;
        statistics::Scalar fpInstQueueWrites;
        statistics::Scalar fpInstQueueWakeupAccesses;
        statistics::Scalar vecInstQueueReads;
        statistics::Scalar vecInstQueueWrites;
        statistics::Scalar vecInstQueueWakeupAccesses;

        statistics::Scalar intAluAccesses;
        statistics::Scalar fpAluAccesses;
        statistics::Scalar vecAluAccesses;
    } iqIOStats;
};

} // namespace o3
} // namespace gem5

#endif //__CPU_O3_INST_QUEUE_HH__
