/*
 * Copyright (c) 2012, 2017, 2025 Arm Limited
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
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#ifndef __CPU_O3_RENAME_HH__
#define __CPU_O3_RENAME_HH__

#include <deque>
#include <list>
#include <optional>
#include <array>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "cpu/o3/sml/recovery.hh"
#include "arch/x86/regs/float.hh"
#include "base/statistics.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/commit.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/free_list.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/register_segments.hh"
#include "cpu/o3/sml/pause_service.hh"
#include "cpu/o3/stage_link.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

struct InternalLoadValue;

/**
 * Rename handles both single threaded and SMT rename. Its
 * width is specified by the parameters; each cycle it tries to rename
 * that many instructions. It holds onto the rename history of all
 * instructions with destination registers, storing the
 * arch. register, the new physical register, and the old physical
 * register, to allow for undoing of mappings if squashing happens, or
 * freeing up registers upon commit. Rename handles blocking if the
 * ROB, IQ, or LSQ is going to be full. Rename also handles barriers,
 * and does so by stalling on the instruction until the ROB is empty
 * and there are no instructions in flight to the ROB.
 */
class Rename
{
  public:
    // A deque is used to queue the instructions. Barrier insts must
    // be added to the front of the queue, which is the only reason for
    // using a deque instead of a queue. (Most other stages use a
    // queue)
    typedef std::deque<DynInstPtr> InstQueue;
  public:
    /** Overall rename status. Used to determine if the CPU can
     * deschedule itself due to a lack of activity.
     */
    enum RenameStatus
    {
        Active,
        Inactive
    };

    /** Individual thread status. */
    enum ThreadStatus
    {
        Running,
        Idle,
        StartSquash,
        Squashing,
        Blocked,
        Unblocking,
        SerializeStall,
        ThreadStatusMax
    };

  private:
    /** Rename status. */
    RenameStatus _status;

    /** Per-thread status. */
    ThreadStatus renameStatus[MaxThreads];

    /** Probe points. */
    typedef std::pair<InstSeqNum, PhysRegIdPtr> SeqNumRegPair;
    /** To probe when register renaming for an instruction is complete */
    ProbePointArg<DynInstPtr> *ppRename;
    /**
     * To probe when an instruction is squashed and the register mapping
     * for it needs to be undone
     */
    ProbePointArg<SeqNumRegPair> *ppSquashInRename;

  public:
    /** Rename constructor. */
    Rename(CPU *_cpu, const BaseO3CPUParams &params);

    /** Returns the name of rename. */
    std::string name() const;

    /** Registers probes. */
    void regProbePoints();

    bool redirectPending(ThreadID tid) const;
    uint64_t pauseWait() const { return pause[0].waitCycles(); }
    uint64_t nextReady(uint64_t now)
    {
        if (isDrained())
            return MaxTick;
        if (recovery[0].control.restoring() && !instsInProgress[0] &&
            renameStatus[0] == Squashing && !pause[0].busy() &&
            !pendingRenameFence[0])
            return recovery[0].control.readyAt();
        if (!waitingForCapacity())
            return now + 1;
        return pauseWait() ? now + pauseWait() + 1 : MaxTick;
    }
    bool waitingForCapacity();
    void accountWait(uint64_t cycles, unsigned advertised);
    bool awaitingDirection(ThreadID tid) const
    {
        return pendingRenameFence[tid] && directionFenceStart[tid];
    }

    /** Discard unallocated input members invalidated by a frontend redirect. */
    void cancelDeliveriesAfter(ThreadID tid, InstSeqNum through);

    /** Sets the main feedback link. */
    void setFeedback(StageLink<TimeStruct> *tb_ptr);

    /** Sets pointer to outgoing stage link. */
    void setRenameQueue(StageLink<RenameStruct> *rq_ptr);

    /** Sets pointer to incoming link from decode. */
    void setDecodeQueue(StageLink<DecodeStruct> *dq_ptr);

    /** Sets pointer to IEW stage. Used only for initialization. */
    void setIEWStage(IEW *iew_stage) { iew_ptr = iew_stage; }

    /** Sets pointer to commit stage. Used only for initialization. */
    void
    setCommitStage(Commit *commit_stage)
    {
        commit_ptr = commit_stage;
    }

  private:
    /** Pointer to IEW stage. Used only for initialization. */
    IEW *iew_ptr;

