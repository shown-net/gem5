/*
 * Copyright (c) 2010-2012, 2014 ARM Limited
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

#ifndef __CPU_O3_FETCH_HH__
#define __CPU_O3_FETCH_HH__

#include <array>
#include <optional>
#include <set>
#include "arch/generic/decoder.hh"
#include "arch/generic/mmu.hh"
#include "base/random.hh"
#include "base/sml/memory_progress.hh"
#include "base/statistics.hh"
#include "cpu/o3/bac.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/ftq.hh"
#include "cpu/o3/frontend.hh"
#include "cpu/o3/limits.hh"
#include "cpu/pc_event.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/o3/stage_link.hh"
#include "cpu/translation.hh"
#include "enums/SMTFetchPolicy.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "sim/eventq.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

class CPU;

/**
 * Fetch class handles both single threaded and SMT fetch. Its
 * width is specified by the parameters; each cycle it tries to fetch
 * that many instructions. It supports using a branch predictor to
 * predict direction and targets.
 * It supports the idling functionality of the CPU by indicating to
 * the CPU when it is active and inactive.
 */
class Fetch
{
  public:
    /**
     * IcachePort class for instruction fetch.
     */
    class IcachePort : public RequestPort
    {
      protected:
        /** Pointer to fetch. */
        Fetch *fetch;

      public:
        /** Default constructor. */
        IcachePort(Fetch *_fetch, CPU *_cpu);

      protected:

        /** Timing version of receive.  Handles setting fetch to the
         * proper status to start fetching. */
        virtual bool recvTimingResp(PacketPtr pkt);

        /** Handles doing a retry of a failed fetch. */
        virtual void recvReqRetry();
        bool isSnooping() const override { return true; }
        void recvTimingSnoopReq(PacketPtr pkt) override;
    };

    class FetchTranslation : public BaseMMU::Translation
    {
      protected:
        Fetch *fetch;
        RequestPtr request;

      public:
        FetchTranslation(Fetch *_fetch, const RequestPtr &_request)
            : fetch(_fetch), request(_request) {}

        void markDelayed() {}
        bool squashed() const override;

        void finish(const Fault &fault, const RequestPtr &req,
                    gem5::ThreadContext *tc, BaseMMU::Mode mode) override;
    };

    /** Overall fetch status. Used to determine if the CPU can
     * deschedule itsef due to a lack of activity.
     */
    enum FetchStatus
    {
        Active,
        Inactive
    };

    /** Individual thread status. */
    enum ThreadStatus
    {
        Running,
        Idle,
        Squashing,
        Blocked,
        Fetching,
        TrapPending,
        QuiescePending,
        ItlbWait,
        IcacheWaitResponse,
        IcacheWaitRetry,
        IcacheAccessComplete,
        FtqWait,
        NoGoodAddr,
        ThreadStatusMax
    };

  private:
    /** Fetch status. */
    FetchStatus _status;

    /** Per-thread status. */
    ThreadStatus fetchStatus[MaxThreads];

    /** Fetch policy. */
    SMTFetchPolicy fetchPolicy;

    /** List that has the threads organized by priority. */
    std::list<ThreadID> priorityList;

    /** Probe points. */
    ProbePointArg<DynInstPtr> *ppFetch;
    /** To probe when a fetch request is successfully sent. */
    ProbePointArg<RequestPtr> *ppFetchRequestSent;

    Random::RandomPtr rng = Random::genRandom();

  public:
    /** Fetch constructor. */
    Fetch(CPU *_cpu, const BaseO3CPUParams &params);

    /** Returns the name of fetch. */
    std::string name() const;


    /** Registers probes. */
    void regProbePoints();

    /** Sets the main feedback link. */
    void setFeedback(StageLink<TimeStruct> *link);
    uint64_t nextReady(uint64_t cycle) const;
    bool renameBlocked() const { return stalls[0].decode; }
    void beginWait() { parkedBytes = byteWait(); }
    void accountWait(uint64_t cycles)
    {
        frontend->instructionBytes->waiting(parkedBytes, cycles);
        if (heldTemplateHit)
            frontend->dsb->accountHeldHit(cycles);
    }
    bool waitingForBytes() const
    {
        return !byteLookahead[0] && !byteRequests.empty() &&
            (fetchStatus[0] == IcacheWaitResponse ||
             fetchStatus[0] == ItlbWait || fetchStatus[0] == IcacheWaitRetry);
    }

