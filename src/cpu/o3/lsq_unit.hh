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
#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "arch/generic/debugfaults.hh"
#include "arch/generic/vec_reg.hh"
#include "base/circular_queue.hh"
#include "base/sml/join.hh"
#include "base/sml/service_wait.hh"
#include "base/sml/store_group.hh"
#include "cpu/base.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/execution_batch.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/o3/sml/store_progress.hh"
#include "debug/HtmCpu.hh"
#include "debug/LSQUnit.hh"
#include "mem/cache_eviction.hh"
#include "mem/locked_prepare.hh"
#include "mem/store_refill.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "mem/tso_ordered_store.hh"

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
 * routes each load's wait to the store that can change its eligibility.
 * Ordinary retained loads continue in the LSQ. Operations that lost their
 * address qualification must obtain another scheduler entry and AGU grant.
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
    bool _overlapFailed = false;
    /** One event per continuous wait; a real reissue starts a new wait. */
    bool _forwardWaitActive = false;

  public:
    ~LSQEntry();
    void clear();
    void set(const DynInstPtr &new_inst);

    // Enabled physical bytes stay with this address operation through all
    // LSQ wakeups and packet retries. A fresh issue replaces them.
    Addr virtualAddress = 0;
    Addr physicalAddress = 0;
    Request::Flags accessFlags = 0;
    unsigned accessBytes = 0;
    uint64_t translationTicket = 0;
    PhysicalLineCoverage::Lines physicalLines;
    bool physicalReady = false;

    LSQRequest* request() { return _request; }
    void setRequest(LSQRequest *r)
    {
        _request = r;
        translationTicket = 0;
    }
    bool hasRequest() { return _request != nullptr; }
    /** Member accessors. */
    /** @{ */
    bool valid() const { return _valid; }
    bool forwardBlockObserved() const { return _forwardBlockObserved; }
    void beginLoadIssue() { _forwardWaitActive = false; }
    bool firstOverlapFailure()
    {
        if (_overlapFailed) return false;
        _overlapFailed = true;
        return true;
    }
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
  public:
    // The opcode and transaction depth are fixed at allocation.
    enum class Operation : uint8_t { Special, BarrierStore, Ordinary };
    // Request shape is fixed when the translated address is recorded.
    // Permission, faults and old reads still have to be checked at service.
    enum class Access : uint8_t { Ordered, Split, Restricted, Plain };
    enum class Probe : uint8_t { None, Permission, Data };

  private:
    // Each physical slot keeps its capacity across reuse. Data can arrive
    // before the address. No other component keeps a pointer into this array.
    std::vector<uint8_t> _data;
    Operation _operation = Operation::Special;
    bool _streaming = false;
    Access _access = Access::Ordered;
    DynInstPtr _dataInstruction;
    struct Address {};
    struct Data {};
    sml::Join<Address, Data> operands;
    Tick _addressReadyTick = MaxTick;
    /** Does this request write all zeros and thus doesn't
     * have any data attached to it. Used for cache block zero
     * style instructs (ARM DC ZVA; ALPHA WH64)
     */
    bool _isAllZeros = false;

  public:
    void clear();

    /** Member accessors. */
    /** @{ */
    StoreProgress publication;
    Probe probe = Probe::None;
    std::shared_ptr<StoreRefill> refill;
    bool delayedTranslation = false;
    bool countedOffsetBypass = false;
    // Only the permitted SQ head can book a cross-page service interval.
    Tick pageRelease = 0;
    void bindStore(const DynInstPtr &inst);
    Operation operation() const { return _operation; }
    bool streaming() const { return _streaming; }
    void recordWrite(LSQRequest *request, unsigned bytes);
    Access access() const { return _access; }
    DynInstPtr &dataInstruction() { return _dataInstruction; }
    const DynInstPtr &dataInstruction() const { return _dataInstruction; }
    bool addressReady() const { return operands.has<Address>(); }
    bool dataReady() const { return operands.has<Data>(); }
    bool operandsReady() const { return operands.ready(); }
    void acceptAddress() { operands.arrive(Address{}); }
    void acceptData() { operands.arrive(Data{}); }
    Tick &addressReadyTick() { return _addressReadyTick; }
    size_t dataBytes() const { return _data.size(); }
    bool& isAllZeros() { return _isAllZeros; }
    const bool& isAllZeros() const { return _isAllZeros; }
    const uint8_t *data() const { return _data.data(); }
    void
    setData(const uint8_t *bytes, unsigned size)
    {
        panic_if(size > MaxDataBytes, "Store exceeds maximum payload size");
        if (size)
            _data.assign(bytes, bytes + size);
        else
            _data.clear();
    }
    /** @} */
};
class LQEntry : public LSQEntry
{
  public:
    // One past the youngest store preceding this load, fixed at allocation.
    size_t olderStoresEnd = 0;
    enum class WaitFor { Address, Data, Publication };
    struct StoreWait
    {
        InstSeqNum store;
        WaitFor reason;
        LSQRequest *retained;
        Tick started;
        bool physicalAliasCandidate;
        sml::ServiceWait service;
        bool addressProbe = false;
    };
    std::optional<StoreWait> storeWait;
    struct PartialForwarding
    {
        std::vector<uint8_t> data;
        std::vector<bool> mask;
        Addr physicalStart;
        Tick selected = 0;
        bool halfWidth = false;
        InstSeqNum highSource = 0;
    };
    // For two producers, this is the low half's sequence. The high half
    // must independently survive the ordering check.
    std::optional<InstSeqNum> forwardingSource;
    std::shared_ptr<LockedPrepareObservation> lockedPrepare;
    std::optional<Addr> lockedReadLine;
    std::optional<PartialForwarding> partial;
    bool observing = false;
    bool lockedReadValueSnooped = false;
    bool addressWaitObserved = false;
    bool addressReadAttempted = false;
    LoadStoreChecks storeChecks;
    std::optional<bool> predictedIndependent;
    bool observedDependence = false;
    bool trained = false;
    void
    clear()
    {
        if (storeWait) {
            storeWait->service.cancel();
            storeWait.reset();
        }
        LSQEntry::clear();
        lockedPrepare.reset();
        lockedReadLine.reset();
        lockedReadValueSnooped = false;
        forwardingSource.reset();
        partial.reset();
        observing = addressWaitObserved = false;
        addressReadAttempted = false;
        storeChecks.clear();
        predictedIndependent.reset();
        observedDependence = trained = false;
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
    void notifyCapacityReadWrite(Addr line, const RequestPtr &writer) override;

  private:
    std::map<InstSeqNum, std::unordered_set<Addr>> capacityReadLines;
    std::unordered_map<Addr, unsigned> capacityReadLineCounts;
    void rememberCapacityRead(InstSeqNum sequence, Addr line);
    void releaseCapacityRead(InstSeqNum sequence);

    struct CommittedStoreEntry
    {
        Addr line;
        ContextID context;
        RequestorID requestor;
        Request::Flags flags;
        Addr pc;
        // The first sequence and line identify the reply. Both lines of
        // a split store have the same age, but independent responses.
        InstSeqNum firstSeq;
        std::vector<uint8_t> data;
        std::vector<bool> mask;
        std::shared_ptr<StoreRefill> refill{};
        StoreSources sources{};
        unsigned logicalStores = 0;
        unsigned enabledBytes = 0;
        bool fullLine() const { return enabledBytes == data.size(); }
        sml::StoreGroup progress{};
        bool staleTranslation = false;
        bool invalidated = false;
        bool streaming = false;
        bool split = false;
        Tick phaseStart = 0;

        bool
        canMerge(const RequestPtr &req) const
        {
            return !split && context == req->contextId() &&
                requestor == req->requestorId() && flags == req->getFlags() &&
                (streaming ? progress.combining() : progress.maySend());
        }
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
    Fault checkStoreViolations(LoadQueue::iterator load_it,
                              const DynInstPtr &store);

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
    void finishLoadResult(LSQRequest *request, PacketPtr forwarded);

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
    std::pair<unsigned, unsigned> takeReturns();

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

    /** Drain also waits for cache-only reads with no attached LSQRequest. */
    bool isEmpty() const
    { return lqEmpty() && sqEmpty() && addressReadLines.empty(); }

    unsigned outstandingAddressReads() const { return addressReadLines.size(); }
    void completeAddressWaitRead(const RequestPtr &req);
    void offerQualifyingRead(LSQRequest *request);
    void probeForwarding(unsigned &available, bool &indirect, Tick delay);
    bool pendingForwarding() const;
    bool deferredReadReady() const;
    void serviceDeferredAddressReads();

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
    bool waitForStoreDrain(bool fence, bool allowBuffered);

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
                        storeWBIt->publication.authorized() &&
                        !storeWBIt->publication.completed() &&
                        storeWBIt->pageRelease <= curTick();
        return (sq_ready || readyStoreLines) && !lsq->cacheBlocked();
    }

    /** Handles doing the retry. */
    void recvRetry();
    LSQ *getLSQ() const { return lsq; }

    void completeStoreBufferWrite(InstSeqNum first, Addr line);
    void sampleStoreOccupancy() { accountStores(storeOccupancy(), 1); }
    void beginWait() { parkedStores = storeOccupancy(); }
    void accountWait(uint64_t cycles) { accountStores(parkedStores, cycles); }
    Tick nextPrepare() const;
    unsigned demandLoadStages() const;
    bool hasDemandLoadOperandWait();

    unsigned int cacheLineSize();
  private:
    /** Reset the LSQ state */
    void resetState();

    /** Writes back the instruction, sending it to IEW. */
    void writeback(const DynInstPtr &inst, PacketPtr pkt);
    void queueLoadResult(const DynInstPtr &inst, LSQRequest *request);
    void markCodeWrites(const DynInstPtr &store, LSQRequest *request);
    bool sendTimingPacket(bool isLoad, LSQRequest *request, PacketPtr data_pkt);

    CommittedStoreEntry *latestStoreGroup(Addr line, bool streaming);
    bool canTransferStore(StoreQueue::iterator entry);
    bool ordinarySplitStore(StoreQueue::iterator entry);
    bool canBufferSplitStore(StoreQueue::iterator entry);
    bool waitForPageStore(StoreQueue::iterator entry);
    void appendStoreFragment(StoreQueue::iterator entry, const RequestPtr &req,
                             unsigned data_offset, bool streaming,
                             CommittedStoreEntry *target);
    // A type switch drains the previous class before moving the SQ cursor.
    bool offloadCommittedStores();
    void sealNtLine(CommittedStoreEntry &entry, statistics::Scalar &reason);
    void sealAllNt(statistics::Scalar &reason);
    void expireNtLines();
    void drainCommittedStoreBuffer();
    void serviceStoreHead();
    void prepareDirectStore(const DynInstPtr &inst, LSQRequest *request);
    unsigned committedStoreCount() const;
    size_t usedStoreAdmissionEntries() const;
    struct StoreOccupancy
    {
        size_t queued;
        size_t committed;
        size_t lines;
        bool sharedFull;
        bool linesFull;
    };
    StoreOccupancy parkedStores{};
    StoreOccupancy storeOccupancy() const;
    void accountStores(const StoreOccupancy &sample, uint64_t cycles);
    DynInstPtr unresolvedStore(LSQRequest *request, Tick &checkReady);
    bool disjointWhileTranslating(LSQRequest *load,
                                  const DynInstPtr &store,
                                  LQEntry *admitting = nullptr);
    void waitForStoreAddress(LSQRequest *request, const DynInstPtr &store);
    bool serviceFromStores(LSQRequest *request, ssize_t load_idx);
    AddrRangeCoverage storeCoverage(LSQRequest *request, const LQEntry &entry,
                                    StoreQueue::iterator store, bool &overlap);
    void forwardStore(LSQRequest *request, LQEntry &entry, StoreQueue::iterator store);
    bool forwardFromStoreBuffer(LSQRequest *request, ssize_t load_idx);
    enum class MergeResult { None, Cache, Handled };
    MergeResult collectSameStartForwarding(LSQRequest *request,
                                            ssize_t load_idx);
    bool disjointRead(LSQRequest *request);

    /** Issue buffer-mode exclusive permission prefetches. */
    void issueStorePrepareRequests();
    std::shared_ptr<StoreRefill> observeRefill(SQEntry &entry, bool data = true);
    bool sendOwnershipPrepare(const DynInstPtr &inst,
                              const RequestPtr &req, bool locked,
                              std::shared_ptr<StoreRefill> refill = {});
    LSQRequest *olderReadOnLine(InstSeqNum store, const Request &request,
                                LSQRequest *prepare = nullptr,
                                bool fetch_data = true) const;
    void retryPrepareAfterRead(LSQRequest *request);
    // Zero requests service on the next round. MaxTick waits for a
    // change. A finite start tick still owes the address-path delay.
    Tick prepareSince = 0;
    // Logical queue index. Squash can reuse a tail.
    size_t firstUnreadyLoad = 1;
    size_t firstUnauthorizedStore = 1;

    /** Ordinary store and the committed subset eligible for merge probes. */
    bool isOrdinaryStore(StoreQueue::iterator entry);
    bool isCoalescibleStore(StoreQueue::iterator entry);
    bool canSendTSOStore(StoreQueue::iterator entry);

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


    /** Debugging function to dump instructions in the LSQ. */
    void dumpInsts() const;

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

    /** A retained writeback is tied to the original request even after a
     *  squash. Do not release its packet before the completion callback. */
    struct Writeback
    {
        void process();
        PacketPtr pkt;
        LSQRequest *request;
    };
    void scheduleWriteback(const DynInstPtr &inst, PacketPtr pkt, Tick due);

  public:
    /**
     * Handles writing back and completing the load or store that has
     * returned from memory.
     *
     * @param pkt Response packet from the memory sub-system
     */
    bool recvTimingResp(PacketPtr pkt);

  private:
    friend LSQRequest;
    // Non-owning live demand requests, shared by load-stage observation
    // and speculative ownership arbitration. Check liveness at each use.
    std::vector<LSQRequest *> demandLoads;
    void watchDemandLoad(LSQRequest *request);
    void forgetDemandLoad(LSQRequest *request);

    /** The LSQUnit thread id. */
    ThreadID lsqID;
  public:
    /** The store queue. */
    StoreQueue storeQueue;

    /** The load queue. */
    LoadQueue loadQueue;
    StoreQueue::iterator storeBoundary(const DynInstPtr &load);

    // SSBench Table II, ixg6s. Load IP [8:0], untagged, initial state 0.
    std::array<uint8_t, 512> dependence{};
    uint8_t &dependenceState(const DynInstPtr &load);
    void trainDependence(LQEntry &entry);

  private:
    /** The number of store instructions in the SQ waiting to writeback. */
    int storesToWB;
    unsigned committedStoreLineCapacity = 0;
    Cycles splitStorePageLatency = Cycles(0);
    // Only single 64 B lines reach this path. Match the PA[6] partition
    // used by private data service, with independent write credits.
    static unsigned ntBank(Addr line) { return (line >> 6) & 1; }
    static constexpr unsigned StoreTransferWidth = 4;
    unsigned ntBankSlots = 0;
    NtWcBank ntBanks[2];
    unsigned ntOutstandingLimit = 0;
    unsigned ntInFlight = 0;
    Cycles ntMaxResidence{0};
    std::shared_ptr<StreamingDrain> ntDrain;
    Cycles ntReturnCycles{0};
    // One entry per accepted packet, including hints surviving squash.
    // Neither the packet nor the index refers to a live LQ slot.
    std::vector<std::pair<Addr, bool>> addressReadLines;
    unsigned storePrepareLookahead = 0;
    unsigned storePrepareLineLimit = 0;
    unsigned storePrepareSetLimit = 0;
    bool prepareWhileReadPending = false;
    Cycles storePrepareCycles{0};
    Cycles storeForwardingLatency = Cycles(0);
    Cycles storeCompletionCycles = Cycles(0);
    Cycles storeAddressForwardLatency = Cycles(0);
    Cycles blockedLoadReturnExtraLatency = Cycles(0);
    Cycles halfWidthPartialMergeLatency{0};
    bool waitingReadOnLine(const CommittedStoreEntry &entry) const;
    Cycles splitLoadExtraLatency = Cycles(0);
    std::deque<CommittedStoreEntry> committedStoreBuffer;
    // Logical stores remain live until their shared line response returns.
    unsigned committedStores = 0;
    // Only the final fragment carries the logical SQ credit.
    unsigned bufferedStoreCredits = 0;
    // Outstanding reservations including returns not yet sent to Rename.
    unsigned claimedLoads = 0;
    unsigned claimedStores = 0;
    unsigned ntSlots() const { return ntBanks[0].used() + ntBanks[1].used(); }
    void relieveNtPressure(unsigned remaining);
    unsigned readyStoreLines = 0;
    Tick nextNtSeal = MaxTick;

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

    using WaitFor = LQEntry::WaitFor;
    // A store notification visits its subscribers in program order. The
    // LQ entry owns the wait and identifies the exact key on cancellation.
    using WaitKey = std::pair<InstSeqNum, InstSeqNum>;
    std::map<WaitKey, DynInstPtr> selectiveBlockedLoads;
    // A subset of the above subscriptions. No packet or data until grant.
    std::map<InstSeqNum, DynInstPtr> deferredAddressReads;
    bool waitForStore(LSQRequest *request, InstSeqNum store, WaitFor reason,
                      bool physical_alias_candidate = false);
    void wakeSelectiveBlockedLoads(InstSeqNum first,
        WaitFor reason = WaitFor::Publication,
        const DynInstPtr &resolved_store = nullptr, bool offsets_only = false);
    void resumeSelectiveBlockedLoad(const DynInstPtr &load,
                                    const DynInstPtr &resolved_store);
    void prepareAddressRetry(LSQRequest *request, const LQEntry &entry,
                             const DynInstPtr &store);
    void discardForReplay(LSQRequest *request);
    void reissueBlockedLoad(const DynInstPtr &load);
    void observeStoreWait(const LQEntry::StoreWait &wait,
                          const DynInstPtr &load,
                          const DynInstPtr &resolved_store);
    static bool ordinaryUserWriteBack(LSQRequest *request);
    bool canReadBeforeStoreAddress(LSQRequest *request, const LQEntry &entry);
    enum class ProbeReason { Address, Lock };
    bool tryAddressWaitRead(const RequestPtr &src, ProbeReason reason);
    bool addressBankAvailable(Addr address) const;
    unsigned addressBankCredits = 0;
    Cycles storeAddressVisibilityCycles = Cycles(0);
    Cycles storeAliasCompareCycles = Cycles(0);
    bool canRetainLoadRequest(LSQRequest *request) const;
    /** A partially admitted split store still owns the SQ send cursor. */
    bool
    storeNeedsRetry()
    {
        return storeWBIt.dereferenceable() && storeWBIt->valid() &&
            storeWBIt->hasRequest() && storeWBIt->request()->retrying();
    }

    /** Ordinary stores retain ordered visibility across a bounded line window. */
    unsigned tsoStoresInFlight = 0;
    bool tsoInFlightSameLineEligible = false;
    bool tsoInFlightSecure = false;
    Addr tsoLastIssuedLine = 0;


    /** The oldest load that caused a memory ordering violation. */
    DynInstPtr memDepViolator;

  protected:
    // Will also need how many read/write ports the Dcache has.  Or keep track
    // of that in stage that is one level up, and only call executeLoad/Store
    // the appropriate number of times.
    struct LSQUnitStats : public statistics::Group
    {
        explicit LSQUnitStats(LSQUnit &unit);
        void accountNt();
        void preDumpStats() override;
        void resetStats() override;

        LSQUnit &unit;
        uint64_t lastNtCycle = 0;


        /** Total number of loads forwaded from LSQ stores. */
        statistics::Scalar forwLoads;
        statistics::Scalar halfWidthLoads;
        statistics::Scalar partialResponses, partialResponseCycles;
        statistics::Scalar dualHalfForwards;
        statistics::Scalar sameStartMixedStoreProducers;
        statistics::Scalar sameStartMixedStoreRejected;
        statistics::Scalar samePageSplitCandidates;
        statistics::Scalar samePageSplitForwarded;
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
        statistics::Scalar retainedStoreAddressWaitCycles;
        statistics::Scalar addressWaitNearCallCycles;
        statistics::Scalar addressWaitSeparateCycles;
        statistics::Scalar addressWaitDisjointCycles;
        statistics::Scalar storeAddressReplays;
        statistics::Scalar storesBypassedDuringTranslation;
        statistics::Scalar storeTranslationViolations;
        statistics::Scalar predictedIndependent;
        statistics::Scalar predictedDependent;
        statistics::Scalar storeBypassReplays;
        statistics::Scalar loadBankConflicts;
        statistics::Scalar storeBufferOffloaded;
        statistics::Scalar storeBufferSplitStores;
        statistics::Scalar splitPageStoreServices;
        statistics::Scalar storeBufferMerged;
        statistics::Scalar storeBufferSent;
        statistics::Scalar storeBufferLogicalSent;
        statistics::Value storeAdmissionLogicalLive;
        statistics::Value storeBufferInFlight, storeBufferLogicalInFlight;
        statistics::Scalar storeAdmissionLogicalEntryCycles;
        statistics::Scalar addressReadAttempts;
        statistics::Scalar lockedReadValues;
        statistics::Scalar lockedReadMissingCoverage;
        statistics::Scalar lockedReadPendingStore;
        statistics::Scalar lockedReadAddressWaits;
        statistics::Scalar lockedReadPendingRmw;
        statistics::Scalar lockedReadOverlap;
        statistics::Scalar lockedReadInvalidations;
        statistics::Scalar lockedReadLocalInvalidations;
        statistics::Scalar lockedReadRemoteAfterValue;
        statistics::Scalar lockedReadDisjointWrites;
        statistics::Scalar lockedReadAliasDeferrals;
        statistics::Scalar lockedReadReplays;
        statistics::Scalar lockedReadAttempts;
        statistics::Scalar lockedReadConflicts;
        statistics::Scalar lockedReadAccepted;
        statistics::Scalar addressReadLocalRejects;
        statistics::Scalar addressReadCreditRejects;
        statistics::Scalar addressReadCacheRejects;
        statistics::Scalar addressReadAccepted;
        statistics::Scalar addressReadResponses;
        statistics::Value addressReadLive;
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
        statistics::Scalar ntOpened;
        statistics::Scalar ntMerged;
        statistics::Scalar ntCoveredBytes;
        statistics::Scalar ntCompleted;
        statistics::Scalar ntWcSlotCycles;
        statistics::Scalar ntInFlightCycles;
        statistics::Value ntWcSlotsLive;
        statistics::Value ntInFlightLive;
        statistics::Scalar ntOutstandingWaitCycles;
        statistics::Scalar ntSameLineWaitCycles;
        statistics::Scalar ordinarySameLineWaitCycles;
        statistics::Scalar ntCacheWaitCycles;
        statistics::Scalar ntPortWaitCycles;
        statistics::Scalar ntFenceTailCycles;
        statistics::Scalar ntLineGroups;
        statistics::Scalar ntFullLines;
        statistics::Scalar ntFenceWaitCycles;
        statistics::Scalar ntSealPressure;
        statistics::Scalar ntCreditWaitCycles;
        statistics::Scalar ntSendRetries;
        statistics::Scalar ntSendWaitCycles;
        statistics::Scalar ntResponseCycles;
        statistics::Scalar ntSealFull;
        statistics::Scalar ntSealSwitch;
        statistics::Scalar ntSealFence;
        statistics::Scalar ntSealConflict;
        statistics::Scalar ntSealTimeout;
        statistics::Scalar ntResidenceCycles;

        /** Number of times the LSQ is blocked due to the cache. */
        statistics::Scalar blockedByCache;

        /** Buffer-mode exclusive permission prefetches issued. */
        statistics::Scalar storePrepareIssued;
        statistics::Scalar lockedPrepareIssued, lockedOrderReplays;

        /** Preparation requests sent before retirement, and without data. */
        statistics::Scalar storePrepareSpeculativeIssued;
        statistics::Scalar storePrepareBeforeData;
        statistics::Scalar storePrepareReadConflicts;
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
    EndpointQueue<Writeback> writebacks;

  public:
    Tick nextWriteback() const
    {
        Tick next = std::min(writebacks.next(), nextNtSeal);
        if (waitingForPageStore())
            next = std::min(next, storeWBIt->pageRelease);
        return next;
    }
    bool waitingForPageStore() const
    {
        return splitStorePageLatency != Cycles(0) &&
               storeWBIt.dereferenceable() && storeWBIt->valid() &&
               storeWBIt->pageRelease > curTick();
    }
    bool storeServicePending() const
    {
        return (storesToWB && !waitingForPageStore()) ||
               readyStoreLines || nextNtSeal <= curTick();
    }
    void deliverWritebacks(Tick now)
    {
        if (writebacks.next() <= now)
            writebacks.drain(now);
    }

    /** Executes the load at the given index. */
    Fault read(LSQRequest *request, ssize_t load_idx);
    void probeReadBehindLock(LSQRequest *request);
    bool startWatchedRead(LSQRequest *request);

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

  public:
    typedef typename CircularQueue<LQEntry>::iterator LQIterator;
    typedef typename CircularQueue<SQEntry>::iterator SQIterator;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_LSQ_UNIT_HH__
