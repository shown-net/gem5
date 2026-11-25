/*
 * Copyright (c) 2012-2014,2017-2018,2020-2021,2025 Arm Limited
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

#ifndef __CPU_O3_LSQ_UNIT_HH__
#define __CPU_O3_LSQ_UNIT_HH__

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arch/generic/debugfaults.hh"
#include "arch/generic/vec_reg.hh"
#include "base/circular_queue.hh"
#include "cpu/base.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/timebuf.hh"
#include "debug/HtmCpu.hh"
#include "debug/LSQUnit.hh"
#include "mem/cache_eviction.hh"
#include "mem/packet.hh"
#include "mem/port.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

class CPU;
class DynInst;
class IEW;

/**
 * Class that implements the actual LQ and SQ for each specific
 * thread.  Both are circular queues; load entries are freed upon
 * committing, while store entries are freed once they writeback. The
 * LSQUnit tracks if there are memory ordering violations, and also
 * detects partial load to store forwarding cases (a store only has
 * part of a load's data) that requires the load to wait until the
 * store writes back. In the former case it holds onto the instruction
 * until the dependence unit looks at it, and in the latter it stalls
 * the LSQ until the store writes back. At that point the load is
 * replayed.
 */
class LSQEntry
{
  public:
    static constexpr auto MaxDataBytes = MaxVecRegLenInBytes;

  private:
    /** The instruction. */
    DynInstPtr _inst;
    /** The request. */
    LSQRequest* _request = nullptr;
    /** The size of the operation. */
    uint32_t _size = 0;
    /** Valid entry. */
    bool _valid = false;
    /** Count a blocked load once even if it waits on both SQ and SB. */
    bool _forwardBlockObserved = false;
    /** One event per continuous wait; a real reissue starts a new wait. */
    bool _forwardWaitActive = false;

  public:
    ~LSQEntry();
    void clear();
    void set(const DynInstPtr &new_inst);

    LSQRequest* request() { return _request; }
    void setRequest(LSQRequest* r) { _request = r; }
    bool hasRequest() { return _request != nullptr; }
    /** Member accessors. */
    /** @{ */
    bool valid() const { return _valid; }
    bool forwardBlockObserved() const { return _forwardBlockObserved; }
    void beginLoadIssue() { _forwardWaitActive = false; }
    bool noteForwardWait()
    {
        if (_forwardWaitActive)
            return false;
        _forwardWaitActive = true;
        return true;
    }
    bool noteForwardBlock()
    {
        if (_forwardBlockObserved)
            return false;
        _forwardBlockObserved = true;
        return true;
    }
    uint32_t& size() { return _size; }
    const uint32_t& size() const { return _size; }
    const DynInstPtr& instruction() const { return _inst; }
    /** @} */
};

class SQEntry : public LSQEntry
{
  private:
    /** The store data. */
    char _data[MaxDataBytes];
    /** Whether or not the store can writeback. */
    bool _canWB = false;
    /** Whether or not the store is committed. */
    bool _committed = false;
    /** Whether or not the store is completed. */
    bool _completed = false;
    /** Whether a buffer-mode exclusive permission prefetch was sent. */
    bool _storePrepareIssued = false;
    /** This entry was sent as a TSO store and awaits its response. */
    bool _tsoIssued = false;
    bool _tsoOrderTracked = false;
    DynInstPtr _dataInstruction;
    bool _addressReady = false;
    bool _dataReady = false;
    unsigned _dataBytes = 0;
    Tick _addressReadyTick = MaxTick;
    /** Does this request write all zeros and thus doesn't
     * have any data attached to it. Used for cache block zero
     * style instructs (ARM DC ZVA; ALPHA WH64)
     */
    bool _isAllZeros = false;

  public:
    static constexpr size_t DataSize = sizeof(_data);
    /** Constructs an empty store queue entry. */
    SQEntry();
    ~SQEntry();
    void set(const DynInstPtr &inst);
    void clear();