    /** Pointer to commit stage. Used only for initialization. */
    Commit *commit_ptr;

  public:
    /** Initializes variables for the stage. */
    void startupStage();

    /** Clear all thread-specific states */
    void clearStates(ThreadID tid);

    // Branch credits are independent of the rename-history entries.
    void releaseCheckpoint(ThreadID tid, InstSeqNum sequence);

    /** Sets pointer to list of active threads. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Sets pointer to rename maps (per-thread structures). */
    void setRenameMap(UnifiedRenameMap::PerThreadUnifiedRenameMap& rm_ptr);

    /** Sets pointer to the free list. */
    void setFreeList(UnifiedFreeList *fl_ptr);

    /** Sets pointer to the scoreboard. */
    void setScoreboard(Scoreboard *_scoreboard);

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Has the stage drained? */
    bool isDrained() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();

    /** Squashes all instructions in a thread. */
    void squash(const InstSeqNum &squash_seq_num, ThreadID tid);

    void allocate();

    bool usesFoldedInput(const DynInstPtr &inst, uint64_t inputs) const;
    void clearFoldedOffset(PhysRegIdPtr reg)
    {
        if (reg->is(IntRegClass))
            renameOffsets[reg->index()].reset();
    }

    /** Debugging function used to dump history buffer of renamings. */
    void dumpHistory();

  private:
    /** Reset this pipeline stage */
    void resetStage();

    bool hasFoldedOffset(PhysRegIdPtr reg) const
    {
        return reg->is(IntRegClass) && renameOffsets[reg->index()].has_value();
    }

    void updateAdmission(ThreadID tid);
    void admitThread(ThreadID tid);
    void advertiseCapacity(ThreadID tid);
    void receiveCredits(ThreadID tid);

    /** Renames instructions for the given thread. Also handles serializing
     * instructions.
     */
    void renameInsts(ThreadID tid);

    // Scratch for one admission attempt. The claims themselves live on
    // each member. No instruction reference survives renameInsts().
    std::vector<DynInstPtr> groupMembers;
    std::vector<IQUnit *> groupQueues;
    enum class AdmissionWait { None, Load, StoreData, Math, Rob, ShortBatch };
    AdmissionWait admissionWait = AdmissionWait::None;
    bool shortBatch(ThreadID tid);
    unsigned batchBlocks(ThreadID tid);
    void accountBackend(ThreadID tid, uint64_t cycles, bool waiting);
    bool scoreboardBlocked(ThreadID tid) const;
    bool needsCheckpoint(const DynInstPtr &inst) const;
    bool canAdmitGroup(ThreadID tid, const InstQueue &queue, unsigned width);
    void reserveGroup(ThreadID tid, const DynInstPtr &inst);

    struct ValueChoice;
    void classifyValue(ThreadID tid, const InstQueue &queue, ValueChoice &choice,
                       unsigned remaining_slots);
    void bindValue(ThreadID tid, const DynInstPtr &inst, const ValueChoice &choice);
    void deliverMember(ThreadID tid, const DynInstPtr &inst, unsigned slots);

    /** Inserts unused instructions from a given thread into the skid buffer,
     * to be renamed once rename unblocks.
     */
    void skidInsert(ThreadID tid);

    /** Separates instructions from decode into individual lists of instructions
     * sorted by thread.
     */
    void sortInsts();

    /** Updates overall rename status based on all of the threads' statuses. */
    void updateStatus();

    /** Switches rename to blocking, and signals back that rename has become
     * blocked.
     * @return Returns true if there is a status change.
     */
    bool block(ThreadID tid);

    /** Switches rename to unblocking if the skid buffer is empty, and signals
     * back that rename has unblocked.
     * @return Returns true if there is a status change.
     */
    bool unblock(ThreadID tid);

    /** Executes actual squash, removing squashed instructions. */
    void doSquash(const InstSeqNum &squash_seq_num, ThreadID tid);

    /** Removes a committed instruction's rename history. */
    void removeFromHistory(InstSeqNum inst_seq_num, ThreadID tid);

    /** Renames the source registers of an instruction. */
    void renameSrcRegs(const DynInstPtr &inst, ThreadID tid);
    void renameX87(const DynInstPtr &inst, ThreadID tid);

    /** Renames the destination registers of an instruction. */
    void renameDestRegs(const DynInstPtr &inst, ThreadID tid);