    /** Sets pointer to list of active threads. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Sets pointer to outgoing stage link. */
    void setFetchQueue(StageLink<FetchStruct> *fq_ptr);
    void setRenameQueue(StageLink<DecodeStruct> *queue)
    { queue->bind(toRename); }
    void invalidateTranslations();
    void accountIcacheStalls();
    void invalidateCode(Addr physical_block);

    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr physical_block);

    bool pendingCodeWrite(ThreadID tid, Addr physical_block);
    bool emitFrontendRecord(InstructionDeliveryQueue::Sent delivery);

    /** Sets pointer to branch address calculation stage and FTQ */
    void setBACandFTQPtr(BAC *bac_ptr, FTQ *ftq_ptr);

    /** Initialize stage. */
    void startupStage();

    /** Clear all thread-specific states*/
    void clearStates(ThreadID tid);

    /** Handles retrying the fetch access. */
    void recvReqRetry();

    /** Processes cache completion event. */
    void processCacheCompletion(PacketPtr pkt);

    /** Resume after a drain. */
    void drainResume();

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Has the stage drained? */
    bool isDrained() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();

    /**
     * Stall the fetch stage after reaching a safe drain point.
     *
     * The CPU uses this method to stop fetching instructions from a
     * thread that has been drained. The drain stall is different from
     * all other stalls in that it is signaled instantly from the
     * commit stage (without the normal communication delay) when it
     * has reached a safe point to drain from.
     */
    void drainStall(ThreadID tid);

    /** Tells fetch to wake up from a quiesce instruction. */
    void wakeFromQuiesce();

    /** For priority-based fetch policies, need to keep update priorityList */
    void deactivateThread(ThreadID tid);
  private:
    /** Reset this pipeline stage */
    void resetStage();

    /** Changes the status of this stage to active, and indicates this
     * to the CPU.
     */
    void switchToActive();

    /** Changes the status of this stage to inactive, and indicates
     * this to the CPU.
     */
    void switchToInactive();

    /**
     * Fetches the cache line that contains the fetch PC.  Returns any
     * fault that happened.  Puts the data into the class variable
     * fetchBuffer, which may not hold the entire fetched cache line.
     * @param vaddr The memory address that is being fetched from.
     * @param ret_fault The fault reference that will be set to the result of
     * the icache access.
     * @param tid Thread id.
     * @param pc The actual PC of the current instruction.
     * @return Any fault that occured.
     */
    bool fetchCacheLine(Addr vaddr, ThreadID tid, Addr pc,
                        bool lookahead = false);
    void startInstructionTranslation(const RequestPtr &request, ThreadID tid,
                                     bool fetch_bytes);
    void finishTranslation(const Fault &fault, const RequestPtr &mem_req);
    void deliverTranslationFault(ThreadID tid, const Fault &fault);
    bool startByteLookahead(Addr address, ThreadID tid);
    void sendReadyByteRequests();
    bool validByteRequest(const RequestPtr &request, uint64_t epoch);
    void fetchPredictedBytes(ThreadID tid, FetchTargetPtr target,
                             FrontendSource source);
    bool byteRequestPending(Addr address, ThreadID tid) const;
    void discardByteRequests(ThreadID tid);


    /** Check if an interrupt is pending and that we need to handle
     */
    bool checkInterrupt(Addr pc) { return interruptPending; }

    /** Squashes a specific thread and resets the PC. */
    void doSquash(const PCStateBase &new_pc, const DynInstPtr squashInst,
            ThreadID tid);

    /** Squashes a specific thread and resets the PC. Also tells the CPU to
     * remove any instructions between fetch and decode
     *  that should be sqaushed.
     */
    void squashFromDecode(const PCStateBase &new_pc,
                          const DynInstPtr squashInst,
                          const InstSeqNum seq_num, ThreadID tid);

    /** Signal BAC to redirect. */
    void bacResteer(const PCStateBase &new_pc, ThreadID tid);

    /** Checks if a thread is stalled. */
    bool checkStall(ThreadID tid) const;

    /** Checks if the FTQ is ready. Always true for coupled frontend. */
    bool ftqReady(ThreadID tid);

    /** Updates overall fetch stage status; to be called at the end of each
     * cycle. */
    FetchStatus updateFetchStatus();

  public:
    /** Squashes a specific thread and resets the PC. Also tells the CPU to
     * remove any instructions that are not in the ROB. The source of this
     * squash should be the commit stage.
     */
    void squashFromCommit(const PCStateBase &new_pc, const InstSeqNum seq_num,
                          DynInstPtr squashInst, ThreadID tid);

    void receiveSignals();
    void supplyRename();
    void requestBytes();

    void applyRedirect(ThreadID tid);

    void fetch();

    /** Align a PC to the start of a fetch buffer block. */
    Addr fetchBufferAlignPC(Addr addr) const
    {
        return (addr & ~(fetchBufferMask));
    }

    /** The decoder. */
    InstDecoder *decoder[MaxThreads];

    RequestPort &getInstPort() { return icachePort; }

  private:
    template<class PendingWrite>
    bool decodeChunks(ThreadID tid, Addr &offset, uint64_t cycle,
                      const PendingWrite &pending);
    struct DecodeBatch;
    const FrontendTemplate *lookupTemplate(ThreadID tid, uint64_t cycle);
    StaticInstPtr restoreTemplate(ThreadID tid, const FrontendTemplate &entry);
    StaticInstPtr decodeBoundary(ThreadID tid);
    void holdBoundary(ThreadID tid, StaticInstPtr root, FrontendSource source,
                      uint64_t ready);
    bool admitBoundary(DecodeBatch &batch, ThreadID tid,
                       const StaticInstPtr &root, uint64_t cycle);
    void describeFrontendRecord(FrontendRecord &record,
                                const StaticMemberGroup &allocation,
                                const StaticMemberGroup &delivery);
    bool advanceFrontendPC(FrontendRecord &record, FetchTargetPtr &target,
                           unsigned &consumed_targets, uint64_t cycle,
                           bool &finished);
    void fetchFrontend();
    FrontendSource expansionSource = FrontendSource::Mite;
    std::optional<FrontendTemplate> expansionTemplate;
    InstSeqNum expansionFirstSequence = 0;
    InstSeqNum macroInstances[MaxThreads] = {};
    AllocationGroupPtr memoryExpansionGroup;
    DeliveryGroupPtr deliveryExpansionGroup;
    std::vector<FrontendRecordPtr> pendingMemoryExpansion;
    bool decodeCanReuse = true;
    bool frontendBatchPending = false;
    DynInstPtr buildInst(ThreadID tid, StaticInstPtr staticInst,
            StaticInstPtr curMacroop, const PCStateBase &this_pc,
            const PCStateBase &next_pc, bool trace);

    /** Returns the appropriate thread to fetch, given the fetch policy. */
    ThreadID getFetchingThread();

    /** Returns the appropriate thread to fetch using a round robin policy. */
    ThreadID roundRobin();

    /** Returns the appropriate thread to fetch using the IQ count policy. */
    ThreadID iqCount();

    /** Returns the appropriate thread to fetch using the LSQ count policy. */
    ThreadID lsqCount();

    /** Returns the appropriate thread to fetch using the branch count
     * policy. */
    ThreadID branchCount();

    /** Pipeline the next I-cache access to the current one. */
    void pipelineIcacheAccesses(ThreadID tid);

    /** Profile the reasons of fetch stall. */
    void profileStall(ThreadID tid);

  private:
    /** Pointer to the O3CPU. */
    CPU *cpu;
    FrontendCoordinator *frontend;

    /** Time buffer interface. */
    StageLink<TimeStruct> *feedback;

    /** Wire to get decode's information from feedback link. */
    StageLink<TimeStruct>::Inbox fromDecode;

    /** Wire to get rename's information from feedback link. */
    StageLink<TimeStruct>::Inbox fromRename;

    /** Wire to get iew's information from feedback link. */
    StageLink<TimeStruct>::Inbox fromIEW;

    /** Wire to get commit's information from feedback link. */
    StageLink<TimeStruct>::Inbox fromCommit;

    /** Wire used to write any information backward to BAC. */
    StageLink<TimeStruct>::Inbox toBAC;
    StageLink<TimeStruct>::Inbox fromBAC;

    //Might be annoying how this name is different than the queue.
    /** Wire used to write any information heading to decode. */
    StageLink<FetchStruct>::Inbox toDecode;
    StageLink<DecodeStruct>::Inbox toRename;

    /** BPredict. */
    BAC *bac;

    /** Fetch Target Queue */
    FTQ *ftq;

    std::unique_ptr<PCStateBase> pc[MaxThreads];

    Addr fetchOffset[MaxThreads];
    std::array<Addr, 2> decodedCodeBlocks[MaxThreads]{};
    unsigned decodedCodeBlockCount[MaxThreads]{};
    bool codeDecodeInProgress[MaxThreads]{};
    bool expansionCodeStale[MaxThreads]{};

    void discardDecodedBoundary(ThreadID tid);
    void clearCodeDecode(ThreadID tid)
    {
        decodedCodeBlockCount[tid] = 0;
        codeDecodeInProgress[tid] = false;
        expansionCodeStale[tid] = false;
    }

    StaticInstPtr macroop[MaxThreads];

    /** Can the fetch stage redirect from an interrupt on this instruction? */
    bool delayedCommit[MaxThreads];

    /** Memory request used to access cache. */
    RequestPtr memReq[MaxThreads];

    /** Variable that tracks if fetch has written to the stage link this
     * cycle. Used to tell CPU if there is activity this cycle.
     */
    bool wroteFeedback;

    /** Tracks how many instructions has been fetched this cycle. */
    int numInst;

    /** Source of possible stalls. */
    struct Stalls
    {
        bool decode;
        bool drain;
    };

    /** Tracks which stages are telling fetch to stall. */
    Stalls stalls[MaxThreads]{};

    /** Enables the decoupled front-end */
    const bool decoupledFrontEnd;

    /** Decode to fetch delay. */
    const Cycles decodeToFetchDelay;

    /** Rename to fetch delay. */
    const Cycles renameToFetchDelay;

    /** IEW to fetch delay. */
    const Cycles iewToFetchDelay;

    /** Commit to fetch delay. */
    const Cycles commitToFetchDelay;

    /** The width of fetch in instructions. */
    const unsigned fetchWidth;

    /** The width of decode in instructions. */
    const unsigned decodeWidth;

    /** Is the cache blocked?  If so no threads can access it. */
    bool cacheBlocked = false;

    /** The packet that is waiting to be retried. */
    PacketPtr retryPkt;

    /** The thread that is waiting on the cache to tell fetch to retry. */
    ThreadID retryTid;

    /** Cache block size. */
    Addr cacheBlkSize;

    /** The size of the fetch buffer in bytes. The fetch buffer
     *  itself may be smaller than a cache line.
     */
    unsigned fetchBufferSize;

    /** Mask to align a fetch address to a fetch buffer boundary. */
    Addr fetchBufferMask;

    /** The fetch data that is being fetched and buffered. */
    uint8_t *fetchBuffer[MaxThreads];

    /** The PC of the first instruction loaded into the fetch buffer. */
    Addr fetchBufferPC[MaxThreads];

    /** The size of the fetch queue in micro-ops */
    unsigned fetchQueueSize;

    /** Queue of fetched instructions. Per-thread to prevent HoL blocking. */
    std::deque<DynInstPtr> fetchQueue[MaxThreads];

    /** Whether or not the fetch buffer data is valid. */
    bool fetchBufferValid[MaxThreads];
    bool byteLookahead[MaxThreads]{};
    // A predicted request becomes demand by acquiring memReq[tid]. Keep
    // one identity through translation, retry, promotion and late replies.
    struct ByteRequest
    {
        uint64_t epoch;
        uint64_t order;
        uint64_t started;
        bool needsBytes;
        sml::MemoryProgress progress{};
    };
    std::map<RequestPtr, ByteRequest> byteRequests;
    InstructionBytes::Wait byteWait() const;
    InstructionBytes::Wait parkedBytes{};
    bool heldTemplateHit = false;
    bool acquiredDemand = false;
    decltype(byteRequests)::iterator selectByteRequest();
    bool byteSelectionNeeded = false;
    uint64_t nextByteRequestOrder = 0;
    uint64_t lastByteIssue = ~uint64_t(0);
    std::optional<Addr> takenTargetBlock[MaxThreads];

    /** Earliest cycle for the next fetch after a coupled BTB prediction. */
    uint64_t btbReadyCycle[MaxThreads]{};
    InstSeqNum microcodeControl[MaxThreads]{};
    InstSeqNum noTargetBranch[MaxThreads]{};
    std::set<InstSeqNum> lateHoldSequences[MaxThreads];
    StaticInstPtr decodedBoundary[MaxThreads];
    uint64_t boundaryReadyCycle[MaxThreads]{};
    FrontendSource boundarySource[MaxThreads]{};
    std::shared_ptr<bool> dsbMissExposed[MaxThreads];
    // Through the next taken redirect, even a resident successor needs
    // instruction bytes instead of just an execute translation.
    bool knownMite[MaxThreads] = {};
    bool canUseTemplate(ThreadID tid, Addr address) const;
    uint64_t lastIcacheAccounting = 0;
    std::optional<uint64_t> byteBufferBlocked[MaxThreads];
    bool lastIcacheDataStall[MaxThreads]{};

    /** Size of instructions. */
    int instSize;

    /** Icache stall statistics. */
    Counter lastIcacheStall[MaxThreads];

    /** List of Active Threads */
    std::list<ThreadID> *activeThreads;

    /** Number of threads. */
    ThreadID numThreads;

    /** Number of threads that are actively fetching. */
    ThreadID numFetchingThreads;

    /** Thread ID being fetched. */
    ThreadID threadFetched;

    /** Checks if there is an interrupt pending.  If there is, fetch
     * must stop once it is not fetching PAL instructions.
     */
    bool interruptPending;

    /** Instruction port. Note that it has to appear after the fetch stage. */
    IcachePort icachePort;

    /** Set to true if a pipelined I-cache request should be issued. */
    bool issuePipelinedIfetch[MaxThreads];

    // Retry a fault only after older records enter the delivery stream.
    struct DelayedFault
    {
        Fault fault;
        RequestPtr request;
        uint64_t ready;
    };
    std::optional<DelayedFault> delayedFault;

    /*Max number of FT added to the FTQ per Cycle*/
    const unsigned maxFTPerCycle;

  protected:
    struct FetchStatGroup : public statistics::Group
    {
        static std::string statusStrings[ThreadStatusMax];
        static std::string statusDefinitions[ThreadStatusMax];

        FetchStatGroup(CPU *cpu, Fetch *fetch);
        Fetch *owner;
        // @todo: Consider making these
        // vectors and tracking on a per thread basis.
        /** Stat for total number of cycles spent in each fetch state */
        statistics::Vector status;
        /** Stat for total number of predicted branches. */
        statistics::Scalar predictedBranches;
        statistics::Scalar decodedBoundaries;
        statistics::Scalar decodedWithoutLease;
        statistics::Scalar boundariesWaitingForMite;
        /** Selected-thread fetch attempts blocked by an internal control. */
        statistics::Scalar microcodeControlWaitCycles;
        /** The subset whose retained parent is REP MOVS/STOS. */
        statistics::Scalar repControlWaitCycles;
        /** Demand fetch waits for address translation, not an Intel event. */
        statistics::Scalar demandTranslationWaitCycles;
        statistics::Scalar translationWithoutTagMiss;
        statistics::Scalar modelMissToResponseCycles;
        statistics::Scalar byteSelectionPasses;
        statistics::Scalar modelIcacheDataStallEnds;
        statistics::Scalar modelIcacheDataStallActive;
        void preDumpStats() override;
        /** Total number of cycles spent in any other state. */
        statistics::Scalar miscStallCycles;
        /** Total number of cycles spent in waiting for drains. */
        statistics::Scalar pendingDrainCycles;
        /** Total number of stall cycles caused by no active threads to run. */
        statistics::Scalar noActiveThreadStallCycles;
        // /** Stat for total number of fetched cache lines. */
        statistics::Scalar cacheLines;
        /** Total number of outstanding icache accesses that were dropped
         * due to a squash.
         */
        statistics::Scalar icacheSquashes;
        /** Total number of outstanding tlb accesses that were dropped
         * due to a squash.
         */
        statistics::Scalar tlbSquashes;
        /** Distribution of number of instructions fetched each cycle. */
        statistics::Distribution nisnDist;
        /** Rate of how often fetch was idle. */
        statistics::Formula idleRate;
        /*Number of fetch target processed per cycle*/
        statistics::Distribution ftNumber;
    } fetchStats;
};

} // namespace o3
} // namespace gem5

#endif //__CPU_O3_FETCH_HH__