    /** Member accessors. */
    /** @{ */
    bool& canWB() { return _canWB; }
    DynInstPtr &dataInstruction() { return _dataInstruction; }
    const DynInstPtr &dataInstruction() const { return _dataInstruction; }
    bool &addressReady() { return _addressReady; }
    bool addressReady() const { return _addressReady; }
    bool &dataReady() { return _dataReady; }
    bool dataReady() const { return _dataReady; }
    Tick &addressReadyTick() { return _addressReadyTick; }
    unsigned &dataBytes() { return _dataBytes; }
    const bool& canWB() const { return _canWB; }
    bool& completed() { return _completed; }
    const bool& completed() const { return _completed; }
    bool& committed() { return _committed; }
    const bool& committed() const { return _committed; }
    bool& storePrepareIssued() { return _storePrepareIssued; }
    bool& tsoIssued() { return _tsoIssued; }
    bool& tsoOrderTracked() { return _tsoOrderTracked; }
    const bool& storePrepareIssued() const
    {
        return _storePrepareIssued;
    }
    bool& isAllZeros() { return _isAllZeros; }
    const bool& isAllZeros() const { return _isAllZeros; }
    char* data() { return _data; }
    const char* data() const { return _data; }
    /** @} */
};
class LQEntry : public LSQEntry
{
  public:
    PhysicalLineCoverage::Lines physicalLines;
    bool observing = false;
    bool physicalReady = false;
    bool addressWaitObserved = false;

    void
    clear()
    {
        LSQEntry::clear();
        physicalLines.clear();
        observing = physicalReady = addressWaitObserved = false;
    }
};

using LoadQueue = CircularQueue<LQEntry>;
using StoreQueue = CircularQueue<SQEntry>;
using LQIterator = typename LoadQueue::iterator;
using SQIterator = typename StoreQueue::iterator;

class LSQUnit : public CapacityReadObserver
{
  public:
    static constexpr auto MaxDataBytes = MaxVecRegLenInBytes;
    using LSQRequest = gem5::o3::LSQRequest;
    void noteSplitTranslation(const std::vector<RequestPtr> &fragments);
    void notifyCapacityReadWrite(Addr line, const RequestPtr &writer) override;

  private:
    std::map<InstSeqNum, std::unordered_set<Addr>> capacityReadLines;
    std::unordered_map<Addr, unsigned> capacityReadLineCounts;
    void rememberCapacityRead(InstSeqNum sequence, Addr line);
    void releaseCapacityRead(InstSeqNum sequence);

    struct CommittedStoreEntry
    {
        uint64_t id;
        Addr line;
        ContextID context;
        RequestorID requestor;
        Request::Flags flags;
        Addr pc;
        InstSeqNum firstSeq;
        InstSeqNum lastSeq;
        std::vector<uint8_t> data;
        std::vector<bool> mask;
        // Byte provenance survives combining distinct architectural stores.
        std::vector<Addr> sourceStart;
        std::vector<InstSeqNum> sourceSequence;
        std::vector<Addr> sourcePC;
        std::vector<bool> sourceFastForwardingAddress;
        unsigned logicalStores = 1;
        bool issued = false;
        bool completed = false;
        bool staleTranslation = false;
        bool invalidated = false;
    };

    /** Coverage of one address range with another */
    enum class AddrRangeCoverage
    {
        PartialAddrRangeCoverage, /* Two ranges partly overlap */
        FullAddrRangeCoverage, /* One range fully covers another */
        NoAddrRangeCoverage /* Two ranges are disjoint */
    };

  public:
    /** Constructs an LSQ unit. init() must be called prior to use. */
    LSQUnit(uint32_t lqEntries, uint32_t sqEntries);

    /** We cannot copy LSQUnit because it has stats for which copy
     * contructor is deleted explicitly. However, STL vector requires
     * a valid copy constructor for the base type at compile time.
     */
    LSQUnit(const LSQUnit &l);

    /** Initializes the LSQ unit with the specified number of entries. */
    void init(CPU *cpu_ptr, IEW *iew_ptr, const BaseO3CPUParams &params,
            LSQ *lsq_ptr, unsigned id);

    /** Returns the name of the LSQ unit. */
    std::string name() const;

    /** Sets the pointer to the dcache port. */
    void setDcachePort(RequestPort *dcache_port);

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();