    /** Should we SerializeBefore the current instruction */
    void handleMiscRegWaW(DynInstPtr &inst, ThreadID tid);

    /** Calculates the number of free ROB entries for a specific thread. */
    int calcFreeROBEntries(ThreadID tid);

    /** Calculates the number of free IQ entries for a specific thread. */
    int calcFreeIQEntries(ThreadID tid);

    /** Calculates the number of free LQ entries for a specific thread. */
    int calcFreeLQEntries(ThreadID tid);

    /** Calculates the number of free SQ entries for a specific thread. */
    int calcFreeSQEntries(ThreadID tid);

    /** Returns the number of valid instructions coming from decode. */
    unsigned validInsts();

    /** Reads signals telling rename to block/unblock. */
    void readStallSignals(ThreadID tid);

    /** Gets the number of free entries for a specific thread. */
    void readFreeEntries(ThreadID tid);

    /** Either serializes on the next instruction available in the InstQueue,
     * or records that it must serialize on the next instruction to enter
     * rename.
     * @param inst_list The list of younger, unprocessed instructions for the
     * thread that has the serializeAfter instruction.
     * @param tid The thread id.
     */
    void serializeAfter(InstQueue &inst_list, ThreadID tid);

    /** Holds the information for each destination register rename. It holds
     * the instruction's sequence number, the arch register, the old physical
     * register for that arch. register, and the new physical register.
     */
    struct RenameHistory
    {
        RenameHistory(InstSeqNum _instSeqNum, const RegId& _archReg,
                      PhysRegIdPtr _newPhysReg,
                      PhysRegIdPtr _prevPhysReg, bool _alias = false)
            : instSeqNum(_instSeqNum), archReg(_archReg),
              newPhysReg(_newPhysReg), prevPhysReg(_prevPhysReg), alias(_alias)
        {
        }

        /** The sequence number of the instruction that renamed. */
        InstSeqNum instSeqNum;
        /** The architectural register index that was renamed. */
        RegId archReg;
        /** The new physical register that the arch. register is renamed to. */
        PhysRegIdPtr newPhysReg;
        /** The old physical register that the arch. register was renamed to.
         */
        PhysRegIdPtr prevPhysReg;
        bool alias;
        std::shared_ptr<InternalLoadValue> localValue;
        std::optional<RegisterSegments> oldSegments;
        std::optional<RegisterSegments> newSegments;
    };

    /** A per-thread list of all destination register renames, used to either
     * undo rename mappings or free old physical registers.
     */
    std::list<RenameHistory> historyBuffer[MaxThreads];
    struct X87Version
    {
        InstSeqNum seq;
        X86ISA::X87StackState after;
    };
    std::deque<X87Version> x87History[MaxThreads];

    /** Pointer to CPU. */
    CPU *cpu;

    /** Pointer to feedback link. */
    StageLink<TimeStruct> *feedback;

    /** Wire to get IEW's output from feedback link. */
    StageLink<TimeStruct>::Inbox fromIEW;

    /** Wire to get commit's output from feedback link. */
    StageLink<TimeStruct>::Inbox fromCommit;

    /** Wire to write infromation heading to previous stages. */
    StageLink<TimeStruct>::Inbox toDecode;

    /** Rename instruction queue. */
    StageLink<RenameStruct> *renameQueue;

    /** Wire to write any information heading to IEW. */
    StageLink<RenameStruct>::Inbox toIEW;

    /** Decode instruction queue interface. */
    StageLink<DecodeStruct> *decodeQueue;

    /** Wire to get decode's output from decode queue. */
    StageLink<DecodeStruct>::Inbox fromDecode;

    /** Queue of all instructions coming from decode this cycle. */
    InstQueue insts[MaxThreads];

    // The IDQ sends functional members in order, after all physical units.
    // Only the last allocation group can still be missing a follower.
    std::vector<DynInstPtr> partialGroup[MaxThreads];
    void releaseCompleteGroup(ThreadID tid);
    // StackSync is created inside Rename, not delivered by the frontend.
    unsigned deliveryInternalSyncs[MaxThreads]{};

    /** Skid buffer between rename and decode. */
    InstQueue skidBuffer[MaxThreads];

    /** Rename map interface. */
    UnifiedRenameMap *renameMap[MaxThreads];

    /** Free list interface. */
    UnifiedFreeList *freeList;

