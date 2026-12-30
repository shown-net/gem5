/*
 * Copyright (c) 2019-2021 ARM Limited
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
 * Copyright (c) 1999-2008 Mark D. Hill and David A. Wood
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

#ifndef __MEM_RUBY_SYSTEM_SEQUENCER_HH__
#define __MEM_RUBY_SYSTEM_SEQUENCER_HH__

#include <array>
#include <iostream>
#include <optional>
#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "cpu/testers/rubytest/RubyTester.hh"
#include "mem/ruby/common/Address.hh"
#include "mem/ruby/protocol/MachineType.hh"
#include "mem/ruby/protocol/RubyRequestType.hh"
#include "mem/ruby/protocol/SequencerRequestType.hh"
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/structures/PrivatePrefetcher.hh"
#include "mem/ruby/system/RubyPort.hh"
#include "mem/ruby/system/SequencerRequest.hh"
#include "params/RubySequencer.hh"

namespace gem5
{

namespace ruby
{

using SequencerRequestTable = std::unordered_map<Addr, LineRequests>;

class Sequencer : public RubyPort
{
  public:
    typedef RubySequencerParams Params;
    Sequencer(const Params &);
    ~Sequencer();
    void init() override;
    L1DataAccessResource *l1DataAccessResource() override;
    void prepareInstructionLookup(const RequestPtr &request) override;

    /**
     * Proxy function to writeCallback that first
     * invalidates the line address in the local monitor.
     */
    void writeCallbackScFail(Addr address,
                        DataBlock& data);

    /** The L0 controller may make marked stores visible only in this order. */
    bool isOrderedStoreReady(const RequestPtr &req) const;
    bool deferDisjointRead(const RequestPtr &request, Addr line);

    /** Avoid a locked RMW line for replacement and speculative reads. */
    bool isBlockedLine(Addr address) const override;
    bool hasPendingDemandRead(Addr address) const;
    bool waitsForOrderedHead(const RequestPtr &request) const;
    Cycles memoryOwnershipInterval(Cycles single, Cycles combined) const;
    void parkOrderedRefill(Addr address);

    // Public Methods
    virtual void wakeup(); // Used only for deadlock detection
    void resetStats() override;
    void collateStats();

    bool writeCallbackCBusy(Addr address, DataBlock &data,
                            const bool externalHit = false,
                            const int cBusy = -1,
                            const MachineType mach = MachineType_NUM,
                            const Cycles initialRequestTime = Cycles(0),
                            const Cycles forwardRequestTime = Cycles(0),
                            const Cycles firstResponseTime = Cycles(0),
                            const bool noCoales = false,
                            const bool retiredDataWitness = false,
                            const bool deferReadIssue = false);

    bool
    writeCallback(Addr address, DataBlock &data,
                  const bool externalHit = false,
                  const MachineType mach = MachineType_NUM,
                  const Cycles initialRequestTime = Cycles(0),
                  const Cycles forwardRequestTime = Cycles(0),
                  const Cycles firstResponseTime = Cycles(0),
                  const bool noCoales = false,
                  const bool retiredDataWitness = false)
    {
        return writeCallbackCBusy(address, data, externalHit, -1, mach,
                                  initialRequestTime, forwardRequestTime,
                                  firstResponseTime, noCoales, retiredDataWitness);
    }

    // Used only by the controller action immediately following an actual
    // data-block response, not by permission-only or final-hit inference.
    bool writeCallbackData(Addr address, DataBlock& data)
    {
        return writeCallback(address, data, true, MachineType_NUM, Cycles(0),
                             Cycles(0), Cycles(0), false, true);
    }
    bool writeCallbackColdFill(Addr address, DataBlock &data,
                               int service_source, int l3_outcome);

    // Write callback that prevents coalescing
    void writeUniqueCallback(Addr address, DataBlock& data)
    {
        writeCallbackCBusy(address, data, true, -1, MachineType_NUM, Cycles(0),
                           Cycles(0), Cycles(0), true);
    }

    void
    writeUniqueCallbackCBusy(Addr address, DataBlock &data,
                             const int cBusy = -1)
    {
        writeCallbackCBusy(address, data, true, cBusy, MachineType_NUM,
                           Cycles(0), Cycles(0), Cycles(0), true);
    }

    void stashCallback(Addr address);

    void readCallbackCBusy(Addr address, DataBlock &data,
                           const bool externalHit = false,
                           const int cBusy = -1,
                           const MachineType mach = MachineType_NUM,
                           const Cycles initialRequestTime = Cycles(0),
                           const Cycles forwardRequestTime = Cycles(0),
                           const Cycles firstResponseTime = Cycles(0),
                           const bool code_stale = false);

    void
    readCallback(Addr address, DataBlock &data, const bool externalHit = false,
                 const MachineType mach = MachineType_NUM,
                 const Cycles initialRequestTime = Cycles(0),
                 const Cycles forwardRequestTime = Cycles(0),
                 const Cycles firstResponseTime = Cycles(0),
                 const bool code_stale = false)
    {
        readCallbackCBusy(address, data, externalHit, -1, mach,
                          initialRequestTime, forwardRequestTime,
                          firstResponseTime, code_stale);
    }

    void atomicCallbackCBusy(Addr address, DataBlock &data,
                             const bool externalHit = false,
                             const int cBusy = -1,
                             const MachineType mach = MachineType_NUM,
                             const Cycles initialRequestTime = Cycles(0),
                             const Cycles forwardRequestTime = Cycles(0),
                             const Cycles firstResponseTime = Cycles(0));

    void
    atomicCallback(Addr address, DataBlock &data,
                   const bool externalHit = false,
                   const MachineType mach = MachineType_NUM,
                   const Cycles initialRequestTime = Cycles(0),
                   const Cycles forwardRequestTime = Cycles(0),
                   const Cycles firstResponseTime = Cycles(0))
    {
        atomicCallbackCBusy(address, data, externalHit, -1, mach,
                            initialRequestTime, forwardRequestTime,
                            firstResponseTime);
    }
    void readCallbackStale(Addr address, DataBlock &data)
    { readCallback(address, data, true, MachineType_NUM,
                   Cycles(0), Cycles(0), Cycles(0), true); }

    // MESIF_Three_Level data reads have request-local L1 observations.
    void readRequestCallback(Addr address, DataBlock &data,
                             const RequestPtr &request);
    bool hasCurrentSpeculativeLookup(const RequestPtr &request, Addr address);
    bool lookupPending(const RequestPtr &request, Addr address);
    bool prefetchwHasReader(Addr line) const;
    bool beginPhysicalLookup(const RequestPtr &request, Addr address);
    void deferL2Hint(Addr line, const DataBlock &data, Cycles delay);
    void trainPrefetch(Addr pc, Addr line, bool miss);
    void trainStream(Addr line, bool hardware);
    void registerReadFill(const RequestPtr &request, bool follower,
                          bool has_service_source);
    void notePendingRead(const RequestPtr &request);
    void readFillCallback(Addr address, DataBlock &data, int service_source,
                          int l2_outcome, int l3_outcome, bool stale = false,
                          bool clean_owner_hit = false);
    void readFillCallbackStale(Addr address, DataBlock &data)
    { readFillCallback(address, data, 0, 0, 0, true); }
    void retryInvalidatedFill(Addr address);


    void unaddressedCallback(Addr unaddressedReqId,
                             RubyRequestType requestType,
                             const MachineType mach = MachineType_NUM,
                             const Cycles initialRequestTime = Cycles(0),
                             const Cycles forwardRequestTime = Cycles(0),
                             const Cycles firstResponseTime = Cycles(0));

    void completeHitCallback(std::vector<PacketPtr>& list);
    void invL1Callback();
    void invL1();

    RequestStatus makeRequest(PacketPtr pkt) override;
    virtual bool empty() const;
    int outstandingCount() const override
    {
        return m_outstanding_count + m_store_prepare_outstanding +
               reservedLockedWrites;
    }

    bool isDeadlockEventScheduled() const override
    { return deadlockCheckEvent.scheduled(); }

    void descheduleDeadlockEvent() override
    { deschedule(deadlockCheckEvent); }

    virtual void print(std::ostream& out) const;

    void markRemoved();
    void storePrepareComplete();
    void yieldOwnership(Addr line) { ownershipLoss(line) = line; }
    void storePrepareCovered(bool in_progress);
    void evictionCallback(Addr address);
    void evictionCallback(Addr address, bool local_capacity);
    void instructionEvictionCallback(Addr address);
    int coreId() const { return m_coreId; }

    virtual int functionalWrite(Packet *func_pkt) override;

    void recordRequestType(SequencerRequestType requestType);
    statistics::Histogram& getOutstandReqHist() { return m_outstandReqHist; }

    statistics::Histogram& getLatencyHist() { return m_latencyHist; }
    statistics::Histogram& getTypeLatencyHist(uint32_t t)
    { return *m_typeLatencyHist[t]; }

    statistics::Histogram& getHitLatencyHist() { return m_hitLatencyHist; }
    statistics::Histogram& getHitTypeLatencyHist(uint32_t t)
    { return *m_hitTypeLatencyHist[t]; }

    statistics::Histogram& getHitMachLatencyHist(uint32_t t)
    { return *m_hitMachLatencyHist[t]; }

    statistics::Histogram& getHitTypeMachLatencyHist(uint32_t r, uint32_t t)
    { return *m_hitTypeMachLatencyHist[r][t]; }

    statistics::Histogram& getMissLatencyHist()
    { return m_missLatencyHist; }
    statistics::Histogram& getMissTypeLatencyHist(uint32_t t)
    { return *m_missTypeLatencyHist[t]; }

    statistics::Histogram& getMissMachLatencyHist(uint32_t t) const
    { return *m_missMachLatencyHist[t]; }

    statistics::Histogram&
    getMissTypeMachLatencyHist(uint32_t r, uint32_t t) const
    { return *m_missTypeMachLatencyHist[r][t]; }

    statistics::Histogram& getIssueToInitialDelayHist(uint32_t t) const
    { return *m_IssueToInitialDelayHist[t]; }

    statistics::Histogram&
    getInitialToForwardDelayHist(const MachineType t) const
    { return *m_InitialToForwardDelayHist[t]; }

    statistics::Histogram&
    getForwardRequestToFirstResponseHist(const MachineType t) const
    { return *m_ForwardToFirstResponseDelayHist[t]; }

    statistics::Histogram&
    getFirstResponseToCompletionDelayHist(const MachineType t) const
    { return *m_FirstResponseToCompletionDelayHist[t]; }

    statistics::Counter getIncompleteTimes(const MachineType t) const
    { return m_IncompleteTimes[t]; }

  protected:
    void issueReadyLineRequests(Addr address);
    void issueRequest(PacketPtr pkt, RubyRequestType type,
                      Cycles overlapped = Cycles(0));
    virtual void hitCallback(SequencerRequest *srequest, DataBlock &data,
                             bool llscSuccess, const MachineType mach,
                             const bool externalHit, const int cBusy,
                             const Cycles initialRequestTime,
                             const Cycles forwardRequestTime,
                             const Cycles firstResponseTime,
                             const bool was_coalesced);

    virtual bool processReadCallback(SequencerRequest &seq_req,
                                     DataBlock& data,
                                     const bool rubyRequest,
                                     bool externalHit,
                                     const MachineType mach,
                                     Cycles initialRequestTime,
                                     Cycles forwardRequestTime,
                                     Cycles firstResponseTime);

    void recordMissLatency(SequencerRequest* srequest, bool llscSuccess,
                           const MachineType respondingMach,
                           bool isExternalHit, Cycles initialRequestTime,
                           Cycles forwardRequestTime,
                           Cycles firstResponseTime);
    void completeDataFillRead(SequencerRequest &request, DataBlock &data);
    void supplyDataFillRead(SequencerRequest &request, DataBlock &data);
    void scheduleQueuedFills();
    void serviceQueuedFills();

  private:
    // Private copy constructor and assignment operator
    Sequencer(const Sequencer& obj);
    Sequencer& operator=(const Sequencer& obj);

  protected:
    // Retain packets and preserve same-line ordering independently of FBs.
    SequencerRequestTable m_RequestTable;
    std::deque<const Request *> m_orderedStores;
    uint64_t orderedStoreUnits = 0;
    std::unordered_set<Addr> m_parkedOrderedLines;
    void wakeParkedOrderedHead();
    bool tailCanFollow(Addr address) const;
    using ReadOrder = L1DataService::ReadOrder;
    ReadOrder readOrder(Addr line, const SequencerRequest &read) const;
    bool offerIndependentRead(Addr line, SequencerRequest &read);
    // UnadressedRequestTable contains "unaddressed" requests,
    // guaranteed not to alias each other
    std::unordered_map<uint64_t, SequencerRequest> m_UnaddressedRequestTable;

    Cycles m_deadlock_threshold;

    virtual RequestStatus insertRequest(PacketPtr pkt,
                                        RubyRequestType primary_type,
                                        RubyRequestType secondary_type);

  private:
    int m_max_outstanding_requests;
    std::unique_ptr<PrivatePrefetcher> dataPrefetcher;
    void offerHint(Addr pc, Addr target, bool l1);
    uint64_t nextHint[2] = {};

    int m_num_pending_invs;

    PacketPtr m_cache_inv_pkt;

    CacheMemory* m_dataCache_ptr;
    CacheMemory* m_instructionCache_ptr;

    // The cache access latency for top-level caches (L0/L1). These are
    // currently assessed at the beginning of each memory access through the
    // sequencer.
    // TODO: Migrate these latencies into top-level cache controllers.
    Cycles m_data_cache_hit_latency;
    Cycles m_inst_cache_hit_latency;

    // Global outstanding request count, across all request tables
    int m_outstanding_count;
    int m_store_prepare_outstanding;
    int reservedLockedWrites = 0;
    // One recently invalidated owner per L1 set. A competing RMW
    // should acquire such a line at the ordered read, not ping-pong
    // it between two speculative address probes.
    std::array<std::optional<Addr>, 64> yieldedLines{};
    std::optional<Addr> &ownershipLoss(Addr line)
    { return yieldedLines[(line >> 6) % yieldedLines.size()]; }
    bool m_deadlock_check_scheduled;

    int m_coreId;

    uint64_t m_unaddressedTransactionCnt;

    bool m_runningGarnetStandalone;

    //! Histogram for number of outstanding requests per cycle.
    statistics::Histogram m_outstandReqHist;

    //! Histogram for holding latency profile of all requests.
    statistics::Histogram m_latencyHist;
    std::vector<statistics::Histogram *> m_typeLatencyHist;

    //! Histogram for holding latency profile of all requests that
    //! hit in the controller connected to this sequencer.
    statistics::Histogram m_hitLatencyHist;
    std::vector<statistics::Histogram *> m_hitTypeLatencyHist;

    //! Histograms for profiling the latencies for requests that
    //! did not required external messages.
    std::vector<statistics::Histogram *> m_hitMachLatencyHist;
    std::vector<std::vector<statistics::Histogram *>> m_hitTypeMachLatencyHist;

    //! Histogram for holding latency profile of all requests that
    //! miss in the controller connected to this sequencer.
    statistics::Histogram m_missLatencyHist;
    std::vector<statistics::Histogram *> m_missTypeLatencyHist;

    //! Histograms for profiling the latencies for requests that
    //! required external messages.
    std::vector<statistics::Histogram *> m_missMachLatencyHist;
    std::vector<std::vector<statistics::Histogram *>>
        m_missTypeMachLatencyHist;

    //! Histograms for recording the breakdown of miss latency
    std::vector<statistics::Histogram *> m_IssueToInitialDelayHist;
    std::vector<statistics::Histogram *> m_InitialToForwardDelayHist;
    std::vector<statistics::Histogram *> m_ForwardToFirstResponseDelayHist;
    std::vector<statistics::Histogram *> m_FirstResponseToCompletionDelayHist;
    struct OrderedStoreStats : statistics::Group
    {
        statistics::Scalar retries, overlappedCycles, deferredNoWriteCallbacks;
        statistics::Scalar parked, woken, headRateRetries, parkedRefills;
        statistics::Scalar disjointReads, disjointHits, disjointFallbacks;
        explicit OrderedStoreStats(Sequencer *owner);
    } orderedStoreStats;
    struct HintStats : statistics::Group
    {
        statistics::Scalar requests, concurrent, offers, covered, full, sent;
        explicit HintStats(Sequencer *owner);
    } hintStats;
    struct StorePrepareStats : statistics::Group
    {
        statistics::Scalar accepted, completed;
        statistics::Scalar present, inProgress, deferredLocks;
        explicit StorePrepareStats(Sequencer *owner);
    } storePrepareStats;
    struct SaturationStats : statistics::Group
    {
        statistics::Scalar bufferFullRequests, bufferFullCycles;
        statistics::Scalar demandDataFullRequests, demandDataFullCycles;
        explicit SaturationStats(Sequencer *owner);
    } saturationStats;
    struct DataFillServiceStats : statistics::Group
    {
        statistics::Scalar queued, delivered, blockedCycles;
        statistics::Scalar coldPrefetchwReadJoins, noPrefetchCredit;
        statistics::Scalar walkLookupGrants, walkLookupCycles;
        statistics::Scalar walkLookupDenied;
        explicit DataFillServiceStats(Sequencer *owner);
    } dataFillServiceStats;
    struct ReadServiceStats : statistics::Group
    {
        statistics::Vector count, forwardCount, forwardCycles;
        statistics::Vector responseCycles, completionCycles;
        ReadServiceStats(Sequencer *owner, const char *group);
    } readServiceStats, pageWalkServiceStats;
    void recordReadService(const SequencerRequest &request);
    uint64_t lastBufferFullCycle = uint64_t(-1);
    uint64_t lastDemandDataFullCycle = uint64_t(-1);
    std::vector<statistics::Counter> m_IncompleteTimes;

    EventFunctionWrapper deadlockCheckEvent;
    MemberEventWrapper<&Sequencer::serviceQueuedFills> fillEvent;

    // support for LL/SC

    /**
     * Places the cache line address into the global monitor
     * tagged with this Sequencer object's version id.
     */
    void llscLoadLinked(const Addr);

    /**
     * Removes the cache line address from the global monitor.
     * This is independent of this Sequencer object's version id.
     */
    void llscClearMonitor(const Addr);

    /**
     * Searches for cache line address in the global monitor
     * tagged with this Sequencer object's version id.
     * If a match is found, the entry is is erased from
     * the global monitor.
     *
     * @return a boolean indicating if the line address was found.
     */
    bool llscStoreConditional(const Addr);


    /**
     * Increment the unaddressed transaction counter
     */
    void incrementUnaddressedTransactionCnt();

    /**
     * Generate the current unaddressed transaction ID based on the counter
     * and the Sequencer object's version id.
     */
    uint64_t getCurrentUnaddressedTransactionID() const;

  public:
    /**
     * Searches for cache line address in the global monitor
     * tagged with this Sequencer object's version id.
     *
     * @return a boolean indicating if the line address was found.
     */
    bool llscCheckMonitor(const Addr);


    /**
     * Removes all addresses from the local monitor.
     * This is independent of this Sequencer object's version id.
     */
    void llscClearLocalMonitor();
};

inline std::ostream&
operator<<(std::ostream& out, const Sequencer& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_SEQUENCER_HH__
