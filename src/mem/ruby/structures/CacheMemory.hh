/*
 * Copyright (c) 2020-2021, 2026 Arm Limited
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
 * Copyright (c) 1999-2012 Mark D. Hill and David A. Wood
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

#ifndef __MEM_RUBY_STRUCTURES_CACHEMEMORY_HH__
#define __MEM_RUBY_STRUCTURES_CACHEMEMORY_HH__

#include <array>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/replacement_policies/base.hh"
#include "mem/cache/replacement_policies/replaceable_entry.hh"
#include "mem/request.hh"
#include "mem/ruby/common/DataBlock.hh"
#include "mem/ruby/common/MachineID.hh"
#include "mem/ruby/common/NetDest.hh"
#include "mem/ruby/protocol/CacheRequestType.hh"
#include "mem/ruby/protocol/CacheResourceType.hh"
#include "mem/ruby/protocol/CoreSnoopResponse.hh"
#include "mem/ruby/protocol/RubyAccessRole.hh"
#include "mem/ruby/slicc_interface/AbstractCacheEntry.hh"
#include "mem/ruby/structures/ALUFreeListArray.hh"
#include "mem/ruby/structures/BankedArray.hh"
#include "mem/ruby/structures/HomeTransactions.hh"
#include "mem/ruby/structures/L1DataService.hh"
#include "mem/ruby/structures/L2CacheService.hh"
#include "mem/ruby/system/CacheRecorder.hh"
#include "params/RubyCache.hh"
#include "sim/clocked_object.hh"
#include "sim/probe/probe.hh"
#include "sim/sim_object.hh"

namespace gem5
{

class FerrerCoherenceObservation;

namespace ruby
{

class AbstractController;
class Sequencer;
enum class OffcoreLineHistory : uint8_t;

class CacheMemory : public SimObject
{
  public:
    typedef RubyCacheParams Params;
    typedef std::shared_ptr<replacement_policy::ReplacementData> ReplData;
    CacheMemory(const Params &p);
    ~CacheMemory();

    void init();

    // Public Methods
    // perform a cache access and see if we hit or not.  Return true on a hit.
    bool tryCacheAccess(Addr address, RubyRequestType type,
                        DataBlock*& data_ptr);

    // similar to above, but doesn't require full access check
    bool testCacheAccess(Addr address, RubyRequestType type,
                         DataBlock*& data_ptr);

    // tests to see if an address is present in the cache
    bool isTagPresent(Addr address) const;

    // Returns true if there is:
    //   a) a tag match on this address or there is
    //   b) an unused line in the same cache "way"
    bool cacheAvail(Addr address) const;

    // Returns a NULL entry that acts as a placeholder for invalid lines
    AbstractCacheEntry*
    getNullEntry() const
    {
        return nullptr;
    }

    // find an unused entry and sets the tag appropriate for the address
    AbstractCacheEntry* allocate(Addr address, AbstractCacheEntry* new_entry);
    void allocatePrivateL2(Addr address, AbstractCacheEntry* entry);
    void allocateVoid(Addr address, AbstractCacheEntry* new_entry)
    {
        allocate(address, new_entry);
    }

    // Explicitly free up this address
    void deallocate(Addr address);

    // Explicitly free up this entry
    void deallocate(AbstractCacheEntry *entry);

    // Flush all entries within the cache.
    // Mainly used for debug purposes
    void flushEntries();

    // Returns with the physical address of the conflicting cache line
    Addr cacheProbe(Addr address) const;
    Addr probeUnlocked(Addr address, const Sequencer &sequencer) const;

    // looks an address up in the cache
    AbstractCacheEntry* lookup(Addr address);
    const AbstractCacheEntry* lookup(Addr address) const;

    // Logical noninclusive directory. The protocol supplies a metadata-only
    // entry (no DataBlock); data remains exclusively in the bounded ways.
    // Its capacity is an explicit model proxy, not a measured SPR capacity.
    AbstractCacheEntry* lookupDirectory(Addr address);
    AbstractCacheEntry* allocateDirectory(Addr address,
                                         AbstractCacheEntry* entry);
    void deallocateDirectory(Addr address);
    int directorySize() const { return m_directory.size(); }

    // Optional finite snoop-filter index. Only protocol-owned private-copy
    // responsibility is represented here; LLC-only metadata remains in the
    // separate directory. A victim is never removed implicitly.
    bool sfEnabled() const { return !sfSets.empty(); }
    bool sfContains(Addr address) const;
    bool sfHasSpace(Addr address) const;
    Addr sfVictim(Addr address) const;
    void sfAllocate(Addr address);
    void sfTouch(Addr address);
    void sfRelease(Addr address);

    Cycles getTagLatency() const { return tagArray.getLatency(); }
    Cycles getDataLatency() const { return dataArray.getLatency(); }

    bool isBlockInvalid(int64_t cache_set, int64_t loc);
    bool isBlockNotBusy(int64_t cache_set, int64_t loc);

    // Hook for checkpointing the contents of the cache
    void recordCacheContents(int cntrl, CacheRecorder* tr,
                             AbstractController *owner) const;

    // Set this address to most recently used
    void setMRU(Addr address);
    void setMRUOnFill(Addr address);
    void setMRUOnMergedRequest(Addr address);
    void setMRU(Addr addr, int occupancy);
    void setMRU(AbstractCacheEntry* entry);
    int getReplacementWeight(int64_t set, int64_t loc);

    // Functions for locking and unlocking cache lines corresponding to the
    // provided address.  These are required for supporting atomic memory
    // accesses.  These are to be used when only the address of the cache entry
    // is available.  In case the entry itself is available. use the functions
    // provided by the AbstractCacheEntry class.
    void setLocked (Addr addr, int context);
    void clearLocked (Addr addr);
    void clearLockedAll (int context);
    bool isLocked (Addr addr, int context);

    // Print cache contents
    void print(std::ostream& out) const;
    void printData(std::ostream& out) const;

    bool checkResourceAvailable(CacheResourceType res, Addr addr);
    void recordRequestType(CacheRequestType requestType, Addr addr);

    // MESI controllers own the transaction in their TBE. This budget counts
    // only the TBEs which actually fetch a line, not every coherence TBE.
    bool canAllocateFill() const;
    bool canIssueOffcoreRead(Addr address, RubyAccessRole role);
    void allocateFill();
    void releaseFill();
    void recordFillBlocked();
    void recordL2DemandBlocked(bool fill);

    // L0 data fill-buffer ownership is distinct from the protocol TBE and
    // from the legacy lower-level fill budget. Addresses are cache lines.
    bool canAllocateDataFill(bool write_initiated);
    bool canAllocateReadFill(Addr line);
    void reserveUpgrade();
    void releaseUpgrade();
    void finishL2OnlyFill(Addr address);
    Cycles reserveOwnerForward(Cycles interval);
    Cycles reserveOwnershipResponse(Addr line, bool from_memory,
                                    Cycles interval, int burst, int refill);
    Cycles dirtyReadDelay(bool l1_present, Cycles extra, Cycles interval);
    void recordLockedRestart(Cycles delay);
    void recordLockedRefill();
    void allocateDataFill(Addr address, bool demand_read, bool write_initiated);
    void markSoftwarePrefetchFill(Addr address);
    void observeSoftwarePrefetchHit(Addr address);
    bool dataFillReturning(Addr address) const;
    void startDataFillReturn(Addr address);
    void markDataFillReady(Addr address);
    void finishDataFill(Addr address);
    void recordDemandFillBlocked();
    void beginDemandFillWait(PacketPtr packet, bool write_initiated);
    void endDemandFillWait(PacketPtr packet);
    void beginPrepareFillWait(const RequestPtr &request);
    void endPrepareFillWait(const RequestPtr &request);
    bool dataFillPending(Addr address) const;
    bool dataFillPresent(Addr address) const;
    bool dataFillReady(Addr address) const;
    bool advanceDataFillInstall(Addr address);
    void installDataFill(Addr address);
    void observeDataFillDemandRead(Addr address);
    unsigned activeDemandReadFills() const
    { return l1DataService.demandReadCount(); }
    bool hasDemandReadFill() const
    { return l1DataService.demandReadCount() != 0; }
    // The Sequencer owns the packets; the L1D service owns return bandwidth.
    void lockedTransition(bool begin);
    void setDataFillResponseWidths(unsigned response, unsigned shared)
    { l1DataService.setReturnWidths(response, shared); }
    bool hasDataFillResponseLimit() const
    { return l1DataService.hasReturnLimit(); }
    bool tryDataFillResponse(uint64_t cycle)
    { return l1DataService.tryReturn(cycle); }
    size_t pendingDataFillResponses() const
    { return l1DataService.pendingResponseCount(); }
    bool hasPendingDataFillResponses() const
    { return l1DataService.hasPendingResponses(); }
    bool hasOverdueDataFillResponse(Cycles now, Cycles threshold) const
    { return l1DataService.hasOverdueResponse(now, threshold); }
    void enqueueDataFillResponse(const SequencerRequest &request,
                                 const DataBlock &data)
    { l1DataService.enqueueResponse(request, data); }
    std::unique_ptr<L1DataService::PendingResponse>
    dequeueDataFillResponse(uint64_t cycle)
    { return l1DataService.dequeueResponse(cycle); }
    int functionalWriteDataFillResponses(Packet *pkt)
    { return l1DataService.functionalWriteResponses(pkt); }
    void registerDataFillRead(SequencerRequest &request, bool follower,
                              bool has_service_source);
    void cancelDataFillRead(SequencerRequest &request);
    size_t selectDataFillReads(LineRequests &line);
    void recordL1DataHitRead();
    void recordL1DataFillRead();
    void recordL1OrderedStore(unsigned logical_stores, unsigned enabled_bytes);
    bool canPublishOrderedStore(Addr line, uint64_t cycle) const
    { return l1DataService.canPublishStore(line, cycle); }
    void notePublishedOrderedStore(Addr line, uint64_t cycle)
    { l1DataService.notePublishedStore(line, cycle); }
    L1DataAccessResource *dataAccessResource()
    { return l1DataService.dataAccess(); }
    void invalidateSpeculativeLookups(Addr address);
    bool speculativeL1LookupEnabled() const { return speculativeL1Lookup; }
    bool isSpeculativeLookupValid(const L1IndexPreparation &lookup,
                                  Addr address) const;
    bool isSpeculativeLookupCurrent(const L1IndexPreparation &lookup,
                                    Addr address) const;
    std::shared_ptr<L1IndexPreparation> beginInstructionLookup(
        Addr address, unsigned bytes);
    std::shared_ptr<L1IndexPreparation> beginDataLookup(
        Addr address, unsigned access_bytes, unsigned fragment_bytes,
        uint64_t operation, bool instruction);
    bool canReadSnoop();
    void recordReadSnoop();
    void setL1Permission(AbstractCacheEntry *entry, AccessPermission permission);
    bool hasReadableData(Addr address) const;

    // hardware transactional memory
    void htmAbortTransaction();
    void htmCommitTransaction();

    void setRubySystem(RubySystem* rs);

  public:
    int getCacheSize() const { return m_cache_size; }
    int getCacheAssoc() const { return m_cache_assoc; }
    bool sameSet(Addr first, Addr second) const
    {
        return addressToCacheSet(first) == addressToCacheSet(second);
    }
    int getNumBlocks() const { return m_cache_num_sets * m_cache_assoc; }
    Addr getAddressAtIdx(int idx) const;

    // Replay needs the same bank-local index functions as lookup.
    int64_t addressToCacheSet(Addr address) const;
    size_t addressToSfSet(Addr address) const;
    unsigned warmupSlots(Addr address, bool snoop) const;

  private:
    // Given a cache tag: returns the index of the tag in a set.
    // returns -1 if the tag is not found.
    int findTagInSet(int64_t line, Addr tag) const;
    int findTagInSetIgnorePermissions(int64_t cacheSet, Addr tag) const;

    // Private copy constructor and assignment operator
    CacheMemory(const CacheMemory& obj);
    CacheMemory& operator=(const CacheMemory& obj);

  private:
    // Data Members (m_prefix)
    bool m_is_instruction_only_cache;

    // The first index is the # of cache lines.
    // The second index is the the amount associativity.
    std::unordered_map<Addr, int> m_tag_index;
    std::unordered_map<Addr, std::unique_ptr<AbstractCacheEntry>> m_directory;
    // A replacement releases its slot before the incoming request retries.
    std::unordered_set<unsigned> replacedWays;
    std::vector<std::vector<AbstractCacheEntry*> > m_cache;
    // Each set is ordered least-recently-used to most-recently-used. A scan
    // is bounded by sfWays and has no side table with independent capacity.
    std::vector<std::vector<Addr>> sfSets;
    unsigned sfWays = 0;

    /** We use the replacement policies from the Classic memory system. */
    replacement_policy::Base *m_replacementPolicy_ptr;

    BankedArray dataArray;
    BankedArray tagArray;
    ALUFreeListArray atomicALUArray;

    int m_cache_size;
    int m_cache_num_sets;
    int m_cache_num_set_bits;
    int m_cache_assoc;
    int m_start_index_bit;
    unsigned m_index_divisor;
    unsigned m_index_xor_shift1;
    unsigned m_index_xor_shift2;
    bool m_resource_stalls;
    int m_block_size;
    bool m_is_power_of_2_sets;
    struct OffcoreTransaction {
        RubyAccessRole role;
        RequestPtr request;
        Tick sent = curTick();
        Tick demandAt = MaxTick;
        bool dispatched = false, l2Hint = false;
        int source = 0, l3Outcome = 0;
        bool dirty = false, dataObserved = false, cleanSharedSnoop = false;
        bool dirtyHome = false;
        OffcoreLineHistory history{};
    };
    std::unordered_map<Addr, OffcoreTransaction> offcoreOwnership;
    unsigned offcoreDemandRfos = 0;
    // One private-L2 outgoing read transaction per line; followers share it.
    std::unordered_map<Addr, OffcoreTransaction> offcoreReads;
    // Demand and prefetch reads share a fixed local lookup time.
    struct ReadStart { uint64_t cycle; Addr line; };
    std::deque<ReadStart> readStarts;
    unsigned offcoreDemandDataReads = 0;
    unsigned offcoreDemandCodeReads = 0;
    unsigned offcoreDataAndWalkReads = 0;
    unsigned offcorePrefetchReads = 0;
    using HomeOp = HomeTransactions::Op;
    using HomePhase = HomeTransactions::Phase;
    using HomeRequest = HomeTransactions::Request;
    HomeTransactions homeTransactions;
    VictimAdmission victimAdmission;
    const bool homeLocalDDR;
    void admitHome(Addr address, int sender, HomeOp op, bool miss);
    void advanceHome(Addr address, HomePhase phase, Cycles lookup = Cycles(0));
    void accountHome(const HomeRequest &request, uint64_t elapsed);
    std::unordered_map<Addr, std::vector<std::shared_ptr<FerrerCoherenceObservation>>>
        ferrerMemoryWaiters;
    const unsigned llcRequestorCount;

    OwnershipBandwidth ownershipBandwidth;
    OwnershipBandwidth dirtyReadBandwidth;
    OwnershipBandwidth instructionReturn;
    L1DataService l1DataService;
    const Cycles dirtyWritebackCycles;
    const Cycles instructionReturnInterval;
    const Cycles privateReadBankInterval;
    const Cycles privateReadQueueCycles;
    const unsigned privateReadBurst;
    ProbePointArg<bool> demandFillActivity;
    void notifyDemandChange(unsigned previous);
    const bool speculativeL1Lookup;
    uint64_t lastInstructionLookupCycle = uint64_t(-1);
    std::vector<uint64_t> speculativeSetGeneration;
    std::vector<std::vector<uint64_t>> speculativeWayGeneration;
    std::shared_ptr<L1IndexPreparation> captureSpeculativeLookup(
        Addr address, Tick ready, unsigned fragment_bytes);
    L2CacheService l2CacheService;
    // The L1 controller can use a different clock from RubySystem. Keep the
    // occupancy integral in the controller/core domain when configured.
    class DataFillClock : public Clocked
    {
      public:
        explicit DataFillClock(ClockDomain &domain) : Clocked(domain) {}
    };
    std::unique_ptr<DataFillClock> dataFillClock;
    uint64_t lastDataFillCycle = 0;
    unsigned lockedLines = 0;
    bool lastAccountedDemandFillFull = false;
    bool lastFullIncludingPrepare = false;
    uint64_t lastDemandFillBlockedCycle = uint64_t(-1);
    uint64_t lastL2DemandBlockedCycle = uint64_t(-1);
    uint64_t lastL2DemandFillBlockedCycle = uint64_t(-1);
    uint64_t lastPrivateReadIssueWaitCycle = uint64_t(-1);
    // Requests are owned by the Sequencer until their mandatory message is
    // accepted. The pointer is used only as an identity, never dereferenced.
    struct FillWaiter
    {
        bool write;
        unsigned bank;
    };
    std::unordered_map<PacketPtr, FillWaiter> demandFillWaiters;
    // Preparations have no Packet. The queued RubyRequest retains the
    // original Request across recycles until popCpu removes this observer.
    std::unordered_set<gem5::Request *> prepareFillWaiters;
    unsigned demandFillReadWaiters[2] = {};
    unsigned demandFillWriteWaiters = 0;
    uint64_t currentDataFillCycle() const;
    void accountDataFillCycles();
    void releaseDataFill(Addr address, L1DataService::Release reason);
    void accountFillWait(uint64_t elapsed);
    bool waitingOnReadBank() const;
    bool demandFillBlocked() const;
    Tick firstAuthorizedPrepare() const;
    void accountOffcoreReads(uint64_t elapsed);
    void startOffcoreRead(OffcoreTransaction &txn);
    void startDemandRead(const OffcoreTransaction &txn);
    void accountReadMiss(const OffcoreTransaction &txn, bool complete);
    void sampleReadMisses();

    /**
     * We store all the ReplacementData in a 2-dimensional array. By doing
     * this, we can use all replacement policies from Classic system. Ruby
     * cache will deallocate cache entry every time we evict the cache block
     * so we cannot store the ReplacementData inside the cache entry.
     * Instantiate ReplacementData for multiple times will break replacement
     * policy like TreePLRU.
     */
    std::vector<std::vector<ReplData> > replacement_data;

    /**
     * Set to true when using WeightedLRU replacement policy, otherwise, set to
     * false.
     */
    bool m_use_occupancy;

    RubySystem *m_ruby_system = nullptr;

    Addr
    makeLineAddress(Addr addr) const
    {
        return ruby::makeLineAddress(addr, floorLog2(m_block_size));
    }

    private:
      struct CacheMemoryStats : public statistics::Group
      {
          explicit CacheMemoryStats(CacheMemory *parent);
          void preDumpStats() override;
          void resetStats() override;
          CacheMemory *owner;

          statistics::Scalar numDataArrayReads;
          statistics::Scalar numDataArrayWrites;
          statistics::Scalar numTagArrayReads;
          statistics::Scalar numTagArrayWrites;

          statistics::Scalar numTagArrayStalls;
          statistics::Scalar numDataArrayStalls;

          statistics::Scalar numAtomicALUOperations;
          statistics::Scalar numAtomicALUArrayStalls;

          statistics::Scalar fillAllocations;
          statistics::Scalar upgradeAllocations, upgradeCompletions;
          statistics::Scalar l2OnlyPrepares;
          statistics::Scalar fillCompletions;
          statistics::Scalar fillBlockedRequests;
          statistics::Average fillOccupancy;
          statistics::Scalar l2DemandFillBlockedCycles;
          statistics::Scalar dataFillDemandBlockedCycles;
          statistics::Scalar dataFillReadBankWaitCycles;
          statistics::Scalar dataFillDemandWaitFullActive;
          statistics::Scalar dataFillPrepareOnlyWaitCycles;
          statistics::Scalar dataFillCommittedPrepareCycles;
          statistics::Scalar lockedReadRestarts, lockedReadRestartCycles;
          statistics::Scalar lockedPrepareRefills;
          statistics::Scalar dataFillWithPrepareWaitPeriods;
          statistics::Vector dataFillDemandReadDepth;
          statistics::Scalar detachedReadLeaders, detachedReadJoins;
          statistics::Scalar detachedReadPending, detachedOnlyPending;
          statistics::Vector dataFillConsumerDepth;
          statistics::Scalar dataFillReadyEntryCycles;
          statistics::Scalar dataFillCancellations;
          statistics::Scalar dataFillInstallBlocked;
          statistics::Scalar dataFillInstallServiceCycles;
          statistics::Scalar l1DataHitReadRequests;
          statistics::Scalar l1DataFillReadResponses;
          statistics::Scalar l1OrderedStorePackets;
          statistics::Scalar l1OrderedStoreLogicalStores;
          statistics::Scalar l1OrderedStoreEnabledBytes;
          statistics::Scalar l1FillReadRegistrations;
          statistics::Scalar l1FillFollowerRegistrations;
          statistics::Scalar l1FillReadSelections;
          statistics::Scalar l1FillReadCancellations;
          statistics::Scalar hardwarePrefetchHits;
          statistics::Scalar storePrepareHits, storePrepareTrueMisses;
          statistics::Vector fillPhysicalColour, fillSetColour;
          statistics::Scalar modelL1CapacityReplacements, softwarePrefetchRfo;
          statistics::Scalar modelL1DirtyWritebacks;
          statistics::Scalar dirtyStoreVictimRetries, privateReadBankRetries;
          statistics::Scalar privateReadBankWaitCycles;
          statistics::Scalar privateReadIssueWaitCycles;
          statistics::Vector offcoreDataReadDepth;
          statistics::Vector offcoreDemandRfoDepth;
          statistics::Scalar currentDemandRfos;
          statistics::Scalar offcorePrepareRequests, offcoreSoftwareRfoRequests;
          statistics::Vector llcCoreReferences, llcCoreMisses;
          statistics::Scalar llcLocalMemoryReads, llcLocalMemoryWrites;
          statistics::Scalar llcAbsentFlushRequests;
          statistics::Value UNC_CHA_CLOCKTICKS, UNC_CHA_CMS_CLOCKTICKS;
          statistics::Group imcWrites;
          statistics::Scalar writeFull, writePartial;

          // hardware transactional memory
          statistics::Histogram htmTransCommitReadSet;
          statistics::Histogram htmTransCommitWriteSet;
          statistics::Histogram htmTransAbortReadSet;
          statistics::Histogram htmTransAbortWriteSet;

          statistics::Scalar m_demand_hits;
          statistics::Scalar m_demand_misses;
          statistics::Formula m_demand_accesses;

          statistics::Scalar m_prefetch_hits;
          statistics::Scalar m_prefetch_misses;
          statistics::Formula m_prefetch_accesses;

          statistics::Vector m_accessModeType;
      } cacheMemoryStats;

      struct L1Pending : public statistics::Group
      {
          explicit L1Pending(CacheMemory *parent);
          void preDumpStats() override;
          void resetStats() override;
          CacheMemory *owner;
          statistics::Scalar PENDING, PENDING_CYCLES, FB_FULL, FB_FULL_PERIODS;
          statistics::Scalar L2_STALLS;
      } l1Pending;

      statistics::Group lockCycles;
      statistics::Scalar cacheLockDuration;

      statistics::Group l1Data, prefetchHit, l2LinesIn;
      statistics::Scalar replacements, swpfHits, l2Installs, hardwareMisses;

      struct L2RequestStats : public statistics::Group
      {
          explicit L2RequestStats(CacheMemory *parent);
          statistics::Scalar ALL_DEMAND_MISS, MISS, HIT;
          statistics::Scalar ALL_DEMAND_REFERENCES, ALL_HWPF, REFERENCES;
          statistics::Scalar DEMAND_DATA_RD_HIT, DEMAND_DATA_RD_MISS;
          statistics::Scalar ALL_DEMAND_DATA_RD, CODE_RD_HIT, CODE_RD_MISS;
          statistics::Scalar ALL_CODE_RD, RFO_HIT, RFO_MISS, ALL_RFO;
          statistics::Scalar ALL_CODE_RD_USER, ALL_CODE_RD_NONUSER;
          statistics::Scalar ALL_CODE_RD_UNKNOWN;
          statistics::Scalar SWPF_HIT, SWPF_MISS, HWPF_MISS;
          statistics::Vector codeMissAddress;
          statistics::Scalar pageWalkMiss;
      } l2RequestStats;

      struct RequestQueueStats : public statistics::Group
      {
          explicit RequestQueueStats(CacheMemory *parent);
          CacheMemory *const owner;
          statistics::Scalar FULL_CYCLES;
          statistics::Scalar modelFullPeriods, modelPeak, modelCurrent;
          statistics::Scalar modelEntryCycles, modelEnqueues, modelDequeues;
          uint64_t last = 0;
          unsigned depth = 0, peak = 0;
          bool full = false;
          void sample();
          void observe(unsigned level, unsigned capacity);
          void preDumpStats() override;
          void resetStats() override;
      } requestQueueStats;

      struct L2LineOutStats : public statistics::Group
      {
          explicit L2LineOutStats(CacheMemory *parent);
          statistics::Scalar SILENT, NON_SILENT, USELESS_HWPF;
          statistics::Scalar modelCleanWritebacks, modelDirtyWritebacks;
          statistics::Scalar modelAllReplacements, modelInvalidWays;
      } l2LineOutStats;

      struct L2TransStats : public statistics::Group
      {
          explicit L2TransStats(CacheMemory *parent);
          statistics::Scalar L2_WB;
      } l2TransStats;

      struct CoreSnoopResponseStats : public statistics::Group
      {
          explicit CoreSnoopResponseStats(CacheMemory *parent);
          statistics::Scalar MISS, I_HIT_FSE, S_HIT_FSE, S_FWD_M, I_FWD_M;
          statistics::Scalar I_FWD_FE, S_FWD_FE, modelOther, modelResponses;
          statistics::Scalar dirtyReadL1, dirtyReadL2Only, dirtyReadWaitCycles;
      } coreSnoopResponseStats;

      struct OffcoreRequestStats : public statistics::Group
      {
          explicit OffcoreRequestStats(CacheMemory *parent);
          void preDumpStats() override;
          CacheMemory *owner;
          statistics::Scalar DEMAND_RFO, L3_MISS_DEMAND_DATA_RD;
          statistics::Scalar DATA_RD, ALL_REQUESTS;
          statistics::Scalar DEMAND_DATA_RD, DEMAND_CODE_RD, trackedDataAndWalk;
          statistics::Scalar trackedDataAndWalkResponses;
          statistics::Scalar modelPromotedReads, modelPromotedResponses;
          statistics::Vector modelDemandReadLatency;
      } offcoreRequestStats;

      statistics::Group longestLatency;
      statistics::Scalar llcReference, llcMiss;

      struct OffcoreOutstandingStats : public statistics::Group
      {
          explicit OffcoreOutstandingStats(CacheMemory *parent);
          void preDumpStats() override;
          void resetStats() override;
          CacheMemory *owner;
          statistics::Scalar DEMAND_DATA_RD, CYCLES_WITH_DEMAND_DATA_RD;
          statistics::Scalar CYCLES_WITH_DEMAND_RFO;
          statistics::Scalar DATA_RD, CYCLES_WITH_DATA_RD;
          statistics::Scalar L3_MISS_DEMAND_DATA_RD;
          statistics::Scalar modelHomeMissPending;
          statistics::Scalar currentDemandDataReads;
          statistics::Scalar DEMAND_CODE_RD, CYCLES_WITH_DEMAND_CODE_RD;
          statistics::Scalar currentDemandCodeReads;
          statistics::Scalar modelDataAndWalk, modelCyclesWithDataAndWalk;
          statistics::Scalar currentDataAndWalk;
      } offcoreOutstandingStats;

      struct OffcoreOcrStats : public statistics::Group
      {
          struct DemandDataStats : public statistics::Group
          {
              explicit DemandDataStats(statistics::Group *parent);
              statistics::Scalar ANY_RESPONSE, LOCAL_DRAM, L3_HIT, L3_MISS;
              statistics::Scalar unknownResponse, peerResponse, invalidatedResponse;
              statistics::Scalar llcLookupHit, llcLookupMiss, llcLookupUnknown;
              statistics::Scalar llcLookupForwarded;
              statistics::Scalar snoopHitWithFwd, snoopHitm, snoopHitNoFwd;
              statistics::Scalar modelFirstLineMemory, modelPriorDataMemory;
              statistics::Scalar modelNoPriorDataMemory, modelFirstLineHit;
          } demandData;
          struct DemandCodeStats : public statistics::Group
          {
              explicit DemandCodeStats(statistics::Group *parent);
              statistics::Scalar ANY_RESPONSE, LOCAL_DRAM, L3_HIT, L3_MISS;
              statistics::Scalar unknownResponse, peerResponse, invalidatedResponse;
              statistics::Scalar snoopHitm;
          } demandCode;
          struct DemandRfoStats : public statistics::Group
          {
              explicit DemandRfoStats(statistics::Group *parent);
              statistics::Scalar ANY_RESPONSE, LOCAL_DRAM, L3_HIT, L3_MISS;
              statistics::Scalar unknownResponse, noDataResponse, peerResponse;
              statistics::Scalar grantOnly;
              statistics::Scalar llcLookupHit, llcLookupMiss, llcLookupUnknown;
              statistics::Scalar llcLookupForwarded, llcLookupUpgrade;
              statistics::Scalar snoopHitm, modelSnoopHitNoFwd;
          } demandRfo;
          struct ReadsToCoreStats : public statistics::Group
          {
              explicit ReadsToCoreStats(statistics::Group *parent);
              statistics::Scalar ANY_RESPONSE, LOCAL_DRAM, L3_HIT, L3_MISS;
              statistics::Scalar snoopHitWithFwd, snoopHitm, snoopHitNoFwd;
              statistics::Scalar unknownResponse, prefetchResponses;
              void complete(int source, bool dirty, bool checked);
          } reads;
          statistics::Group l1Hardware, l2Hardware;
          statistics::Scalar l1Response, l2Response;
          statistics::Group streaming, modified, rfoToCore, writeEstimate;
          statistics::Scalar streamAny, streamHit, streamMiss, modifiedAny;
          statistics::Scalar rfoHitM, writeMemory;
          explicit OffcoreOcrStats(CacheMemory *parent);
      } offcoreOcrStats;

      struct ChaRequestStats : public statistics::Group
      {
          explicit ChaRequestStats(CacheMemory *parent);
          statistics::Scalar READS, WRITES;
          statistics::Scalar READS_LOCAL, dataRead, codeRead, ownershipRead;
          statistics::Scalar WRITES_LOCAL, writeVictim, writeStream, writeSnoop;
          statistics::Scalar unclassifiedUpgrade;
          statistics::Scalar ntAbsent, ntShared, ntHome;
          statistics::Scalar ntLocalRecall, ntRemoteRecall, ntInvTargets;
          statistics::Scalar ntWritebackBlocked, ntWritebacks;
          statistics::Scalar ntFull, ntPartial, ntReadMerge, ntOwnerMerge;
          statistics::Scalar ntPublishCycles, ntWritebackCycles;
      } chaRequestStats;

      struct ChaLookupStats : public statistics::Group
      {
          explicit ChaLookupStats(CacheMemory *parent);
          statistics::Scalar ALL;
          statistics::Scalar MISS_ALL;
          statistics::Scalar LOCALLY_HOMED_ADDRESS;
          statistics::Scalar DATA_RD;
          statistics::Scalar LOCAL_DATA_RD;
          statistics::Scalar LOCAL_DMND_DATA_RD;
          statistics::Scalar LOCAL_PF_DATA_RD;
          statistics::Scalar DATA_READ_ALL;
          statistics::Scalar DATA_READ_LOCAL;
          statistics::Scalar DATA_READ_MISS;
          statistics::Scalar RFO;
          statistics::Scalar RFO_LOCAL;
          statistics::Scalar LOCAL_RFO;
          statistics::Scalar LOCAL_DMND_RFO;
          statistics::Scalar LOCAL_PF_RFO;
          statistics::Scalar CODE;
          statistics::Scalar LOCAL_CODE;
          statistics::Scalar LOCAL_DMND_CODE;
          statistics::Scalar FLUSH_INV;
          statistics::Scalar LOCAL_FLUSH_INV;
          statistics::Scalar LOCAL_PF;
          statistics::Scalar WRITE_LOCAL;
      } chaLookupStats;

      struct ChaVictimStats : public statistics::Group
      {
          explicit ChaVictimStats(CacheMemory *parent);
          statistics::Scalar LOCAL_ALL;
          statistics::Scalar LOCAL_M;
          statistics::Scalar LOCAL_E;
          statistics::Scalar LOCAL_S;
          statistics::Scalar M_STATE;
          statistics::Scalar E_STATE;
          statistics::Scalar S_STATE;
      } chaVictimStats;

      struct TorEvents : public statistics::Group
      {
          TorEvents(CacheMemory *parent, const char *name);
          void add(HomeOp op, bool miss, uint64_t amount);
          CacheMemory *owner;
          statistics::Scalar IA, IA_MISS, IA_HIT;
          statistics::Scalar IA_WBMTOI, IA_WBEFTOI, IA_WBEFTOE;
          statistics::Scalar IA_DRD, IA_CRD, IA_RFO, IA_DRDPTE;
          statistics::Scalar IA_HIT_DRD, IA_HIT_CRD, IA_HIT_RFO, IA_HIT_DRDPTE;
          statistics::Scalar IA_MISS_DRD, IA_MISS_CRD, IA_MISS_RFO, IA_MISS_DRDPTE;
          statistics::Scalar IA_CLFLUSH, IA_WCIL, IA_WCILF;
          statistics::Scalar IA_MISS_WCIL, IA_MISS_WCILF;
          statistics::Scalar IA_MISS_DRD_LOCAL, IA_MISS_CRD_LOCAL;
          statistics::Scalar IA_MISS_RFO_LOCAL;
          statistics::Scalar IA_MISS_DRD_DDR, IA_MISS_DRD_LOCAL_DDR;
          statistics::Scalar IA_MISS_WCIL_DDR, IA_MISS_WCILF_DDR;
          statistics::Scalar IA_MISS_LOCAL_WCIL_DDR, IA_MISS_LOCAL_WCILF_DDR;
      };

      struct ChaTorInsertStats : public TorEvents
      {
          explicit ChaTorInsertStats(CacheMemory *parent);
          void insert(int sender, HomeOp op, bool miss);
          statistics::Scalar modelWorkerIA, modelWorkerIAMiss;
          statistics::Scalar modelWorkerIAData, modelWorkerIAMissData;
          statistics::Scalar modelWorkerIACode, modelWorkerIAMissCode;
          statistics::Scalar modelWorkerIARfo, modelWorkerIAMissRfo;
          statistics::Scalar modelWorkerIAPte, modelWorkerIAMissPte;
          statistics::Scalar modelWorkerIAModifiedWB;
          statistics::Scalar modelWorkerIACleanWB;
          statistics::Scalar modelWorkerIACodeWB;
          statistics::Scalar modelAllCompletions, modelMerged, modelWBCompletions;
          statistics::Scalar modelBypassClean, modelBypassDirty;
          statistics::Scalar modelPrefetchwInserts;
          statistics::Scalar modelCompletions, modelCodeCompletions;
          statistics::Scalar modelRfoCompletions, modelPrefetchwCompletions;
      } chaTorInsertStats;

      struct ChaTorOccupancyStats : public TorEvents
      {
          explicit ChaTorOccupancyStats(CacheMemory *parent);
          void preDumpStats() override;
          void resetStats() override;
          statistics::Scalar modelPrefetchwOccupancy;
          statistics::Scalar modelDataGrantPending, modelRfoGrantPending;
          statistics::Scalar modelCurrent, modelCurrentCode, modelCurrentRfo;
          statistics::Scalar modelCurrentPrefetchw;
          statistics::Scalar modelCurrentAll, modelCurrentWB;
          statistics::Scalar modelLookupCycles, modelPeerCycles;
          statistics::Scalar modelMemoryCycles, modelGrantCycles, modelWritebackCycles;
      } chaTorOccupancyStats;

    public:
      // These function increment the number of demand hits/misses by one
      // each time they are called
      void profileDemandHit();
      void profileDemandMiss();
      void profileNativeRequest(RubyAccessRole role, bool miss,
                                bool ownership, RequestPtr request);
      void profileL2Replacement(Addr line, bool dirty, bool writeback, bool unused);
      void profileCoreSnoopResponse(CoreSnoopResponse kind);
      void profileLlcLookup(int requestor, bool miss);
      void profileLlcReadRequest();
      void profileLlcWriteRequest(bool partial);
      void profileLlcAbsentFlush();
    void profileChaLocalRead(int kind);
    void profileChaLookup(RubyAccessRole role, bool miss, bool writeback,
                          bool invalidate);
    void profileChaEviction(bool dirty, bool shared);
    void profileChaRequest(Addr address, int sender, bool miss,
                           RubyAccessRole role);
    void profileChaFlush(Addr address, int sender, bool miss);
    void profileChaStream(Addr address, int sender, bool miss, bool full);
    void profileChaVictim(Addr address, int sender, bool miss, bool dirty,
                          RubyAccessRole role);
    void releaseChaVictim(Addr address, int sender);
    void bypassVictim(bool dirty);
    void observeHomeReuse(bool hit, bool reused)
    { victimAdmission.access(hit, reused); }
    bool replaceVictim(bool reused, int percentage) const
    { return victimAdmission.replace(reused, percentage); }
    void acceptVictim(int percentage) { victimAdmission.returned(percentage); }
    void beginChaPeer(Addr address) { advanceHome(address, HomePhase::Peer); }
    void profileChaWrite(bool stream, bool snoop);
    void profileWriteResponse(int stream_outcome);
    void profileFlushSend() { ++offcoreRequestStats.ALL_REQUESTS; }
    void profileStreamAbsent() { ++chaRequestStats.ntAbsent; }
    void profileStreamHome() { ++chaRequestStats.ntHome; }
    void profileStreamShared(int targets);
    void profileStreamRecall(bool local, bool partial);
    void profileStreamBlocked() { ++chaRequestStats.ntWritebackBlocked; }
    void profileStreamPublish(Cycles elapsed, bool full, bool fetched);
    void finishStreamWriteback(RequestPtr request, Cycles elapsed, Tick visible);
    Tick streamReturnDelay(RequestPtr request) const;
    void grantChaRequest(Addr address, Cycles lookup);
    void completeChaRequests(Addr address);
    void beginOffcoreOwnership(Addr address, RubyAccessRole role,
                               RequestPtr request);
    void observeOffcoreOwnershipData(Addr address, int source, int l3_outcome,
                                     bool dirty, bool dirty_home);
    void endOffcoreOwnership(Addr address, bool upgrade);
    RequestPtr beginOffcoreRead(Addr address, RubyAccessRole role,
                                RequestPtr request, Cycles lookup, bool l2_hint);
    void promoteOffcoreRead(Addr address, RequestPtr request);
    void endOffcoreRead(Addr address, int source, int l3_outcome,
                        bool dirty, bool invalidated, bool checked);
    void endOffcoreForward(Addr address);
    void acknowledgeOffcoreInvalidation(Addr address, int count);
    void observeOffcoreSharedSnoop(Addr address);
    void beginHomeMemoryWait(Addr address, RequestPtr request,
                             RubyAccessRole role, Cycles lookup);
    bool endHomeMemoryWait(Addr address, RequestPtr request);
    void profileDataReplacement(Addr address);
    void reserveDirtyWriteback();
    bool storeVictimAvailable();
    bool privateReadAvailable(Addr line);
    bool canIssuePrivateRead(Addr line);
    Cycles reserveInstructionReturn();
    Cycles reservePrivateRead(Addr line);
      void profileDataLineFill();
      void profilePrivateL2Fill(Addr address);
      void profileHardwareMiss() { ++hardwareMisses; }
      void profilePrefetchHit();
      void profilePrefetchMiss();
};

std::ostream& operator<<(std::ostream& out, const CacheMemory& obj);

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_STRUCTURES_CACHEMEMORY_HH__