    /** Inserts an instruction. */
    void insert(const DynInstPtr &inst);
    /** Inserts a load instruction. */
    void insertLoad(const DynInstPtr &load_inst);
    /** Inserts a store instruction. */
    void insertStore(const DynInstPtr &store_inst);
    void insertStoreData(const DynInstPtr &store_inst);
    void beginLoadObservation(const DynInstPtr &inst);
    void refreshLoadCoverage(const DynInstPtr &inst);
    void translationComplete(const DynInstPtr &inst);
    Fault writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size);

    /** Check for ordering violations in the LSQ. For a store squash if we
     * ever find a conflicting load. For a load, only squash if we
     * an external snoop invalidate has been seen for that load address
     * @param load_idx index to start checking at
     * @param inst the instruction to check
     */
    Fault checkViolations(typename LoadQueue::iterator& loadIt,
            const DynInstPtr& inst);

    /** Check if an incoming invalidate hits in the lsq on a load
     * that might have issued out of order wrt another load beacuse
     * of the intermediate invalidate.
     */
    void checkSnoop(PacketPtr pkt);

    /** Executes a load instruction. */
    Fault executeLoad(const DynInstPtr &inst);

    Fault executeLoad(int lq_idx) { panic("Not implemented"); return NoFault; }
    /** Executes a store instruction. */
    Fault executeStore(const DynInstPtr &inst);

    /** Commits the head load. */
    void commitLoad();
    /** Commits loads older than a specific sequence number. */
    void commitLoads(InstSeqNum &youngest_inst);

    /** Commits stores older than a specific sequence number. */
    void commitStores(InstSeqNum &youngest_inst);

    /** Writes back stores. */
    void writebackStores();

    /** Completes the data access that has been returned from the
     * memory system. */
    void completeDataAccess(PacketPtr pkt);

    /** Squashes all instructions younger than a specific sequence number. */
    void squash(const InstSeqNum &squashed_num);

    /** Returns if there is a memory ordering violation. Value is reset upon
     * call to getMemDepViolator().
     */
    bool
    violation() const
    {
        return static_cast<bool>(memDepViolator);
    }

    /** Returns the memory ordering violator. */
    DynInstPtr getMemDepViolator();

    /** Returns the number of free LQ entries. */
    unsigned numFreeLoadEntries();

    /** Returns the number of free SQ entries. */
    unsigned numFreeStoreEntries();

    /** Returns the number of loads in the LQ. */
    int numLoads() { return loadQueue.size(); }

    /** Returns the number of stores in the SQ. */
    int numStores() { return storeQueue.size() + committedStoreCount(); }

    /** Returns the current occupancy of the passed
     * queue (store queue or load queue) */
    template <typename Queue>
    double
    queueOccupancy(const Queue &queue) const
    {
        return static_cast<double>(queue.size()) /
               static_cast<double>(queue.capacity());
    }

    // hardware transactional memory
    int numHtmStarts() const { return htmStarts; }
    int numHtmStops() const { return htmStops; }
    void resetHtmStartsStops() { htmStarts = htmStops = 0; }
    uint64_t getLatestHtmUid() const;
    void
    setLastRetiredHtmUid(uint64_t htm_uid)
    {
        assert(htm_uid >= lastRetiredHtmUid);
        lastRetiredHtmUid = htm_uid;
    }

    // Stale translation checks
    void startStaleTranslationFlush();
    bool checkStaleTranslations() const;

    /** Returns if either the LQ or SQ is full. */
    bool isFull() { return lqFull() || sqFull(); }

    /** Returns if both the LQ and SQ are empty. */
    bool isEmpty() const { return lqEmpty() && sqEmpty(); }

    /** Returns if the LQ is full. */
    bool lqFull() { return loadQueue.full(); }

    /** Returns if the SQ is full. */
    bool sqFull() { return numFreeStoreEntries() == 0; }

    /** Returns if the LQ is empty. */
    bool lqEmpty() const { return loadQueue.size() == 0; }

    /** Returns if the SQ is empty. */
    bool sqEmpty() const
    { return storeQueue.empty() && committedStoreBuffer.empty(); }

    /** Returns the number of instructions in the LSQ. */
    unsigned getCount()
    { return loadQueue.size() + storeQueue.size() + committedStoreCount(); }

    /** Returns if there are any stores to writeback. */
    bool hasStoresToWB() { return storesToWB || !committedStoreBuffer.empty(); }

    /** Whether a translated, unfinished store targets this code line. */
    bool hasPendingCodeWrite(Addr physical_block);

    /** Returns the number of stores to writeback. */
    int numStoresToWB() { return storesToWB + committedStoreCount(); }

    /** Returns if the LSQ unit will writeback on this cycle. */
    bool
    willWB()
    {
        const bool sq_ready = storeWBIt.dereferenceable() &&
                        storeWBIt->valid() &&
                        storeWBIt->canWB() &&
                        !storeWBIt->completed();
        const bool buffer_ready =
            issuedStoreBufferEntries < committedStoreBuffer.size();
        return (sq_ready || buffer_ready) && !isStoreBlocked;
    }

    /** Handles doing the retry. */
    void recvRetry();
    LSQ *getLSQ() const { return lsq; }

    void completeStoreBufferWrite(uint64_t entry_id);
    void advanceForwarding();
    bool hasFastForwardingModel() const { return bool(fsfp); }
    void sampleStoreOccupancy();
    void serviceStoreAddressRechecks();
    unsigned demandLoadStages() const;

    unsigned int cacheLineSize();
  private:
    /** Reset the LSQ state */
    void resetState();

    /** Writes back the instruction, sending it to IEW. */
    void writeback(const DynInstPtr &inst, PacketPtr pkt);

    /** Try to finish a previously blocked write back attempt */
    void writebackBlockedStore();
    void offloadCommittedStores();
    void drainCommittedStoreBuffer();
    unsigned committedStoreCount() const;
    size_t usedStoreAdmissionEntries() const;
    bool forwardFromStoreBuffer(LSQRequest *request, ssize_t load_idx);
    bool collectSameStartForwarding(LSQRequest *request, ssize_t load_idx);
    bool tryFastForwarding(LSQRequest *request, ssize_t load_idx);
    bool startFastForwarding(const DynInstPtr &load, unsigned size);
    void predictLoadValues();
    void validateFastForwarding();
    void refreshForwardingContext();
    void rememberForwarding(const DynInstPtr &load, const DynInstPtr &store);
    void recordForwardingTraining(const DynInstPtr &load, const DynInstPtr &store);
    bool fastForwardingAllowed() const;
    uint64_t forwardingContext() const;

    /** Issue buffer-mode exclusive permission prefetches. */
    void issueStorePrepareRequests();
    bool storePrepareChanged = true;

    /** Ordinary store and the committed subset eligible for merge probes. */
    bool isOrdinaryStore(StoreQueue::iterator entry);
    bool isCoalescibleStore(StoreQueue::iterator entry);
    bool canSendTSOStore(StoreQueue::iterator entry);

    /** Wake loads whose recorded partial-overlap blocker has advanced. */
    void wakeSelectiveBlockedLoads(InstSeqNum store_seq, bool data_only = false,
                                   bool address_only = false,
                                   const DynInstPtr &resolved_store = nullptr);

    /** Whether consecutive committed stores can use the younger full write. */
    bool canElideOverwrittenStore(StoreQueue::iterator older,
                                 StoreQueue::iterator younger);

    /** Completes the store at the specified index. */
    void completeStore(typename StoreQueue::iterator store_idx);

    /** Handles completing the send of a store to memory. */
    void storePostSend();

  public:
    /** Attempts to send a packet to the cache.
     * Check if there are ports available. Return true if
     * there are, false if there are not.
     */
    bool trySendPacket(bool isLoad, PacketPtr data_pkt);
    bool memorySpeculationAllowed() const;
    bool hasFastForwardingPrediction(const DynInstPtr &load) const;
    void clearFastForwarding() { if (fsfp) fsfp->forwardingHistory.clear(); }


    /** Debugging function to dump instructions in the LSQ. */
    void dumpInsts() const;

    /** Schedule event for the cpu. */
    void schedule(Event& ev, Tick when);

    BaseMMU *getMMUPtr();

  private:
    /** Pointer to the CPU. */
    CPU *cpu;

    /** Pointer to the IEW stage. */
    IEW *iewStage;

    /** Pointer to the LSQ. */
    LSQ *lsq;

    /** Pointer to the dcache port.  Used only for sending. */
    RequestPort *dcachePort;

    /** Writeback event, specifically for when stores forward data to loads. */
    class WritebackEvent : public Event
    {
      public:
        /** Constructs a writeback event. */
        WritebackEvent(const DynInstPtr &_inst, PacketPtr pkt,
                LSQUnit *lsq_ptr);

        /** Processes the writeback event. */
        void process();

        /** Returns the description of this event. */
        const char *description() const;

      private:
        /** Instruction whose results are being written back. */
        DynInstPtr inst;

        /** The packet that would have been sent to memory. */
        PacketPtr pkt;

        /** The pointer to the LSQ unit that issued the store. */
        LSQUnit *lsqPtr;
        LSQRequest *request;
    };

  public:
    /**
     * Handles writing back and completing the load or store that has
     * returned from memory.
     *
     * @param pkt Response packet from the memory sub-system
     */
    bool recvTimingResp(PacketPtr pkt);

  private:
    /** The LSQUnit thread id. */
    ThreadID lsqID;
  public:
    /** The store queue. */
    StoreQueue storeQueue;

    /** The load queue. */
    LoadQueue loadQueue;

  private:
    /** The number of places to shift addresses in the LSQ before checking
     * for dependency violations
     */
    unsigned depCheckShift;

    /** Should loads be checked for dependency issues */
    bool checkLoads;

    /** The number of store instructions in the SQ waiting to writeback. */
    int storesToWB;
    bool sprStoreBuffer = false;
    bool sprOrderedStore = true;
    unsigned sprStoreDrainLineCredits = 4;
    unsigned sprCommittedStoreLineCapacity = 0;
    bool sprEarlyStorePrepare = false;
    bool sprRetiredStorePrepare = true;
    Cycles sprClflushMinCycles = Cycles(0);
    bool sprMemoryDependence = false;
    Cycles sprStoreForwardingLatency = Cycles(0);
    Cycles sprStoreAddressForwardLatency = Cycles(0);
    bool sprReplayBlockedLoads = false;
    unsigned sprStoreAddressRecheckWidth = 0;
    bool sprReissueStoreAddressWaits = false;
    Cycles sprBlockedLoadReturnExtraLatency = Cycles(0);
    Cycles sprSplitLoadExtraLatency = Cycles(0);
    bool sprMultiStoreForwarding = true;
    Cycles sprContainedForwardingExtraLatency = Cycles(0);
    uint64_t nextStoreBufferId = 1;
    std::deque<CommittedStoreEntry> committedStoreBuffer;
    // Logical stores remain live until their shared line response returns.
    unsigned committedStores = 0;
    // One credit per uncompleted committed line entry.
    unsigned committedStoreCredits = 0;
    // Retained issued prefix, including completed entries awaiting front pop.
    unsigned issuedStoreBufferEntries = 0;
    std::map<Addr, unsigned> storeBufferLinesInFlight;

    // hardware transactional memory
    // nesting depth
    int htmStarts;
    int htmStops;
    // sanity checks and debugging
    uint64_t lastRetiredHtmUid;

    /** The index of the first instruction that may be ready to be
     * written back, and has not yet been written back.
     */
    typename StoreQueue::iterator storeWBIt;

    /** Address Mask for a cache block (e.g. ~(cache_block_size-1)) */
    Addr cacheBlockMask;

    /** Wire to read information from the issue stage time queue. */
    typename TimeBuffer<IssueStruct>::wire fromIssue;

    /** Whether or not the LSQ is stalled. */
    bool stalled;
    /** The store that causes the stall due to partial store to load
     * forwarding.
     */
    InstSeqNum stallingStoreIsn;
    /** The index of the above store. */
    ssize_t stallingLoadIdx;
    struct SelectiveBlockedLoad {
        InstSeqNum storeSeq;
        DynInstPtr load;
        bool waitForData = false;
        bool waitForAddress = false;
        // The LQ still owns the translated request; waking it need not issue
        // the load through the IQ and AGU again.
        bool retainRequest = false;
        Tick dataWaitStarted = 0;
        bool physicalAliasCandidate = false;
        Addr loadPhysicalStart = 0;
    };
    // Keyed by load sequence so squash can remove a suffix without relying
    // on SQ/LQ indices that may already have wrapped.
    std::map<InstSeqNum, SelectiveBlockedLoad> selectiveBlockedLoads;
    std::deque<SelectiveBlockedLoad> storeAddressRechecks;
    void resumeSelectiveBlockedLoad(const SelectiveBlockedLoad &wait,
                                    bool replay = false,
                                    bool from_recheck = false);
    bool rescheduleRetainedLoad(const DynInstPtr &load);
    bool canRetainLoadRequest(LSQRequest *request) const;
    struct PartialForwarding {
        std::vector<uint8_t> data;
        std::vector<bool> mask;
        std::vector<InstSeqNum> sourceSequence;
        Addr physicalStart = 0;
    };
    std::map<InstSeqNum, PartialForwarding> partialForwarding;
    std::map<InstSeqNum, InstSeqNum> fullForwardingSource;
    // Unbounded engineering history, deliberately unrelated to the 512-entry
    // MDP. No capacity or associativity is attributed to physical hardware.
    struct ForwardingHistory {
        Addr storePC;
        uint8_t confidence = 0;
    };
    void trainForwarding(const DynInstPtr &load, bool failed = false);
    struct FastForwarding {
        DynInstPtr load;
        DynInstPtr store;
        std::vector<DynInstPtr> interveningStores;
        uint64_t context;
        bool valueReady = false;
        bool validated = false;
        bool failed = false;
        unsigned size = 0;
        std::vector<uint8_t> value;
        struct StoreBytes {
            PhysicalLineCoverage::Lines bytes;
            bool secure = false;
            bool ordinary = false;
        };
        std::map<InstSeqNum, StoreBytes> physicalStores{};
    };
    struct FastForwardingState {
        std::map<std::pair<uint64_t, Addr>, ForwardingHistory> forwardingHistory;
        std::map<InstSeqNum, Addr> forwardingTraining;
        uint64_t lastForwardingContext = 0;
        bool forwardingContextValid = false;
        std::map<InstSeqNum, FastForwarding> fastForwarding;
    };
    // Absent for the fixed SPR profile; generic experimental configurations
    // can still instantiate the predictor with the existing parameter.
    std::unique_ptr<FastForwardingState> fsfp;

    /** The packet that needs to be retried. */
    PacketPtr retryPkt;

    /** Whehter or not a store is blocked due to the memory system. */
    bool isStoreBlocked;

    /** Whether or not a store is in flight. */
    bool storeInFlight;

    /** Ordinary stores retain ordered visibility across a bounded line window. */
    unsigned tsoStoresInFlight = 0;
    bool tsoInFlightSameLineEligible = false;
    Addr tsoInFlightLine = 0;
    bool tsoInFlightSecure = false;
    std::map<Addr, unsigned> tsoLinesInFlight;
    Addr tsoLastIssuedLine = 0;


    /** The oldest load that caused a memory ordering violation. */
    DynInstPtr memDepViolator;

    /** Flag for memory model. */
    bool needsTSO;

  protected:
    // Will also need how many read/write ports the Dcache has.  Or keep track
    // of that in stage that is one level up, and only call executeLoad/Store
    // the appropriate number of times.
    struct LSQUnitStats : public statistics::Group
    {
        LSQUnitStats(statistics::Group *parent);

        /** Total number of loads forwaded from LSQ stores. */
        statistics::Scalar forwLoads;
        statistics::Scalar sameStartPartialLoads;
        statistics::Scalar sameStartMixedStoreProducers;
        statistics::Scalar sameStartMixedStoreRejected;
        statistics::Scalar samePageSplitCandidates;
        statistics::Scalar samePageSplitForwarded;
        statistics::Scalar fastForwardPredictions;
        statistics::Scalar fastForwardLoadAddressPredictions;
        statistics::Scalar fastForwardValidated;
        statistics::Scalar fastForwardFailures;
        statistics::Scalar noncontiguousTranslations;
        statistics::Scalar repReadBatches, repWriteBatches;
        statistics::Scalar repReadBytes, repWriteBytes;

        /** Total number of squashed loads. */
        statistics::Scalar squashedLoads;

        /** Total number of responses from the memory system that are
         * ignored due to the instruction already being squashed. */
        statistics::Scalar ignoredResponses;
        statistics::Scalar localCapacityEvictions;
        statistics::Scalar coherenceInvalidations;
        statistics::Scalar capacityReadRegistrations;
        statistics::Scalar capacityReadWrites;

        /** Tota number of memory ordering violations. */
        statistics::Scalar memOrderViolation;
        statistics::Scalar returnedLoadOrderViolations;
        statistics::Scalar storeOrderCandidateExecuted;
        statistics::Scalar storeOrderCandidateForwarded;
        statistics::Scalar storeOrderCandidateReturned;
        statistics::Scalar storeOrderCandidateOutstanding;

        /** Total number of squashed stores. */
        statistics::Scalar squashedStores;

        /** Number of loads that were rescheduled. */
        statistics::Scalar rescheduledLoads;
        statistics::Scalar selectivePartialWaits;
        statistics::Scalar storeForwardBlockedLoads;
        statistics::Scalar storeAddressForwardDelayed;
        statistics::Scalar selectivePartialWakeups;
        statistics::Scalar selectivePartialSquashedWaits;
        statistics::Scalar splitStoreAddressFirst;
        statistics::Scalar splitStoreDataFirst;
        statistics::Scalar splitStoreDataWaits;
        statistics::Scalar loadTranslationsReady;
        statistics::Scalar storeTranslationsReady;
        statistics::Scalar retainedStoreDataWaits;
        statistics::Scalar retainedStoreDataWaitCycles;
        statistics::Scalar retainedStoreDataWaitAtLeast4;
        statistics::Scalar retainedStoreDataResumes;
        statistics::Scalar retainedStoreAddressResumes;
        statistics::Scalar storeAddressReplays;
        statistics::Scalar storeAddressRechecksQueued;
        statistics::Scalar storeAddressRechecksServiced;
        statistics::Scalar storeAddressRechecksCancelled;
        statistics::Value storeAddressRechecksLive;
        statistics::Scalar loadBankConflicts;
        statistics::Scalar storeBufferOffloaded;
        statistics::Scalar storeBufferMerged;
        statistics::Scalar storeBufferSent;
        statistics::Scalar storeBufferCompleted;
        statistics::Scalar storeBufferLogicalSent;
        statistics::Scalar storeBufferLogicalCompleted;
        statistics::Value storeBufferLogicalLive;
        statistics::Value storeBufferLineLive;
        statistics::Scalar storeBufferForwardedLoads;
        statistics::Scalar storeBufferPartialWaits;
        statistics::Scalar storeBufferEntryCycles;
        statistics::Scalar storeBufferLineEntryCycles;
        statistics::Scalar committedStoreLineFullCycles;
        statistics::Scalar committedStoreLineFullAttempts;
        statistics::Scalar sharedStoreEntryCycles;
        statistics::Scalar sharedStoreFullCycles;
        statistics::Scalar storeDrainCacheBlocked;
        statistics::Scalar storeDrainPortBlocked;
        statistics::Scalar storeDrainLineCreditBlocked;

        /** Number of times the LSQ is blocked due to the cache. */
        statistics::Scalar blockedByCache;

        /** Buffer-mode exclusive permission prefetches issued. */
        statistics::Scalar storePrepareIssued;

        /** Preparation requests sent before retirement, and without data. */
        statistics::Scalar storePrepareSpeculativeIssued;
        statistics::Scalar storePrepareBeforeData;
        statistics::Scalar storePrepareSquashed;

        /** Buffer-mode permission prefetches rejected for retry. */
        statistics::Scalar storePrepareBlocked;

        /** Committed stores omitted because a consecutive write overwrote them. */
        statistics::Scalar storeOverwriteElisions;

        /** Same-line adjacent ordinary stores ready when the older is sent. */
        /** Ordinary stores admitted while an older same-line store is in flight. */
        statistics::Scalar storeSameLineConcurrentIssued;
        statistics::Scalar storeOrderedCrossLineIssued;

        /** Distribution of cycle latency between the first time a load
         * is issued and its completion */
        statistics::Distribution loadToUse;

        /** Total number of loads and stores written to the load store queue */
        statistics::Scalar addedLoadsAndStores;

        /** LQ Occupancy */
        statistics::Average lqAvgOccupancy;
        /** SQ Occupancy */
        statistics::Average sqAvgOccupancy;
    } stats;

  public:
    /** Executes the load at the given index. */
    Fault read(LSQRequest *request, ssize_t load_idx);

    /** Executes the store at the given index. */
    Fault write(LSQRequest *requst, uint8_t *data, ssize_t store_idx);

    /** Returns the index of the head load instruction. */
    int getLoadHead() { return loadQueue.head(); }

    /** Returns the sequence number of the head load instruction. */
    InstSeqNum getLoadHeadSeqNum();

    /** Returns the index of the head store instruction. */
    int getStoreHead() { return storeQueue.head(); }
    /** Returns the sequence number of the head store instruction. */
    InstSeqNum getStoreHeadSeqNum();

    /** Returns whether or not the LSQ unit is stalled. */
    bool isStalled()  { return stalled; }
  public:
    typedef typename CircularQueue<LQEntry>::iterator LQIterator;
    typedef typename CircularQueue<SQEntry>::iterator SQIterator;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_LSQ_UNIT_HH__