    // Undo computes the new map immediately. Its visibility and reuse of
    // old physical references have independent release conditions.
    struct Recovery
    {
        std::vector<PhysRegIdPtr> held;
        RecoveryControl control;
        uint64_t start = 0;
    } recovery[MaxThreads];
    void releaseSquashRegisters(ThreadID tid);
    void clearRecovery(ThreadID tid);

    /** Pointer to the list of active threads. */
    std::list<ThreadID> *activeThreads;

    /** Pointer to the scoreboard. */
    Scoreboard *scoreboard;

    /** Count of instructions in progress that have been sent off to the IQ
     * and ROB, but are not yet included in their occupancy counts.
     */
    int instsInProgress[MaxThreads];

    /** Count of Load instructions in progress that have been sent off to the
     * IQ and ROB, but are not yet included in their occupancy counts.
     */
    int loadsInProgress[MaxThreads];

    /** Count of Store instructions in progress that have been sent off to the
     * IQ and ROB, but are not yet included in their occupancy counts.
     */
    int storesInProgress[MaxThreads];

    /** Variable that tracks if decode has written to the stage link this
     * cycle. Used to tell CPU if there is activity this cycle.
     */
    bool wroteFeedback;

    /** Structures whose free entries impact the amount of instructions that
     * can be renamed.
     */
    struct FreeEntries
    {
        unsigned iqEntries;
        unsigned robEntries;
        unsigned lqEntries;
        unsigned sqEntries;
    };

    /** Per-thread tracking of the number of free entries of back-end
     * structures.
     */
    FreeEntries freeEntries[MaxThreads];

    /** Records if the ROB is empty. In SMT mode the ROB may be dynamically
     * partitioned between threads, so the ROB must tell rename when it is
     * empty.
     */
    bool emptyROB[MaxThreads];

    /** Source of possible stalls. */
    struct Stalls
    {
        bool iew;
        bool commit;
    };

    /** Tracks which stages are telling decode to stall. */
    Stalls stalls[MaxThreads];

    /** The serialize instruction that rename has stalled on. */
    DynInstPtr serializeInst[MaxThreads];

    /** Records if rename needs to serialize on the next instruction for any
     * thread.
     */
    bool serializeOnNextInst[MaxThreads];

    /** The per-thread architectural fence holding younger admissions. */
    InstSeqNum pendingRenameFence[MaxThreads] = {};
    InstSeqNum directionFenceStart[MaxThreads] = {};
    enum class FullFenceContext : uint8_t { None, Pending, Ready };
    std::array<FullFenceContext, MaxThreads> fullFenceContext{};
    // An unconditional transfer or taken backedge starts a new offset segment.
    // Other work and invalidated paths end this provisional context.
    std::array<bool, MaxThreads> immediateBlockAnchor{};
    // A PAUSE holds younger admissions. It has no drain or fence semantics.
    PauseService pause[MaxThreads];

    /** Delay between iew and rename, in ticks. */
    int iewToRenameDelay;

    /** Delay between decode and rename, in ticks. */
    int decodeToRenameDelay;

    /** Delay between commit and rename, in ticks. */
    unsigned commitToRenameDelay;

    /** Rename width, in instructions. */
    unsigned renameWidth;

    // Model-only cumulative-offset tags belong to physical register versions.
    // The actual value is still computed into the ordinary physical register.
    const int64_t simpleLeaMinOffsetBytes, simpleLeaMaxOffsetBytes;
    const int64_t renameImmediateLimit, renameOffsetMergeLimit;
    // A folded displacement of zero (including cancellation) still
    // passes through the folded-input path. Aliases share the PRF index.
    std::vector<std::optional<int64_t>> renameOffsets;

    /** Logical unresolved control-flow credits, shared by the core. */
    const unsigned branchCheckpointCapacity;
    const Cycles mapRestoreCycles;
    std::set<InstSeqNum> branchCheckpoints[MaxThreads];
    unsigned checkpointsInUse() const;
    void cancelCheckpoints(ThreadID tid, InstSeqNum through);

    /** The index of the instruction in the stage link to IEW that rename is
     * currently using.
     */
    unsigned toIEWIndex;

    /** Whether or not rename needs to block this cycle. */
    bool blockThisCycle;
    bool waitingForAllocationMembers = false;

    /** Whether or not rename needs to resume a serialize instruction
     * after squashing. */
    bool resumeSerialize[MaxThreads]{};

    /** The number of threads active in rename. */
    ThreadID numThreads;

    /** The maximum skid buffer size. */
    unsigned skidBufferMax;

    /** Enum to record the source of a structure full stall.  Can come from
     * either ROB, IQ, LSQ, and it is priortized in that order.
     */
    enum FullSource
    {
        ROB,
        IQ,
        LQ,
        SQ,
        NONE
    };

    /** Function used to increment the stat that corresponds to the source of
     * the stall.
     */
    void incrFullStat(const FullSource &source);

    /** Inspect the oldest complete allocation group without changing it. */
    void observeStoreShortage(ThreadID tid);
    bool storeRejected = false;

    struct ResourceStallStats : public statistics::Group
    {
        explicit ResourceStallStats(statistics::Group *parent);
        statistics::Scalar SB;
        statistics::Scalar sbUnavailable, sbOverlapROB, sbOverlapIQ;
        statistics::Scalar sbOverlapLQ, sbOverlapBarrier;
        statistics::Scalar advertisedSlots, returnedSQ, acceptedGroups;
        statistics::Scalar SCOREBOARD;
    } resourceStallStats;

    struct RenameStats : public statistics::Group
    {
        static std::string statusStrings[ThreadStatusMax];
        static std::string statusDefinitions[ThreadStatusMax];

        RenameStats(statistics::Group *parent);

        /** Stat for total number of cycles spent in each rename state */
        statistics::Vector status;
        /** Stat for total number of renamed instructions. */
        statistics::Scalar renamedInsts;
        statistics::Scalar allocationMemberWaitCycles;
        statistics::Scalar recoveryFirstAllocations;
        statistics::Scalar recoveryFirstAllocationCycles;
        statistics::Scalar directionMisses, revokedGroups;
        statistics::Scalar iewWaitCycles, mapRestoreWaitCycles;
        statistics::Scalar shortBatchCycles;
        /** Implicit PUSH updates, including wrong-path operations. */
        statistics::Scalar pushUpdatesComputed;
        statistics::Scalar pushUpdatesDeferred;
        statistics::Scalar simpleLeaComputed, simpleLeaProjected, simpleLeaOffsetFull;
        statistics::Scalar immediateComputed, immediateProjected, immediateOffsetFull;
        statistics::Scalar immediateFlagUses, immediateUnknownFollower;
        statistics::Scalar immediateFlagActions;
        statistics::Scalar directJumps;
        /** Stat for total number of squashed instructions that rename
         * discards. */
        statistics::Scalar squashedInsts;
        /** Stat for total number of times that the ROB starts a stall in
         * rename. */
        statistics::Scalar ROBFullEvents;
        /** Stat for total number of times that the IQ starts a stall in
         *  rename. */
        statistics::Scalar IQFullEvents;
        /** Stat for total number of times that the LQ starts a stall in
         *  rename. */
        statistics::Scalar LQFullEvents;
        /** Stat for total number of times that the SQ starts a stall in
         *  rename. */
        statistics::Scalar SQFullEvents;
        /** Stat for total number of times that rename runs out of free
         *  registers to use to rename. */
        statistics::Scalar fullRegistersEvents;
        /** Register classes short on a failed allocation check; may overlap. */
        statistics::Vector fullRegistersByClass;
        /** Stat for total number of renamed destination registers. */
        statistics::Scalar renamedOperands;
        /** Stat for total number of source register rename lookups. */
        statistics::Scalar lookups;
        statistics::Scalar intLookups;
        statistics::Scalar fpLookups;
        statistics::Scalar vecLookups;
        statistics::Scalar vecPredLookups;
        statistics::Scalar matLookups;
        /** Stat for total number of committed renaming mappings. */
        statistics::Scalar committedMaps;
        /** Stat for total number of mappings that were undone due to a
         *  squash. */
        statistics::Scalar undoneMaps;
        /** Number of serialize instructions handled. */
        statistics::Scalar serializing;
        statistics::Scalar pauseWaitCycles;
        /** Number of instructions marked as temporarily serializing. */
        statistics::Scalar tempSerializing;
        /** Number of instructions inserted into skid buffers. */
        statistics::Scalar skidInsts;
        /** Number of registers freed and written back to integer free list*/
        statistics::Scalar intReturned;
        /** Number of registers freed and written back to floating point free list*/
        statistics::Scalar fpReturned;
    } stats;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_RENAME_HH__
