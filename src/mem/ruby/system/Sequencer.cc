/*
 * Copyright (c) 2019-2021,2023 ARM Limited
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
 * Copyright (c) 1999-2008 Mark D. Hill and David A. Wood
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

#include "mem/ruby/system/Sequencer.hh"

#include <algorithm>
#include <cstring>
#include <iterator>

#include "base/logging.hh"
#include "base/str.hh"
#include "cpu/testers/rubytest/RubyTester.hh"
#include "debug/LLSC.hh"
#include "debug/ProtocolTrace.hh"
#include "debug/RubyHitMiss.hh"
#include "debug/RubySequencer.hh"
#include "debug/RubyStats.hh"
#include "mem/packet.hh"
#include "mem/inst_code.hh"
#include "mem/l1_data_access.hh"
#include "mem/tso_ordered_store.hh"
#include "mem/taotrace_response.hh"
#include "mem/perf_cache_native.hh"
#include "mem/llc_fill_audit.hh"
#include "mem/ruby/profiler/Profiler.hh"
#include "mem/ruby/protocol/PrefetchBit.hh"
#include "mem/ruby/protocol/RubyAccessMode.hh"
#include "mem/ruby/slicc_interface/RubyRequest.hh"
#include "mem/ruby/slicc_interface/RubySlicc_Util.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "sim/system.hh"

namespace gem5
{

namespace ruby
{

namespace
{

bool
isDemandRead(const SequencerRequest &request)
{
    const auto type = request.m_type;
    const auto *pkt = request.pkt;
    return (type == RubyRequestType_LD ||
            type == RubyRequestType_Load_Linked ||
            type == RubyRequestType_RMW_Read ||
            type == RubyRequestType_Locked_RMW_Read) &&
        pkt && pkt->req &&
        (pkt->req->isPTWalk() ||
         (!pkt->req->isPrefetch() && !pkt->cmd.isSWPrefetch()));
}

unsigned
ownershipUnits(Request &req, const TSOOrderedStore &store)
{
    // Partial lines require a merge with the bytes fetched by the RFO.
    // Only a fully populated publication can use the combined drain rate.
    if (req.getSize() != 64 || req.isMasked())
        return 1;
    return store.ownershipUnits(req.getFlags() & Request::REP_BULK);
}

// LD includes the optional unlocked RMW read after its write permission
// check in the MMU. All exclusive RMW reads have a distinct primary type.
bool
isIndependentDataRead(const SequencerRequest &request)
{
    const auto *pkt = request.pkt;
    return request.m_type == RubyRequestType_LD && pkt && pkt->req &&
        !pkt->cmd.isSWPrefetch() && !pkt->req->isPrefetch() &&
        !pkt->req->isUncacheable() && !pkt->req->isStrictlyOrdered() &&
        !pkt->req->isLLSC() && !pkt->req->isLockedRMW();
}

// A read-only software prefetch is an ordering-neutral hint: an ordinary
// demand load may join its fill without waiting for the prefetch clone to
// complete. Exclusive hints and all write/atomic paths remain barriers.
bool
isReadFillShareable(const SequencerRequest &request)
{
    if (isIndependentDataRead(request))
        return true;
    const auto *pkt = request.pkt;
    return request.m_type == RubyRequestType_LD && pkt && pkt->req &&
        pkt->cmd.isSWPrefetch() && !pkt->needsWritable() &&
        !pkt->req->isUncacheable() && !pkt->req->isStrictlyOrdered() &&
        !pkt->req->isLLSC() && !pkt->req->isReadModifyWrite();
}

// An exclusive RMW read requests write permission but still needs its own
// lookup after an older same-line write changes the DataBlock.  It remains an
// ordering barrier and must not join the independent read/fill path.
bool
isUnlockedRmwRead(const SequencerRequest &request)
{
    const auto *pkt = request.pkt;
    return request.m_type == RubyRequestType_RMW_Read && pkt && pkt->req &&
        !pkt->req->isUncacheable() && !pkt->req->isStrictlyOrdered();
}

bool
isColdPrefetchwReader(const SequencerRequest &request)
{
    if (!isIndependentDataRead(request) || request.issuedToL1)
        return false;
    const auto *pkt = request.pkt;
    return !pkt->needsWritable() && !pkt->isAtomicOp() &&
        !pkt->isHtmTransactional() && !pkt->req->isPTWalk() &&
        !pkt->req->isLocalAccess() && !pkt->req->isCacheMaintenance() &&
        !pkt->req->isMasked();
}

bool
usesPrivateL1Service(RubySystem *system)
{
    return system->getProtocolInfo().isMesifThreeLevel();
}

} // anonymous namespace

Sequencer::OrderedStoreStats::OrderedStoreStats(Sequencer *owner)
    : statistics::Group(owner, "orderedStore"),
      ADD_STAT(retries, statistics::units::Count::get(),
               "Ordered aliased store retries after an older line callback"),
      ADD_STAT(overlappedCycles, statistics::units::Cycle::get(),
               "Sum of retry entry cycles overlapped with alias waiting"),
      ADD_STAT(deferredNoWriteCallbacks, statistics::units::Count::get(),
               "Write callbacks deferred before completing any store"),
      ADD_STAT(parked, statistics::units::Count::get(),
               "Out-of-order store callbacks parked until predecessor completion"),
      ADD_STAT(woken, statistics::units::Count::get(),
               "Parked ordered lines reissued through L0 as the new head"),
      ADD_STAT(headRateRetries, statistics::units::Count::get(),
               "Head stores retried after the same-cycle visibility limit"),
      ADD_STAT(parkedRefills, statistics::units::Count::get(),
               "Ordered stores waiting for the global head before a local refill"),
      ADD_STAT(disjointReads, statistics::units::Count::get(),
               "Stable L1 lookups issued past disjoint ordinary stores"),
      ADD_STAT(disjointHits, statistics::units::Count::get(),
               "Reads supplied by L1 while a disjoint older store remains"),
      ADD_STAT(disjointFallbacks, statistics::units::Count::get(),
               "Lookups returned to line order before taking data")
{}

Sequencer::HintStats::HintStats(Sequencer *owner)
    : statistics::Group(owner, "hints"),
      ADD_STAT(requests, statistics::units::Count::get(),
               "Read misses presented to the page stream"),
      ADD_STAT(concurrent, statistics::units::Count::get(),
               "Observations with concurrent demand fills"),
      ADD_STAT(offers, statistics::units::Count::get(),
               "Predicted lines before the private tag and queue filters"),
      ADD_STAT(covered, statistics::units::Count::get(),
               "Predictions already in the private cache or in flight"),
      ADD_STAT(full, statistics::units::Count::get(),
               "Predictions refused by the issue queue"),
      ADD_STAT(sent, statistics::units::Count::get(),
               "Hardware predictions offered to the private controller")
{}

Sequencer::StorePrepareStats::StorePrepareStats(Sequencer *owner)
    : statistics::Group(owner, "storePrepare"),
      ADD_STAT(accepted, statistics::units::Count::get(),
               "Early ownership requests admitted to the Ruby mandatory queue"),
      ADD_STAT(completed, statistics::units::Count::get(),
               "Early ownership requests removed from the outstanding budget"),
      ADD_STAT(present, statistics::units::Count::get(),
               "Hints covered by existing private ownership"),
      ADD_STAT(inProgress, statistics::units::Count::get(),
               "Hints covered by an ongoing ownership transaction"),
      ADD_STAT(deferredLocks, statistics::units::Count::get(),
               "Early locked prepares deferred after a peer took ownership")
{}

Sequencer::SaturationStats::SaturationStats(Sequencer *owner)
    : statistics::Group(owner, "saturation"),
      ADD_STAT(bufferFullRequests, statistics::units::Count::get(),
               "Requests rejected by the Sequencer packet limit, including retries"),
      ADD_STAT(bufferFullCycles, statistics::units::Cycle::get(),
               "Ruby cycles with at least one packet-limit rejection"),
      ADD_STAT(demandDataFullRequests, statistics::units::Count::get(),
               "Demand data requests rejected by the Sequencer packet limit"),
      ADD_STAT(demandDataFullCycles, statistics::units::Cycle::get(),
               "Ruby cycles with at least one demand data packet-limit rejection")
{}

Sequencer::DataFillServiceStats::DataFillServiceStats(Sequencer *owner)
    : statistics::Group(owner, "dataFillService"),
      ADD_STAT(queued, statistics::units::Count::get(),
               "Data-fill reads waiting for finite return service"),
      ADD_STAT(delivered, statistics::units::Count::get(),
               "Ordinary data-fill reads delivered by the return path"),
      ADD_STAT(blockedCycles, statistics::units::Cycle::get(),
               "Core cycles ending with queued data-fill reads"),
      ADD_STAT(coldPrefetchwReadJoins, statistics::units::Count::get(),
               "Demand reads supplied by their queued cold PREFETCHW fill"),
      ADD_STAT(noPrefetchCredit, statistics::units::Count::get(),
               "Exclusive software hints declined at full ownership capacity"),
      ADD_STAT(walkLookupGrants, statistics::units::Count::get(),
               "Page-walk physical L1 lookup grants with an admission tick"),
      ADD_STAT(walkLookupCycles, statistics::units::Cycle::get(),
               "Sum of cycles from admission to each such grant"),
      ADD_STAT(walkLookupDenied, statistics::units::Count::get(),
               "Page-walk physical L1 lookup attempts denied by the array")
{}

namespace
{
enum class ReadPath {
    L1D, L2, L1I, LLC, CleanPeer, DirtyPeer, CheckedHome,
    Memory, MemoryFallback, Follower, Unknown, NumPaths
};

ReadPath
readPath(const TaoTraceRubyResponseExtension &ext)
{
    if (ext.serviceFactIdentityAmbiguous) return ReadPath::Unknown;
    if (ext.l1FinalMask == LookupHit) return ReadPath::L1D;
    const auto &service = ext.serviceFacts;
    if (service.followerSources) return ReadPath::Follower;
    switch (service.requestSuppliers) {
      case RetiredSiblingL1I: return ReadPath::L1I;
      case RetiredLlc: return ReadPath::LLC;
      case RetiredCheckedLlc: return ReadPath::CheckedHome;
      case RetiredCleanPeer: return ReadPath::CleanPeer;
      case RetiredDirtyPeer: return ReadPath::DirtyPeer;
      case RetiredLocalMemory:
        return service.dataL3Mask & LookupForwarded ?
            ReadPath::MemoryFallback : ReadPath::Memory;
      default:
        return service.dataL2Mask == LookupHit ?
            ReadPath::L2 : ReadPath::Unknown;
    }
}
}

Sequencer::ReadServiceStats::ReadServiceStats(Sequencer *owner, const char *group)
    : statistics::Group(owner, group),
      ADD_STAT(count, statistics::units::Count::get(),
               "Completed independent cacheable read packets by final path"),
      ADD_STAT(forwardCount, statistics::units::Count::get(),
               "Completed reads observing a forwarded GETS"),
      ADD_STAT(forwardCycles, statistics::units::Cycle::get(),
               "Sum from admission to first GETS forward of final attempt"),
      ADD_STAT(responseCycles, statistics::units::Cycle::get(),
               "Sum from admission to private data selection"),
      ADD_STAT(completionCycles, statistics::units::Cycle::get(),
               "Sum from admission to Sequencer completion")
{
    constexpr const char *names[] = {
        "l1d", "l2", "l1i", "llc", "cleanPeer", "dirtyPeer", "checkedHome",
        "memory", "memoryFallback", "follower", "unknown"
    };
    static_assert(std::size(names) == unsigned(ReadPath::NumPaths));
    for (auto *stat : {&count, &forwardCount, &forwardCycles,
                       &responseCycles, &completionCycles}) {
        stat->init(std::size(names));
        for (unsigned i = 0; i < std::size(names); ++i)
            stat->subname(i, names[i]);
    }
}

void
Sequencer::recordReadService(const SequencerRequest &request)
{
    const auto &req = request.pkt->req;
    if (!isIndependentDataRead(request)) return;
    auto &stats = req->isPTWalk() ? pageWalkServiceStats : readServiceStats;
    const auto obs = req->getExtension<TaoTraceRubyResponseExtension>();
    if (!obs || !obs->hasAdmissionTick) {
        ++stats.count[unsigned(ReadPath::Unknown)];
        return;
    }
    const unsigned path = unsigned(readPath(*obs));
    const Tick start = obs->lastAdmissionTick;
    ++stats.count[path];
    if (obs->forwardTick && obs->forwardTick >= start) {
        ++stats.forwardCount[path];
        stats.forwardCycles[path] +=
            uint64_t(ticksToCycles(obs->forwardTick - start));
    }
    // Unqueued paths can first expose the data at completion.
    const Tick ready = obs->dataReadyTick ? obs->dataReadyTick : curTick();
    stats.responseCycles[path] += uint64_t(ticksToCycles(ready - start));
    stats.completionCycles[path] += uint64_t(ticksToCycles(curTick() - start));
}

Sequencer::Sequencer(const Params &p)
    : RubyPort(p),
      orderedStoreStats(this), hintStats(this), storePrepareStats(this),
      saturationStats(this), dataFillServiceStats(this),
      readServiceStats(this, "readService"),
      pageWalkServiceStats(this, "pageWalkService"),
      m_IncompleteTimes(MachineType_NUM),
      deadlockCheckEvent([this]{ wakeup(); }, "Sequencer deadlock check"),
      fillEvent(*this)
{
    m_outstanding_count = 0;
    m_store_prepare_outstanding = 0;

    m_dataCache_ptr = p.dcache;
    m_instructionCache_ptr = p.icache;
    m_max_outstanding_requests = p.max_outstanding_requests;
    if (p.ip_prefetch_depth || p.stream_prefetch_depth || p.dcu_prefetch ||
        p.adjacent_prefetch) {
        fatal_if(p.ip_prefetch_depth > 63 || p.stream_prefetch_depth > 63,
                 "Private prefetch lookahead must fit a 4 KiB page");
        dataPrefetcher = std::make_unique<PrivatePrefetcher>(
            p.ip_prefetch_depth, p.stream_prefetch_depth,
            p.dcu_prefetch, p.adjacent_prefetch);
    }
    if (p.data_fill_response_width || p.data_request_return_width) {
        fatal_if(!m_dataCache_ptr,
                 "Finite L1 data-fill response service requires a data cache");
        m_dataCache_ptr->setDataFillResponseWidths(
            p.data_fill_response_width, p.data_request_return_width);
    }
    m_deadlock_threshold = p.deadlock_threshold;

    m_coreId = p.coreid; // for tracking the two CorePair sequencers
    assert(m_max_outstanding_requests > 0);
    assert(m_deadlock_threshold > 0);

    m_unaddressedTransactionCnt = 0;

    m_runningGarnetStandalone = p.garnet_standalone;

    m_num_pending_invs = 0;
    m_cache_inv_pkt = nullptr;

    // These statistical variables are not for display.
    // The profiler will collate these across different
    // sequencers and display those collated statistics.
    m_outstandReqHist.init(10);
    m_latencyHist.init(10);
    m_hitLatencyHist.init(10);
    m_missLatencyHist.init(10);

    for (int i = 0; i < RubyRequestType_NUM; i++) {
        m_typeLatencyHist.push_back(new statistics::Histogram());
        m_typeLatencyHist[i]->init(10);

        m_hitTypeLatencyHist.push_back(new statistics::Histogram());
        m_hitTypeLatencyHist[i]->init(10);

        m_missTypeLatencyHist.push_back(new statistics::Histogram());
        m_missTypeLatencyHist[i]->init(10);
    }

    for (int i = 0; i < MachineType_NUM; i++) {
        m_hitMachLatencyHist.push_back(new statistics::Histogram());
        m_hitMachLatencyHist[i]->init(10);

        m_missMachLatencyHist.push_back(new statistics::Histogram());
        m_missMachLatencyHist[i]->init(10);

        m_IssueToInitialDelayHist.push_back(new statistics::Histogram());
        m_IssueToInitialDelayHist[i]->init(10);

        m_InitialToForwardDelayHist.push_back(new statistics::Histogram());
        m_InitialToForwardDelayHist[i]->init(10);

        m_ForwardToFirstResponseDelayHist.push_back(
            new statistics::Histogram());
        m_ForwardToFirstResponseDelayHist[i]->init(10);

        m_FirstResponseToCompletionDelayHist.push_back(
            new statistics::Histogram());
        m_FirstResponseToCompletionDelayHist[i]->init(10);
    }

    for (int i = 0; i < RubyRequestType_NUM; i++) {
        m_hitTypeMachLatencyHist.push_back(
            std::vector<statistics::Histogram *>());
        m_missTypeMachLatencyHist.push_back(
            std::vector<statistics::Histogram *>());

        for (int j = 0; j < MachineType_NUM; j++) {
            m_hitTypeMachLatencyHist[i].push_back(new statistics::Histogram());
            m_hitTypeMachLatencyHist[i][j]->init(10);

            m_missTypeMachLatencyHist[i].push_back(
                new statistics::Histogram());
            m_missTypeMachLatencyHist[i][j]->init(10);
        }
    }

}

Sequencer::~Sequencer()
{
}

void
Sequencer::init()
{
    RubyPort::init();
    fatal_if(dataPrefetcher && (!usesPrivateL1Service(m_ruby_system) ||
             m_ruby_system->getBlockSizeBytes() != 64 || !m_dataCache_ptr),
             "Private prefetch requires a MESIF data cache and 64-byte lines");
}

void
Sequencer::llscLoadLinked(const Addr claddr)
{
    fatal_if(m_dataCache_ptr == NULL,
        "%s must have a dcache object to support LLSC requests.", name());
    AbstractCacheEntry *line = m_dataCache_ptr->lookup(claddr);
    if (line) {
        line->setLocked(m_version);
        DPRINTF(LLSC, "LLSC Monitor - inserting load linked - "
                      "addr=0x%lx - cpu=%u\n", claddr, m_version);
    }
}

void
Sequencer::llscClearMonitor(const Addr claddr)
{
    // clear monitor is called for all stores and evictions
    if (m_dataCache_ptr == NULL)
        return;
    AbstractCacheEntry *line = m_dataCache_ptr->lookup(claddr);
    if (line && line->isLocked(m_version)) {
        line->clearLocked();
        DPRINTF(LLSC, "LLSC Monitor - clearing due to store - "
                      "addr=0x%lx - cpu=%u\n", claddr, m_version);
    }
}

bool
Sequencer::llscStoreConditional(const Addr claddr)
{
    fatal_if(m_dataCache_ptr == NULL,
        "%s must have a dcache object to support LLSC requests.", name());
    AbstractCacheEntry *line = m_dataCache_ptr->lookup(claddr);
    if (!line)
        return false;

    DPRINTF(LLSC, "LLSC Monitor - clearing due to "
                  "store conditional - "
                  "addr=0x%lx - cpu=%u\n",
                  claddr, m_version);

    if (line->isLocked(m_version)) {
        line->clearLocked();
        return true;
    } else {
        line->clearLocked();
        return false;
    }
}

bool
Sequencer::llscCheckMonitor(const Addr address)
{
    assert(m_dataCache_ptr != NULL);
    const Addr claddr = makeLineAddress(address);
    AbstractCacheEntry *line = m_dataCache_ptr->lookup(claddr);
    if (!line)
        return false;

    if (line->isLocked(m_version)) {
        return true;
    } else {
        return false;
    }
}

void
Sequencer::llscClearLocalMonitor()
{
    m_dataCache_ptr->clearLockedAll(m_version);
}

void
Sequencer::wakeup()
{
    assert(drainState() != DrainState::Draining);

    // Check for deadlock of any of the requests
    Cycles current_time = curCycle();

    // Check across all outstanding requests
    [[maybe_unused]] int total_outstanding = 0;

    for (const auto &table_entry : m_RequestTable) {
        for (const auto &seq_req : table_entry.second) {
            if (current_time - seq_req.issue_time < m_deadlock_threshold)
                continue;

            const auto line = table_entry.first;
            const auto *pkt = seq_req.pkt;
            const bool fill = m_dataCache_ptr &&
                m_dataCache_ptr->dataFillPresent(line);
            const bool full = m_dataCache_ptr && !m_dataCache_ptr->cacheAvail(line);
            const Addr victim = full ? m_dataCache_ptr->cacheProbe(line) : 0;
            panic("Possible Deadlock detected. Sequencer %d addr=%#x "
                  "cmd=%s type=%s/%s requestor=%d ptwalk=%d issued=%d "
                  "disjoint=%d parked=%d queued=%d fill=%d ready=%d "
                  "returning=%d permission=%s age=%u cycles "
                  "stalled=%d mandatory=%d blocked=%d snoop=%d "
                  "pending=%d current=%d readable=%d cpuReady=%d "
                  "readFill=%d bank=%d full=%d victim=%#x victimBlocked=%d\n",
                  m_version, pkt->getAddr(), pkt->cmdString(),
                  RubyRequestType_to_string(seq_req.m_type),
                  RubyRequestType_to_string(seq_req.m_second_type),
                  pkt->req->requestorId(), pkt->req->isPTWalk(),
                  seq_req.issuedToL1, seq_req.disjointLookup,
                  m_parkedOrderedLines.count(line), table_entry.second.size(),
                  fill, fill && m_dataCache_ptr->dataFillReady(line),
                  fill && m_dataCache_ptr->dataFillReturning(line),
                  AccessPermission_to_string(m_controller->getAccessPermission(line)),
                  uint64_t(current_time - seq_req.issue_time),
                  m_mandatory_q_ptr->hasStalledMsg(line),
                  m_mandatory_q_ptr->getSize(curTick()),
                  m_controller->isBlocked(line),
                  m_controller->hasPendingCoherenceRequest(line),
                  lookupPending(pkt->req, pkt->getAddr()),
                  hasCurrentSpeculativeLookup(pkt->req, pkt->getAddr()),
                  m_dataCache_ptr && m_dataCache_ptr->hasReadableData(line),
                  m_mandatory_q_ptr->isReady(curTick()),
                  m_dataCache_ptr && m_dataCache_ptr->canAllocateReadFill(line),
                  m_dataCache_ptr && m_dataCache_ptr->privateReadAvailable(line),
                  full, victim, full && m_controller->isBlocked(victim));
        }
        total_outstanding += table_entry.second.size();
    }

    if (m_dataCache_ptr) {
        panic_if(m_dataCache_ptr->hasOverdueDataFillResponse(
                     current_time, m_deadlock_threshold),
                 "Data-fill return service deadlocked");
        total_outstanding += m_dataCache_ptr->pendingDataFillResponses();
    }
    assert(m_outstanding_count == total_outstanding);

    if (m_outstanding_count > 0) {
        // If there are still outstanding requests, keep checking
        schedule(deadlockCheckEvent, clockEdge(m_deadlock_threshold));
    }
}

int
Sequencer::functionalWrite(Packet *func_pkt)
{
    int num_written = RubyPort::functionalWrite(func_pkt);

    for (const auto &table_entry : m_RequestTable) {
        for (const auto& seq_req : table_entry.second) {
            if (seq_req.functionalWrite(func_pkt))
                ++num_written;
        }
    }
    if (m_dataCache_ptr)
        num_written += m_dataCache_ptr->functionalWriteDataFillResponses(func_pkt);
    // Functional writes to addresses being monitored
    // will fail (remove) the monitor entry.
    llscClearMonitor(makeLineAddress(func_pkt->getAddr()));

    return num_written;
}

void Sequencer::resetStats()
{
    orderedStoreStats.resetStats();
    saturationStats.resetStats();
    lastBufferFullCycle = lastDemandDataFullCycle = uint64_t(-1);
    m_outstandReqHist.reset();
    m_latencyHist.reset();
    m_hitLatencyHist.reset();
    m_missLatencyHist.reset();
    for (int i = 0; i < RubyRequestType_NUM; i++) {
        m_typeLatencyHist[i]->reset();
        m_hitTypeLatencyHist[i]->reset();
        m_missTypeLatencyHist[i]->reset();
        for (int j = 0; j < MachineType_NUM; j++) {
            m_hitTypeMachLatencyHist[i][j]->reset();
            m_missTypeMachLatencyHist[i][j]->reset();
        }
    }

    for (int i = 0; i < MachineType_NUM; i++) {
        m_missMachLatencyHist[i]->reset();
        m_hitMachLatencyHist[i]->reset();

        m_IssueToInitialDelayHist[i]->reset();
        m_InitialToForwardDelayHist[i]->reset();
        m_ForwardToFirstResponseDelayHist[i]->reset();
        m_FirstResponseToCompletionDelayHist[i]->reset();

        m_IncompleteTimes[i] = 0;
    }
}

// Insert the request in the request table. Return RequestStatus_Aliased
// if the entry was already present, or RequestStatus_PrefetchSkipped when a
// redundant software prefetch is intentionally consumed without insertion.
RequestStatus
Sequencer::insertRequest(PacketPtr pkt, RubyRequestType primary_type,
                         RubyRequestType secondary_type)
{
    // See if we should schedule a deadlock check
    if (!deadlockCheckEvent.scheduled() &&
        drainState() != DrainState::Draining) {
        schedule(deadlockCheckEvent, clockEdge(m_deadlock_threshold));
    }

    if (isTlbiCmdRequest(primary_type)) {
        assert(primary_type == secondary_type);

        switch (primary_type) {
        case RubyRequestType_TLBI_EXT_SYNC_COMP:
            // Don't have to store any data on this
            break;
        case RubyRequestType_TLBI:
        case RubyRequestType_TLBI_SYNC:
            {
                incrementUnaddressedTransactionCnt();

                // returns pair<inserted element, was inserted>
                [[maybe_unused]] auto insert_data = \
                    m_UnaddressedRequestTable.emplace(
                        getCurrentUnaddressedTransactionID(),
                        SequencerRequest(
                            pkt, primary_type, secondary_type, curCycle()));

                // if insert_data.second is false, wasn't inserted
                assert(insert_data.second &&
                       "Another TLBI request with the same ID exists");

                DPRINTF(RubySequencer, "Inserting TLBI request %016x\n",
                        getCurrentUnaddressedTransactionID());

                break;
            }

        default:
            panic("Unexpected TLBI RubyRequestType");
        }

        return RequestStatus_Ready;
    }

    // If command is MemSyncReq, it is used to invalidate the cache.
    // As the cache invalidation requests are already issued in invL1(),
    // there is no need to create a new request for the same here.
    // Instead, return RequestStatus_Aliased, and make the sequencer skip
    // an extra issueRequest
    if (pkt->cmd == MemCmd::MemSyncReq) {
        return RequestStatus_Aliased;
    }

    Addr line_addr = makeLineAddress(pkt->getAddr());
    // For software prefetches, if the same cache line is already requested we
    // can skip emplacing it on the request table, this way we won't need to
    // handle any response at all. Close the native lifecycle at this exact
    // production point instead of reporting a Ruby admission that can never
    // receive a response.
    auto &seq_req_list = m_RequestTable[line_addr];
    if (pkt->cmd.isSWPrefetch() &&
        (seq_req_list.size() > 1 ||
         (!seq_req_list.empty() && !pkt->needsWritable() &&
          pkt->req->getExtension<L2PrefetchTarget>() &&
          seq_req_list.front().pkt->cmd.isSWPrefetch()) ||
         (!seq_req_list.empty() && usesPrivateL1Service(m_ruby_system) &&
          isIndependentDataRead(seq_req_list.front())))) {
        TaoTraceNativeAccessRegistry::noteTerminal(
            pkt->req, TaoTraceNativeTerminalReason::PrefetchSkipped);
        return RequestStatus_PrefetchSkipped;
    }
    seq_req_list.emplace_back(pkt, primary_type, secondary_type, curCycle());
    if (usesPrivateL1Service(m_ruby_system)) {
        if (pkt->cmd.isSWPrefetch()) {
            pkt->req->setExtension(std::make_shared<PrefetchMissObservation>());
        } else if (seq_req_list.size() > 1 &&
                   seq_req_list.front().pkt->cmd.isSWPrefetch() &&
                   isIndependentDataRead(seq_req_list.back()) &&
                   tailCanFollow(line_addr)) {
            auto hint = seq_req_list.front().pkt->req->
                getExtension<PrefetchMissObservation>();
            auto read = pkt->req->getExtension<DemandMissObservation>();
            if (hint && read)
                hint->join(read);
        }
    }
    if (m_dataCache_ptr && usesPrivateL1Service(m_ruby_system) &&
        isReadFillShareable(seq_req_list.back()))
        seq_req_list.back().order = SequencerRequest::Order::Shareable;
    m_outstanding_count++;
    // An alias queued behind an older request owns an admission too.
    // A locked-line rejection never reaches the request table.
    if (primary_type == RubyRequestType_STREAM_WRITE)
        pkt->req->getExtension<StreamingStore>()->acceptedBySequencer = true;
    if (auto ordered = pkt->req->getExtension<TSOOrderedStore>()) {
        fatal_if(!usesPrivateL1Service(m_ruby_system),
                 "ordered TSO stores require a supported private L1 service");
        assert(primary_type == RubyRequestType_ST);
        ordered->acceptedBySequencer = true;
        m_orderedStores.push_back(pkt->req.get());
        orderedStoreUnits += ownershipUnits(*pkt->req, *ordered);
    }

    if (seq_req_list.size() > 1) {
        if (primary_type == RubyRequestType_Locked_RMW_Write &&
            usesPrivateL1Service(m_ruby_system) &&
            m_controller->isBlocked(line_addr)) {
            // The read owns the line. Its matching write precedes any
            // waiters admitted before the locked read was granted.
            seq_req_list.splice(seq_req_list.begin(), seq_req_list,
                                std::prev(seq_req_list.end()));
            return RequestStatus_Ready;
        }
        return RequestStatus_Aliased;
    }

    m_outstandReqHist.sample(m_outstanding_count);

    return RequestStatus_Ready;
}

bool
Sequencer::hasPendingDemandRead(Addr address) const
{
    const auto it = m_RequestTable.find(makeLineAddress(address));
    return it != m_RequestTable.end() && !it->second.empty() &&
        isDemandRead(it->second.front());
}

L1DataAccessResource *
Sequencer::l1DataAccessResource()
{
    return m_dataCache_ptr ? m_dataCache_ptr->dataAccessResource() : nullptr;
}

void
Sequencer::prepareInstructionLookup(const RequestPtr &request)
{
    if (m_instructionCache_ptr) {
        auto lookup = m_instructionCache_ptr->beginInstructionLookup(
            request->getVaddr(), request->getSize());
        if (lookup)
            request->setExtension(std::move(lookup));
    }
}

bool
Sequencer::tailCanFollow(Addr address) const
{
    const auto it = m_RequestTable.find(makeLineAddress(address));
    if (it == m_RequestTable.end() || it->second.size() < 2) return false;
    auto request = it->second.begin();
    ++request;
    for (; request != it->second.end(); ++request) {
        if (request->m_type != RubyRequestType_LD &&
            request->m_type != RubyRequestType_Load_Linked)
            return false;
    }
    return true;
}

Sequencer::ReadOrder
Sequencer::readOrder(Addr line, const SequencerRequest &read) const
{
    if (!m_dataCache_ptr || !usesPrivateL1Service(m_ruby_system))
        return ReadOrder::Wait;
    const auto order = L1DataService::readOrder(m_RequestTable.at(line), read);
    if (order != ReadOrder::Disjoint)
        return order;
    if (!m_ruby_system->getProtocolInfo().isMesifThreeLevel() ||
        m_controller->isBlocked(line) ||
        m_controller->hasPendingCoherenceRequest(line) ||
        !m_controller->hasStableDataRead(line) ||
        !m_dataCache_ptr->hasReadableData(line))
        return ReadOrder::Wait;
    return ReadOrder::Disjoint;
}

bool
Sequencer::offerIndependentRead(Addr line, SequencerRequest &read)
{
    const auto order = readOrder(line, read);
    if (order == ReadOrder::Wait)
        return false;
    read.disjointLookup = order == ReadOrder::Disjoint;
    if (read.disjointLookup)
        ++orderedStoreStats.disjointReads;
    return true;
}

bool
Sequencer::deferDisjointRead(const RequestPtr &request, Addr line)
{
    if (!request->getExtension<DisjointRead>())
        return false;
    for (auto &read : m_RequestTable.at(line)) {
        if (read.pkt->req != request)
            continue;
        if (!read.disjointLookup || readOrder(line, read) != ReadOrder::Wait)
            return false;
        // Drop only this lookup. Do not acquire an FB, install data or
        // issue a second packet. A future callback revisits line order.
        read.disjointLookup = false;
        read.issuedToL1 = false;
        if (auto lookup = request->getExtension<L1IndexPreparation>())
            lookup->invalidate();
        ++orderedStoreStats.disjointFallbacks;
        return true;
    }
    panic("Disjoint read lost its Sequencer packet");
}

void
Sequencer::issueReadyLineRequests(Addr address)
{
    const auto it = m_RequestTable.find(makeLineAddress(address));
    if (it == m_RequestTable.end() || it->second.empty())
        return;
    auto &requests = it->second;
    if (m_controller->isBlocked(makeLineAddress(address)) &&
        requests.front().m_type != RubyRequestType_Locked_RMW_Write)
        return;
    const Addr line = makeLineAddress(address);
    if (!isIndependentDataRead(requests.front()) &&
        !requests.front().issuedToL1 && !m_parkedOrderedLines.count(line)) {
        issueRequest(requests.front().pkt, requests.front().m_second_type);
    }
    for (auto &request : requests) {
        if (!request.issuedToL1 && isIndependentDataRead(request) &&
            offerIndependentRead(line, request))
            issueRequest(request.pkt, request.m_second_type);
    }
}

bool
Sequencer::isOrderedStoreReady(const RequestPtr &req) const
{
    if (!req || !req->getExtension<TSOOrderedStore>())
        return true;
    if (m_orderedStores.empty() || m_orderedStores.front() != req.get())
        return false;
    // One different line can become visible per cycle. Consecutive writes
    // to the same line may share its callback and retain their byte order.
    assert(m_dataCache_ptr);
    return m_dataCache_ptr->canPublishOrderedStore(
        makeLineAddress(req->getPaddr()), uint64_t(curCycle()));
}

Cycles
Sequencer::memoryOwnershipInterval(Cycles single,
                                   Cycles combined) const
{
    // Permission probes can lead data publication by many lines. Charge
    // the current drain rate of the ordered queue, without predicting the
    // number of future writes to the particular returning line.
    if (!combined || single <= combined || m_orderedStores.empty())
        return single;
    const uint64_t stores = orderedStoreUnits;
    assert(stores >= m_orderedStores.size());
    const uint64_t overhead = uint64_t(single - combined);
    const auto work = overhead * m_orderedStores.size();
    return combined + Cycles((work + stores / 2) / stores);
}

bool
Sequencer::waitsForOrderedHead(const RequestPtr &request) const
{
    if (!request || !request->getExtension<TSOOrderedStore>() ||
        m_orderedStores.empty() || m_orderedStores.front() == request.get())
        return false;
    // The oldest unpublished store needs the same set. An unrelated set
    // can start its data service independently of the publication order.
    assert(m_dataCache_ptr);
    return m_dataCache_ptr->sameSet(
        makeLineAddress(m_orderedStores.front()->getPaddr()),
        makeLineAddress(request->getPaddr()));
}

void
Sequencer::parkOrderedRefill(Addr address)
{
    const auto line = makeLineAddress(address);
    const auto it = m_RequestTable.find(line);
    panic_if(it == m_RequestTable.end() || it->second.empty() ||
             !waitsForOrderedHead(it->second.front().pkt->req),
             "Cannot defer a local refill without a younger ordered store");
    const bool inserted = m_parkedOrderedLines.insert(line).second;
    panic_if(!inserted, "Duplicate parked ordered refill");
    ++orderedStoreStats.parkedRefills;
}

void
Sequencer::wakeParkedOrderedHead()
{
    if (m_orderedStores.empty()) {
        panic_if(!m_parkedOrderedLines.empty(),
                 "Parked ordered stores remain without a global head");
        return;
    }
    const auto *head = m_orderedStores.front();
    const Addr line = makeLineAddress(head->getPaddr());
    if (!m_parkedOrderedLines.erase(line))
        return;

    const auto it = m_RequestTable.find(line);
    panic_if(it == m_RequestTable.end() || it->second.empty() ||
                 it->second.front().pkt->req.get() != head,
             "Parked ordered head is not at the front of its line queue");
    auto &request = it->second.front();
    // Re-enter L0 instead of assuming the earlier permission still holds.
    issueRequest(request.pkt, request.m_second_type,
                 curCycle() - request.issue_time);
    ++orderedStoreStats.woken;
}

bool
Sequencer::isBlockedLine(Addr address) const
{
    return m_controller->isBlocked(makeLineAddress(address));
}

void
Sequencer::markRemoved()
{
    m_outstanding_count--;
}

void
Sequencer::storePrepareCovered(bool in_progress)
{
    if (in_progress)
        ++storePrepareStats.inProgress;
    else
        ++storePrepareStats.present;
    storePrepareComplete();
}

void
Sequencer::storePrepareComplete()
{
    assert(m_store_prepare_outstanding > 0);
    --m_store_prepare_outstanding;
    ++storePrepareStats.completed;
    trySendRetries();
    testDrainComplete();
}

void
Sequencer::recordMissLatency(SequencerRequest* srequest, bool llscSuccess,
                             const MachineType respondingMach,
                             bool isExternalHit, Cycles initialRequestTime,
                             Cycles forwardRequestTime,
                             Cycles firstResponseTime)
{
    RubyRequestType type = srequest->m_type;
    Cycles issued_time = srequest->issue_time;
    Cycles completion_time = curCycle();

    assert(curCycle() >= issued_time);
    Cycles total_lat = completion_time - issued_time;

    if ((initialRequestTime != 0) && (initialRequestTime < issued_time)) {
        // if the request was combined in the protocol with an earlier request
        // for the same address, it is possible that it will return an
        // initialRequestTime corresponding the earlier request.  Since Cycles
        // is unsigned, we can't let this request get profiled below.

        total_lat = Cycles(0);
    }

    DPRINTFR(ProtocolTrace, "%15s %3s %10s%20s %6s>%-6s %s %d cycles\n",
             curTick(), m_version, "Seq", llscSuccess ? "Done" : "SC_Failed",
             "", "", printAddress(srequest->pkt->getAddr()), total_lat);

    m_latencyHist.sample(total_lat);
    m_typeLatencyHist[type]->sample(total_lat);

    if (isExternalHit) {
        m_missLatencyHist.sample(total_lat);
        m_missTypeLatencyHist[type]->sample(total_lat);

        if (respondingMach != MachineType_NUM) {
            m_missMachLatencyHist[respondingMach]->sample(total_lat);
            m_missTypeMachLatencyHist[type][respondingMach]->sample(total_lat);

            if ((issued_time <= initialRequestTime) &&
                (initialRequestTime <= forwardRequestTime) &&
                (forwardRequestTime <= firstResponseTime) &&
                (firstResponseTime <= completion_time)) {

                m_IssueToInitialDelayHist[respondingMach]->sample(
                    initialRequestTime - issued_time);
                m_InitialToForwardDelayHist[respondingMach]->sample(
                    forwardRequestTime - initialRequestTime);
                m_ForwardToFirstResponseDelayHist[respondingMach]->sample(
                    firstResponseTime - forwardRequestTime);
                m_FirstResponseToCompletionDelayHist[respondingMach]->sample(
                    completion_time - firstResponseTime);
            } else {
                m_IncompleteTimes[respondingMach]++;
            }
        }
    } else {
        m_hitLatencyHist.sample(total_lat);
        m_hitTypeLatencyHist[type]->sample(total_lat);

        if (respondingMach != MachineType_NUM) {
            m_hitMachLatencyHist[respondingMach]->sample(total_lat);
            m_hitTypeMachLatencyHist[type][respondingMach]->sample(total_lat);
        }
    }
}

void
Sequencer::writeCallbackScFail(Addr address, DataBlock& data)
{
    llscClearMonitor(address);
    writeCallback(address, data);
}

bool
Sequencer::prefetchwHasReader(Addr line) const
{
    const auto it = m_RequestTable.find(line);
    if (it == m_RequestTable.end() || it->second.size() < 2)
        return false;
    const auto &requests = it->second;
    return requests.front().pkt->cmd == MemCmd::SoftPFExReq &&
           isColdPrefetchwReader(*std::next(requests.begin()));
}

bool
Sequencer::writeCallbackColdFill(Addr address, DataBlock &data,
                                int service_source, int l3_outcome)
{
    auto &requests = m_RequestTable.at(address);
    const auto &owner = requests.front();
    if (owner.m_type != RubyRequestType_RMW_Read ||
        owner.pkt->cmd != MemCmd::SoftPFExReq ||
        m_ruby_system->getWarmupEnabled() ||
        m_controller->isBlocked(address) ||
        m_controller->hasPendingCoherenceRequest(address)) {
        return writeCallbackData(address, data);
    }

    assert(m_dataCache_ptr && m_dataCache_ptr->dataFillPresent(address) &&
           !m_dataCache_ptr->dataFillReady(address));
    bool joined = false;
    for (auto it = std::next(requests.begin()); it != requests.end(); ++it) {
        if (!isColdPrefetchwReader(*it))
            break;
        m_dataCache_ptr->profileDemandMiss();
        m_dataCache_ptr->observeDataFillDemandRead(address);
        m_dataCache_ptr->observeSoftwarePrefetchHit(address);
        TaoTraceNativeAccessRegistry::noteFillHitBeforeReady(it->pkt->req);
        TaoTraceNativeAccessRegistry::noteHierarchy(
            it->pkt->req, 0, TaoTraceNativeCacheOutcome::MergedMiss);
        m_dataCache_ptr->registerDataFillRead(*it, true, true);
        ++dataFillServiceStats.coldPrefetchwReadJoins;
        joined = true;
    }
    if (!joined)
        return writeCallbackData(address, data);

    // Complete the hint through the usual RMW-read callback. Remove its
    // line-order entry before the fill selects the registered demand reads.
    const bool wrote_data = writeCallbackCBusy(address, data, true, -1,
        MachineType_NUM, Cycles(0), Cycles(0), Cycles(0), false, true, true);
    panic_if(wrote_data, "PREFETCHW unexpectedly wrote data");
    m_dataCache_ptr->markDataFillReady(address);
    readFillCallback(address, data, service_source, 2, l3_outcome);
    return false;
}

bool
Sequencer::writeCallbackCBusy(Addr address, DataBlock &data,
                              const bool externalHit, const int cBusy,
                              const MachineType mach,
                              const Cycles initialRequestTime,
                              const Cycles forwardRequestTime,
                              const Cycles firstResponseTime,
                              const bool noCoales,
                              const bool retiredDataWitness,
                              const bool deferReadIssue)
{
    //
    // Free the whole list as we assume we have had the exclusive access
    // to this cache line when response for the write comes back
    //
    assert(address == makeLineAddress(address));
    assert(m_RequestTable.find(address) != m_RequestTable.end());
    auto &seq_req_list = m_RequestTable[address];

    // Perform hitCallback on every cpu request made to this cache block while
    // ruby request was outstanding. Since only 1 ruby request was made,
    // profile the ruby latency once.
    bool ruby_request = true;
    bool wrote_data = false;
    const bool private_service = usesPrivateL1Service(m_ruby_system);
    const auto exclusive_callback = [](RubyRequestType type) {
        return type == RubyRequestType_FLUSH ||
               type == RubyRequestType_STREAM_WRITE;
    };
    const bool separate = exclusive_callback(seq_req_list.front().m_type);
    std::shared_ptr<retired_load::Result> retiredLeaderService;
    while (!seq_req_list.empty()) {
        SequencerRequest &seq_req = seq_req_list.front();
        if (!ruby_request && private_service &&
            (separate || exclusive_callback(seq_req.m_type) ||
             seq_req.m_type == RubyRequestType_Locked_RMW_Read)) {
            // These need their own protocol transaction, even when an
            // earlier write already acquired exclusive permission.
            issueReadyLineRequests(address);
            break;
        }
        if (!isOrderedStoreReady(seq_req.pkt->req)) {
            // An older unrelated request can have caused this line's
            // callback before a later marked store reaches the global head.
            // Keep it in the request table; the parked path reissues
            // it through L0 only once it becomes the global head.
            ++orderedStoreStats.retries;
            panic_if(m_orderedStores.empty(),
                     "Ordered store callback has no global head");
            if (m_orderedStores.front() != seq_req.pkt->req.get()) {
                const bool inserted =
                    m_parkedOrderedLines.insert(address).second;
                panic_if(!inserted, "Duplicate parked ordered line callback");
                ++orderedStoreStats.parked;
            } else {
                // A different line became visible this cycle. Retry later.
                ++orderedStoreStats.headRateRetries;
                issueRequest(seq_req.pkt, seq_req.m_second_type,
                             curCycle() - seq_req.issue_time);
            }
            break;
        }
        // Atomic Request may be executed remotly in the cache hierarchy
        bool atomic_req =
           ((seq_req.m_type == RubyRequestType_ATOMIC_RETURN) ||
            (seq_req.m_type == RubyRequestType_ATOMIC_NO_RETURN));

        if (!ruby_request && usesPrivateL1Service(m_ruby_system) &&
            (isIndependentDataRead(seq_req) || isUnlockedRmwRead(seq_req) ||
             (m_instructionCache_ptr && seq_req.m_type == RubyRequestType_IFETCH))) {
            // The older write has updated this DataBlock.  Let subsequent
            // reads and unlocked RMW reads go through L1 instead of completing
            // them from this write callback without a request-local lookup.
            if (!deferReadIssue)
                issueReadyLineRequests(address);
            break;
        }

        if ((noCoales || atomic_req) && !ruby_request) {
            // Do not process follow-up requests
            // (e.g. if full line no present)
            // Reissue to the cache hierarchy
            issueRequest(seq_req.pkt, seq_req.m_second_type);
            break;
        }

        if (ruby_request) {
            assert(seq_req.m_type != RubyRequestType_LD);
            assert(seq_req.m_type != RubyRequestType_Load_Linked);
            assert(seq_req.m_type != RubyRequestType_IFETCH);
            assert(seq_req.m_type != RubyRequestType_ATOMIC_RETURN);
            assert(seq_req.m_type != RubyRequestType_ATOMIC_NO_RETURN);
            retiredLeaderService=TaoTraceNativeAccessRegistry::retiredBorrowService(
                perf_cache_native::observer().attemptForPacket(
                    uint64_t(reinterpret_cast<uintptr_t>(seq_req.pkt))));
        } else {
            TaoTraceNativeAccessRegistry::retiredRebindPrepareFollower(
                seq_req.pkt->req,retiredLeaderService,retiredDataWitness);
        }

        // handle write request
        if ((seq_req.m_type != RubyRequestType_LD) &&
            (seq_req.m_type != RubyRequestType_Load_Linked) &&
            (seq_req.m_type != RubyRequestType_IFETCH)) {
            if (auto group = seq_req.pkt->req->getExtension<TSOOrderedStore>()) {
                panic_if(!isOrderedStoreReady(seq_req.pkt->req),
                         "Ruby TSO store became visible out of order");
                m_dataCache_ptr->notePublishedOrderedStore(
                    makeLineAddress(seq_req.pkt->req->getPaddr()),
                    uint64_t(curCycle()));
                const auto units = ownershipUnits(*seq_req.pkt->req, *group);
                assert(orderedStoreUnits >= units);
                orderedStoreUnits -= units;
                m_orderedStores.pop_front();
            }
            // LL/SC support (tested with ARMv8)
            bool success = true;

            if (seq_req.m_type != RubyRequestType_Store_Conditional) {
                // Regular stores to addresses being monitored
                // will fail (remove) the monitor entry.
                llscClearMonitor(address);
            } else {
                // Store conditionals must first check the monitor
                // if they will succeed or not
                success = llscStoreConditional(address);
                seq_req.pkt->req->setExtraData(success ? 1 : 0);
            }

            // Handle SLICC block_on behavior for Locked_RMW accesses. NOTE: the
            // address variable here is assumed to be a line address, so when
            // blocking buffers, must check line addresses.
            if (seq_req.m_type == RubyRequestType_Locked_RMW_Read) {
                // blockOnQueue blocks all first-level cache controller queues
                // waiting on memory accesses for the specified address that go
                // to the specified queue. In this case, a Locked_RMW_Write must
                // go to the mandatory_q before unblocking the first-level
                // controller. This will block standard loads, stores, ifetches,
                // etc.
                m_controller->blockOnQueue(address, m_mandatory_q_ptr);
                if (private_service) {
                    if (!seq_req.lockLookup)
                        m_dataCache_ptr->lockedTransition(true);
                    ++reservedLockedWrites;
                }
            } else if (seq_req.m_type == RubyRequestType_Locked_RMW_Write) {
                m_controller->unblock(address);
                if (private_service)
                    m_dataCache_ptr->lockedTransition(false);
            }

            if (ruby_request) {
                // MESIF routes exclusive reads through ST. Only the owner
                // sees this lookup. hitStore uses an installed copy,
                // storeReadyFill a ready fill, completeColdStore a fill
                // before markDataFillReady, and completeUpgrade a shared
                // copy with no data fill. Never borrow a leader's result.
                using Outcome = TaoTraceNativeCacheOutcome;
                if (isDemandRead(seq_req) &&
                    m_ruby_system->getProtocolInfo().isMesifThreeLevel()) {
                    auto outcome = Outcome::Hit;
                    if (externalHit) {
                        if (m_dataCache_ptr->dataFillReady(address))
                            outcome = Outcome::MergedMiss;
                        else if (m_dataCache_ptr->dataFillPresent(address))
                            outcome = Outcome::TagMiss;
                        else
                            outcome = Outcome::PermissionUpgrade;
                    }
                    TaoTraceNativeAccessRegistry::noteHierarchy(
                        seq_req.pkt->req, 0, outcome);
                } else if (private_service && !externalHit &&
                           seq_req.m_type == RubyRequestType_Locked_RMW_Read) {
                    TaoTraceNativeAccessRegistry::noteHierarchy(
                        seq_req.pkt->req, 0, Outcome::Hit);
                }
                recordMissLatency(&seq_req, success, mach, externalHit,
                                  initialRequestTime, forwardRequestTime,
                                  firstResponseTime);
            }

            markRemoved();
            hitCallback(&seq_req, data, success, mach, externalHit, cBusy,
                        initialRequestTime, forwardRequestTime,
                        firstResponseTime, !ruby_request);
            wrote_data |= seq_req.publishedWrite;
            ruby_request = false;
        } else {
            // handle read request
            assert(!ruby_request);
            markRemoved();
            hitCallback(&seq_req, data, true, mach, externalHit, cBusy,
                        initialRequestTime, forwardRequestTime,
                        firstResponseTime, !ruby_request);
        }
        const bool locked_read =
            seq_req.m_type == RubyRequestType_Locked_RMW_Read;
        seq_req_list.pop_front();
        if (locked_read && private_service)
            break;
    }

    // free all outstanding requests corresponding to this address
    if (seq_req_list.empty()) {
        m_RequestTable.erase(address);
    }
    wakeParkedOrderedHead();
    // The first request may have been deferred to preserve TSO order. In
    // that case no data was written, so the controller must not mark a
    // clean line dirty or refresh replacement state for this action.
    if (ruby_request)
        ++orderedStoreStats.deferredNoWriteCallbacks;
    return private_service ? wrote_data : !ruby_request;
}

bool
Sequencer::processReadCallback(SequencerRequest &seq_req,
                               DataBlock& data,
                               const bool ruby_request,
                               bool externalHit,
                               const MachineType mach,
                               Cycles initialRequestTime,
                               Cycles forwardRequestTime,
                               Cycles firstResponseTime)
{
    if (ruby_request) {
        assert((seq_req.m_type == RubyRequestType_LD) ||
               (seq_req.m_type == RubyRequestType_Load_Linked) ||
               (seq_req.m_type == RubyRequestType_IFETCH));
    }
    if ((seq_req.m_type != RubyRequestType_LD) &&
        (seq_req.m_type != RubyRequestType_Load_Linked) &&
        (seq_req.m_type != RubyRequestType_IFETCH) &&
        (seq_req.m_type != RubyRequestType_REPLACEMENT)) {
        // Write request: reissue request to the cache hierarchy
        issueRequest(seq_req.pkt, seq_req.m_second_type);
        return true;
    }
    return false;

}

void
Sequencer::stashCallback(Addr address)
{
    // Ensure the address is line-aligned
    assert(address == makeLineAddress(address));
    // Ensure the address exists in the request table
    assert(m_RequestTable.find(address) != m_RequestTable.end());

    auto &seq_req_list = m_RequestTable[address];

    // Process all requests for this address
    bool ruby_request = true;
    while (!seq_req_list.empty()) {
        SequencerRequest &seq_req = seq_req_list.front();

        if (ruby_request) {
            // Record latency for the first request
            recordMissLatency(&seq_req, true, MachineType_NUM, false,
                              Cycles(0), Cycles(0), Cycles(0));
        }

        // Mark the request as removed
        markRemoved();

        // Create a dummy data block for hitCallback
        DataBlock dummy_data;

        // Call hitCallback to complete the request
        hitCallback(&seq_req, dummy_data, true, MachineType_NUM, false, -1,
                    Cycles(0), Cycles(0), Cycles(0), false);

        // Remove the request from the list
        seq_req_list.pop_front();

        // Only process the first request as ruby_request
        ruby_request = false;
    }

    // Remove the address from the request table
    m_RequestTable.erase(address);
}

void
Sequencer::readCallbackCBusy(Addr address, DataBlock &data, bool externalHit,
                             const int cBusy, const MachineType mach,
                             Cycles initialRequestTime,
                             Cycles forwardRequestTime,
                             Cycles firstResponseTime, const bool code_stale)
{
    //
    // Free up read requests until we hit the first Write request
    // or end of the corresponding list.
    //
    assert(address == makeLineAddress(address));
    assert(m_RequestTable.find(address) != m_RequestTable.end());
    auto &seq_req_list = m_RequestTable[address];

    // Perform hitCallback on every cpu request made to this cache block while
    // ruby request was outstanding. Since only 1 ruby request was made,
    // profile the ruby latency once.
    bool ruby_request = true;
    while (!seq_req_list.empty()) {
        SequencerRequest &seq_req = seq_req_list.front();
        if (!ruby_request && usesPrivateL1Service(m_ruby_system) &&
            (isIndependentDataRead(seq_req) ||
             (m_instructionCache_ptr && seq_req.m_type == RubyRequestType_IFETCH))) {
            // An earlier instruction fetch or other serial request cannot
            // satisfy this demand read without its own L1 observation.
            issueReadyLineRequests(address);
            break;
        }
        if (code_stale && seq_req.m_type == RubyRequestType_IFETCH) {
            auto validity = std::make_shared<InstructionCodeValidity>();
            validity->stale = true;
            seq_req.pkt->req->setExtension(validity);
        } else if (code_stale && seq_req.pkt && seq_req.pkt->req) {
            // Observer-only: a data read completed with Data_Stale service
            // (the line was invalidated while its fill was in flight), so the
            // delivered data is not cached. Mark every coalesced consumer;
            // retired membership fails each one closed rather than counting
            // a measured miss. Never feeds back into the protocol.
            TaoTraceNativeAccessRegistry::noteStaleServiced(seq_req.pkt->req);
        }
        if (processReadCallback(seq_req, data, ruby_request, externalHit, mach,
                                initialRequestTime, forwardRequestTime,
                                firstResponseTime)) {
            break;
        }
        if (ruby_request) {
            recordMissLatency(&seq_req, true, mach, externalHit,
                              initialRequestTime, forwardRequestTime,
                              firstResponseTime);
        }
        markRemoved();
        hitCallback(&seq_req, data, true, mach, externalHit, cBusy,
                    initialRequestTime, forwardRequestTime, firstResponseTime,
                    !ruby_request);
        ruby_request = false;
        seq_req_list.pop_front();
    }

    // free all outstanding requests corresponding to this address
    if (seq_req_list.empty()) {
        m_RequestTable.erase(address);
    }
}

void
Sequencer::notePendingRead(const RequestPtr &request)
{
    if (request)
        TaoTraceNativeAccessRegistry::noteFillHitBeforeReady(request);
}

void
Sequencer::registerReadFill(const RequestPtr &request, bool follower,
                            bool has_service_source)
{
    if (!request)
        return;
    const auto it = m_RequestTable.find(makeLineAddress(request->getPaddr()));
    if (it == m_RequestTable.end())
        return;
    for (auto &entry : it->second) {
        if (entry.pkt->req == request &&
            (entry.m_type == RubyRequestType_LD ||
             entry.m_type == RubyRequestType_Load_Linked)) {
            panic_if(!m_dataCache_ptr, "Data fill registration requires an L1 data cache");
            const Addr line = makeLineAddress(request->getPaddr());
            if (follower && !request->isPrefetch() && !request->isPTWalk() &&
                !entry.pkt->cmd.isSWPrefetch() &&
                m_dataCache_ptr->dataFillPresent(line) &&
                !m_dataCache_ptr->dataFillReady(line)) {
                TaoTraceNativeAccessRegistry::noteFillHitBeforeReady(request);
            }
            m_dataCache_ptr->registerDataFillRead(entry, follower,
                                                 has_service_source);
            return;
        }
    }
}

bool
Sequencer::hasCurrentSpeculativeLookup(const RequestPtr &request, Addr address)
{
    if (!request || !request->hasPaddr() ||
        makeLineAddress(request->getPaddr()) != makeLineAddress(address) ||
        (m_controller && m_controller->hasPendingCoherenceRequest(
            makeLineAddress(address))))
        return false;
    const auto lookup = request->getExtension<L1IndexPreparation>();
    auto *cache = request->isInstFetch() ? m_instructionCache_ptr : m_dataCache_ptr;
    return lookup && cache && cache->isSpeculativeLookupCurrent(*lookup, address);
}

bool
Sequencer::lookupPending(const RequestPtr &request, Addr address)
{
    if (!request || !request->hasPaddr() ||
        makeLineAddress(request->getPaddr()) != makeLineAddress(address))
        return false;
    if (m_controller && m_controller->hasPendingCoherenceRequest(
            makeLineAddress(address)))
        return true;
    const auto lookup = request->getExtension<L1IndexPreparation>();
    auto *cache = request->isInstFetch() ? m_instructionCache_ptr : m_dataCache_ptr;
    return lookup && cache && cache->isSpeculativeLookupValid(*lookup, address) &&
        lookup->readyTick > curTick();
}

bool
Sequencer::beginPhysicalLookup(const RequestPtr &request, Addr address)
{
    panic_if(!request || !request->hasPaddr(),
             "Physical L1 lookup requires a translated request");
    auto *cache = request->isInstFetch() ? m_instructionCache_ptr : m_dataCache_ptr;
    panic_if(!cache || !cache->speculativeL1LookupEnabled(),
             "Private L1 lookup service is not enabled");
    if (makeLineAddress(request->getPaddr()) != makeLineAddress(address) ||
        (m_controller && m_controller->hasPendingCoherenceRequest(
            makeLineAddress(address))))
        return false;
    const auto previous = request->getExtension<L1IndexPreparation>();
    const unsigned bytes = previous && previous->accessBytes ?
        previous->accessBytes : request->getSize();
    const bool instruction = request->hasInstSeqNum();
    const uint64_t operation = instruction ? request->getReqInstSeqNum() :
        uint64_t(reinterpret_cast<uintptr_t>(request.get()));
    auto lookup = request->isInstFetch() ?
        cache->beginInstructionLookup(address, request->getSize()) :
        cache->beginDataLookup(address, bytes, request->getSize(),
                               operation, instruction);
    if (request->isPTWalk()) {
        if (!lookup) {
            ++dataFillServiceStats.walkLookupDenied;
        } else if (const auto obs =
                       request->getExtension<TaoTraceRubyResponseExtension>();
                   obs && obs->hasAdmissionTick) {
            ++dataFillServiceStats.walkLookupGrants;
            dataFillServiceStats.walkLookupCycles +=
                uint64_t(ticksToCycles(curTick() - obs->lastAdmissionTick));
        }
    }
    if (!lookup) return false;
    lookup->accessBytes = bytes;
    // This is a real physical lookup, not the legacy index-only shortcut.
    lookup->consumed = true;
    request->setExtension(std::move(lookup));
    return true;
}

void
Sequencer::readRequestCallback(Addr address, DataBlock &data,
                               const RequestPtr &request)
{
    const auto table = m_RequestTable.find(makeLineAddress(address));
    panic_if(table == m_RequestTable.end(),
             "L1 hit has no matching Sequencer line request");
    auto &requests = table->second;
    auto entry = std::find_if(requests.begin(), requests.end(),
        [&request](const auto &item) { return item.pkt->req == request; });
    panic_if(entry == requests.end(), "L1 hit has no matching request");
    const Addr line = makeLineAddress(address);
    const auto order = readOrder(line, *entry);
    panic_if(order == ReadOrder::Wait ||
             (order == ReadOrder::Disjoint && !entry->disjointLookup),
             "L1 hit crossed an older same-line ordering barrier");
    if (order == ReadOrder::Disjoint)
        ++orderedStoreStats.disjointHits;
    panic_if(entry->registered(),
             "Request already registered for a data fill hit in L1");
    if (m_dataCache_ptr)
        m_dataCache_ptr->recordL1DataHitRead();
    if (auto ext = request->getExtension<TaoTraceRubyResponseExtension>())
        ext->dataReadyTick = curTick();
    recordMissLatency(&*entry, true, MachineType_NUM, false,
                      Cycles(0), Cycles(0), Cycles(0));
    markRemoved();
    hitCallback(&*entry, data, true, MachineType_NUM, false, -1,
                Cycles(0), Cycles(0), Cycles(0), false);
    requests.erase(entry);
    if (requests.empty())
        // hitCallback can synchronously retry another port and rehash the
        // table. References to its elements survive rehash; iterators do not.
        m_RequestTable.erase(makeLineAddress(address));
    else
        issueReadyLineRequests(address);
}

void
Sequencer::completeDataFillRead(SequencerRequest &request, DataBlock &data)
{
    if (m_dataCache_ptr)
        m_dataCache_ptr->recordL1DataFillRead();
    recordMissLatency(&request, true, MachineType_NUM, true,
                      Cycles(0), Cycles(0), Cycles(0));
    markRemoved();
    hitCallback(&request, data, true, MachineType_NUM, true, -1,
                Cycles(0), Cycles(0), Cycles(0), false);
}

void
Sequencer::supplyDataFillRead(SequencerRequest &request, DataBlock &data)
{
    if (!isIndependentDataRead(request) || !m_dataCache_ptr ||
        !m_dataCache_ptr->hasDataFillResponseLimit()) {
        completeDataFillRead(request, data);
        return;
    }
    if (!m_dataCache_ptr->hasPendingDataFillResponses() &&
        m_dataCache_ptr->tryDataFillResponse(uint64_t(curCycle()))) {
        ++dataFillServiceStats.delivered;
        completeDataFillRead(request, data);
        return;
    }
    // Snapshot the supplied bytes before a younger same-line store can
    // modify the cache. The original packet still owns its LSQ lifetime.
    m_dataCache_ptr->enqueueDataFillResponse(request, data);
    ++dataFillServiceStats.queued;
    scheduleQueuedFills();
}

void
Sequencer::scheduleQueuedFills()
{
    if (!fillEvent.scheduled())
        schedule(fillEvent, clockEdge(Cycles(1)));
}

void
Sequencer::serviceQueuedFills()
{
    const uint64_t cycle = uint64_t(curCycle());
    while (m_dataCache_ptr->hasPendingDataFillResponses()) {
        auto pending = m_dataCache_ptr->dequeueDataFillResponse(cycle);
        if (!pending) {
            ++dataFillServiceStats.blockedCycles;
            scheduleQueuedFills();
            return;
        }
        ++dataFillServiceStats.delivered;
        completeDataFillRead(pending->request, pending->data);
    }
}

void
Sequencer::readFillCallback(Addr address, DataBlock &data, int service_source,
                            int l2_outcome, int l3_outcome, bool stale,
                            bool clean_owner_hit)
{
    const auto table = m_RequestTable.find(makeLineAddress(address));
    panic_if(table == m_RequestTable.end(),
             "L1 fill has no matching Sequencer line request");
    auto &requests = table->second;
    // Only requests actually observed by L1 can consume this fill.  A later
    // queued request will make its own lookup once the cache state permits.
    // The mandatory queue need not preserve same-cycle arrival order, so the
    // fill's initiating read need not be the first request in the line list.
    // Never traverse an older write/atomic or other ordering barrier.
    panic_if(!m_dataCache_ptr, "Data fill response requires an L1 data cache");
    auto remaining = m_dataCache_ptr->selectDataFillReads(requests);
    panic_if(!remaining, "L1 fill has no registered request");
    auto entry = requests.begin();
    while (remaining) {
        panic_if(entry == requests.end(), "Selected fill request disappeared");
        if (!entry->selected()) {
            ++entry;
            continue;
        }
        const bool follower = entry->fill == SequencerRequest::Fill::Follower;
        entry->fill = SequencerRequest::Fill::None;
        if (stale)
            TaoTraceNativeAccessRegistry::noteStaleServiced(entry->pkt->req);
        if (entry->hasServiceSource)
            TaoTraceNativeAccessRegistry::noteServiceSource(
                entry->pkt->req, service_source, l2_outcome, l3_outcome,
                follower, clean_owner_hit);
        supplyDataFillRead(*entry, data);
        entry = requests.erase(entry);
        --remaining;
    }
    if (requests.empty())
        m_RequestTable.erase(makeLineAddress(address));
    else
        issueReadyLineRequests(address);
}

void
Sequencer::retryInvalidatedFill(Addr address)
{
    const Addr line = makeLineAddress(address);
    const auto table = m_RequestTable.find(line);
    panic_if(table == m_RequestTable.end() || !m_dataCache_ptr,
             "Invalidated L1 fill has no retained line request");
    const auto discardLookup = [](SequencerRequest &request) {
        request.issuedToL1 = false;
        if (auto ext = request.pkt->req->getExtension<
                TaoTraceRubyResponseExtension>()) {
            ext->beginLookup();
        }
    };
    // An instruction miss and an exclusive L2 store refill both retain
    // the ordered packet without registering it as an L1D fill reader.
    if (!table->second.empty() &&
        (table->second.front().m_type == RubyRequestType_IFETCH ||
         table->second.front().m_second_type == RubyRequestType_ST)) {
        discardLookup(table->second.front());
        issueReadyLineRequests(line);
        return;
    }
    for (auto &request : table->second) {
        if (!request.registered())
            continue;
        // Keep the original packet and its line-order entry. Only its
        // participation in the invalidated fill and its lookup are stale.
        m_dataCache_ptr->cancelDataFillRead(request);
        discardLookup(request);
        if (auto lookup = request.pkt->req->getExtension<L1IndexPreparation>()) {
            lookup->invalidate();
        }
    }
    // The caller has released the old protocol/fill responsibility. The
    // mandatory queue retains the reissued packets until a later edge.
    issueReadyLineRequests(line);
}

void
Sequencer::atomicCallbackCBusy(Addr address, DataBlock &data,
                               const bool externalHit, const int cBusy,
                               const MachineType mach,
                               const Cycles initialRequestTime,
                               const Cycles forwardRequestTime,
                               const Cycles firstResponseTime)
{
    //
    // Free the first request (an atomic operation) from the list.
    // Then issue the next request to ruby system as we cannot
    // assume the cache line is present in the cache
    // (the opperation could be performed remotly)
    //
    assert(address == makeLineAddress(address));
    assert(m_RequestTable.find(address) != m_RequestTable.end());
    auto &seq_req_list = m_RequestTable[address];

    // Perform hitCallback only on the first cpu request that
    // issued the ruby request
    bool ruby_request = true;
    while (!seq_req_list.empty()) {
        SequencerRequest &seq_req = seq_req_list.front();

        if (ruby_request) {
            // Check that the request was an atomic memory operation
            // and record the latency
            assert((seq_req.m_type == RubyRequestType_ATOMIC_RETURN) ||
                   (seq_req.m_type == RubyRequestType_ATOMIC_NO_RETURN));
            recordMissLatency(&seq_req, true, mach, externalHit,
                              initialRequestTime, forwardRequestTime,
                              firstResponseTime);
        } else {
            // Read, Write or Atomic request:
            // reissue request to the cache hierarchy
            // (we don't know if op was performed remotly)
            issueRequest(seq_req.pkt, seq_req.m_second_type);
            break;
        }

        // Atomics clean the monitor entry
        llscClearMonitor(address);

        markRemoved();
        ruby_request = false;
        hitCallback(&seq_req, data, true, mach, externalHit, cBusy,
                    initialRequestTime, forwardRequestTime, firstResponseTime,
                    false);
        seq_req_list.pop_front();
    }

    // free all outstanding requests corresponding to this address
    if (seq_req_list.empty()) {
        m_RequestTable.erase(address);
    }
}

void
Sequencer::hitCallback(SequencerRequest *srequest, DataBlock &data,
                       bool llscSuccess, const MachineType mach,
                       const bool externalHit, const int cBusy,
                       const Cycles initialRequestTime,
                       const Cycles forwardRequestTime,
                       const Cycles firstResponseTime,
                       const bool was_coalesced)
{
    warn_once("Replacement policy updates recently became the responsibility "
              "of SLICC state machines. Make sure to setMRU() near callbacks "
              "in .sm files!");

    PacketPtr pkt = srequest->pkt;
    // A request answered by a non-fill path must not leave an observed
    // participant behind, even if a snoop or special operation diverted it.
    if (srequest->registered())
        m_dataCache_ptr->cancelDataFillRead(*srequest);
    srequest->order = SequencerRequest::Order::Supplied;
    if (pkt->req) {
        // Preserve the exact completion attempt before the native observer
        // releases its packet mapping. Missing/ambiguous IDs stay unknown.
        const auto packet_id = uint64_t(reinterpret_cast<uintptr_t>(pkt));
        TaoTraceNativeAccessRegistry::noteHierarchyCompletion(
            pkt->req, perf_cache_native::observer().attemptForPacket(packet_id),
            was_coalesced, !externalHit);
        if (was_coalesced && srequest->admissionFillNotReady)
            TaoTraceNativeAccessRegistry::noteFillHitBeforeReady(pkt->req);
        if (was_coalesced && srequest->admissionDataSource)
            TaoTraceNativeAccessRegistry::noteHierarchy(
                pkt->req, 0, srequest->admissionDataSource == 2 ?
                    TaoTraceNativeCacheOutcome::MergedMiss :
                    TaoTraceNativeCacheOutcome::Hit);
        else if (was_coalesced)
            TaoTraceNativeAccessRegistry::noteSequencerShared(pkt->req);
        // In this Sequencer API externalHit=true denotes a controller miss;
        // preserve the protocol-native spelling in the sideband so the event
        // dictionary, not this observer, decides its eventual PMU mapping.
        TaoTraceNativeAccessRegistry::noteResponse(
            pkt->req, externalHit, was_coalesced,
            mach == MachineType_NUM ? -1 : int(mach));
        if (m_ruby_system->getProtocolInfo().isMesifThreeLevel())
            recordReadService(*srequest);
    }
    if (was_coalesced)
        perf_cache_native::observer().merged(m_version,uint64_t(curTick()));
    perf_cache_native::observer().finish(uint64_t(reinterpret_cast<uintptr_t>(pkt)));
    Addr request_address(pkt->getAddr());
    RubyRequestType type = srequest->m_type;

    if (was_coalesced) {
        // Notify the controller about a coalesced request so it can properly
        // account for it in its hit/miss stats and/or train prefetchers
        // (this is protocol-dependent)
        m_controller->notifyCoalesced(request_address, type, pkt->req,
                                      data, externalHit);
    }

    // Load-linked handling
    if (type == RubyRequestType_Load_Linked) {
        Addr line_addr = makeLineAddress(request_address);
        llscLoadLinked(line_addr);
    }

    DPRINTF(RubyHitMiss, "Cache %s at %#x\n",
                         externalHit ? "miss" : "hit",
                         printAddress(request_address));

    // update the data unless it is a non-data-carrying flush
    bool published_write = false;
    if (m_ruby_system->getWarmupEnabled()) {
        data.setData(pkt);
        srequest->publishedWrite = true;
    } else if (pkt->req->getExtension<StreamingStore>()) {
        // Already applied at the home. Never overwrite an L1 line here.
        srequest->publishedWrite = true;
    } else if (!pkt->isFlush() && !pkt->isCleanInvalidateRequest()) {
        if ((type == RubyRequestType_LD) || (type == RubyRequestType_IFETCH) ||
            (type == RubyRequestType_RMW_Read) ||
            (type == RubyRequestType_Locked_RMW_Read) ||
            (type == RubyRequestType_Load_Linked) ||
            (type == RubyRequestType_ATOMIC_RETURN)) {

            // For software prefetches, since we've already sent an early
            // response back to the core, we can just ignore this
            if (pkt->cmd.isSWPrefetch()) {
                delete pkt->popSenderState();
                delete pkt;
                // markRemoved has released an ingress slot. The early core
                // response bypasses ruby_hit_callback, which normally wakes
                // ports waiting to retry after a full request table.
                trySendRetries();
                testDrainComplete();
                return;
            }

            pkt->setData(
                data.getData(getOffset(request_address), pkt->getSize()));

           if (type == RubyRequestType_ATOMIC_RETURN) {
               DPRINTF(RubySequencer, "ATOMIC RETURN data %s\n", data);
           } else {
               DPRINTF(RubySequencer, "read data %s\n", data);
           }
        } else if (pkt->req->isSwap()) {
            assert(!pkt->isMaskedWrite());
            std::vector<uint8_t> overwrite_val(pkt->getSize());
            pkt->writeData(&overwrite_val[0]);
            pkt->setData(
                data.getData(getOffset(request_address), pkt->getSize()));
            bool exchange = true;
            if (pkt->req->isCondSwap()) {
                const uint64_t expected = pkt->req->getExtraData();
                const auto *old = pkt->getConstPtr<uint8_t>();
                if (pkt->getSize() == sizeof(uint32_t)) {
                    const uint32_t low = expected;
                    exchange = std::memcmp(old, &low, sizeof(low)) == 0;
                } else if (pkt->getSize() == sizeof(expected)) {
                    exchange = std::memcmp(old, &expected, sizeof(expected)) == 0;
                } else {
                    panic("Unsupported conditional swap size %u",
                          pkt->getSize());
                }
            }
            if (exchange) {
                data.setData(overwrite_val.data(), getOffset(request_address),
                             pkt->getSize());
                published_write = true;
            }
            DPRINTF(RubySequencer, "swap data %s\n", data);
        } else if (pkt->isAtomicOp()) {
            // Set the data in the packet to the old value in the cache
            pkt->setData(
                data.getData(getOffset(request_address), pkt->getSize()));
            DPRINTF(RubySequencer, "AMO original data %s\n", data);
            // execute AMO operation
            (*(pkt->getAtomicOp()))(
                data.getDataMod(getOffset(request_address)));
            published_write = true;
            DPRINTF(RubySequencer, "AMO new data %s\n", data);
        } else if (!pkt->isStashOnce() &&
                   (type != RubyRequestType_Store_Conditional ||
                    llscSuccess)) {
            // Types of stores set the actual data here, apart from
            // failed Store Conditional requests
            data.setData(pkt);
            const auto &mask = pkt->req->getByteEnable();
            published_write = !pkt->isMaskedWrite() ||
                std::find(mask.begin(), mask.end(), true) != mask.end();
            DPRINTF(RubySequencer, "set data %s\n", data);
        }
    }
    srequest->publishedWrite |= published_write;
    if (published_write && m_dataCache_ptr) {
        if (auto ordered = pkt->req->getExtension<TSOOrderedStore>()) {
            const auto &mask = pkt->req->getByteEnable();
            const unsigned enabled = mask.empty() ? pkt->getSize() :
                std::count(mask.begin(), mask.end(), true);
            m_dataCache_ptr->recordL1OrderedStore(ordered->logicalStores, enabled);
        }
    }
    if (published_write)
        system->capacityReadObservations.notifyWrite(
            makeLineAddress(request_address), pkt->req);

    // If using the RubyTester, update the RubyTester sender state's
    // subBlock with the recieved data.  The tester will later access
    // this state.
    if (m_usingRubyTester && pkt->needsResponse()) {
        DPRINTF(RubySequencer, "hitCallback %s 0x%x using RubyTester\n",
                pkt->cmdString(), pkt->getAddr());
        RubyTester::SenderState* testerSenderState =
            pkt->findNextSenderState<RubyTester::SenderState>();
        assert(testerSenderState);
        testerSenderState->subBlock.mergeFrom(data);
    }

    if (m_ruby_system->getWarmupEnabled()) {
        assert(pkt->req);
        delete pkt;
        m_ruby_system->m_cache_recorder->enqueueNextFetchRequest();
    } else if (m_ruby_system->getCooldownEnabled()) {
        delete pkt;
        m_ruby_system->m_cache_recorder->enqueueNextFlushRequest();
    } else {
        pkt->completerBusy = cBusy;
        ruby_hit_callback(pkt);
    }

    testDrainComplete();
    trySendRetries();
}

void
Sequencer::unaddressedCallback(Addr unaddressedReqId,
                               RubyRequestType reqType,
                               const MachineType mach,
                               const Cycles initialRequestTime,
                               const Cycles forwardRequestTime,
                               const Cycles firstResponseTime)
{
    DPRINTF(RubySequencer, "unaddressedCallback ID:%08x type:%d\n",
            unaddressedReqId, reqType);

    switch (reqType) {
      case RubyRequestType_TLBI_EXT_SYNC:
      {
        // This should trigger the CPU to wait for stale translations
        // and send an EXT_SYNC_COMP once complete.

        // Don't look for the ID in our requestTable.
        // It won't be there because we didn't request this Sync
        ruby_stale_translation_callback(unaddressedReqId);
        break;
      }
      case RubyRequestType_TLBI:
      case RubyRequestType_TLBI_SYNC:
      {
        // These signal that a TLBI operation that this core initiated
        // of the respective type (TLBI or Sync) has finished.

        assert(m_UnaddressedRequestTable.find(unaddressedReqId)
               != m_UnaddressedRequestTable.end());

        {
            SequencerRequest &seq_req =
                m_UnaddressedRequestTable.at(unaddressedReqId);
            assert(seq_req.m_type == reqType);

            PacketPtr pkt = seq_req.pkt;

            ruby_unaddressed_callback(pkt);
            testDrainComplete();
        }

        m_UnaddressedRequestTable.erase(unaddressedReqId);
        break;
      }
      default:
        panic("Unexpected TLBI RubyRequestType");
    }
}

void
Sequencer::completeHitCallback(std::vector<PacketPtr> & mylist)
{
    for (auto& pkt : mylist) {
        // When Ruby is in warmup or cooldown phase, the requests come
        // from the cache recorder. They do not track which port to use
        // and do not need to send the response back
        if (!m_ruby_system->getWarmupEnabled()
                && !m_ruby_system->getCooldownEnabled()) {
            RubyPort::SenderState *ss =
                safe_cast<RubyPort::SenderState *>(pkt->senderState);
            MemResponsePort *port = ss->port;
            assert(port != NULL);

            pkt->senderState = ss->predecessor;

            if (pkt->cmd != MemCmd::WriteReq) {
                // for WriteReq, we keep the original senderState until
                // writeCompleteCallback
                delete ss;
            }

            port->hitCallback(pkt);
            trySendRetries();
        }
    }

    RubySystem *rs = m_ruby_system;
    if (m_ruby_system->getWarmupEnabled()) {
        rs->m_cache_recorder->enqueueNextFetchRequest();
    } else if (m_ruby_system->getCooldownEnabled()) {
        rs->m_cache_recorder->enqueueNextFlushRequest();
    } else {
        testDrainComplete();
    }
}

void
Sequencer::invL1Callback()
{
    // Since L1 invalidate is currently done with paddr = 0
    assert(m_cache_inv_pkt && m_num_pending_invs > 0);

    m_num_pending_invs--;

    if (m_num_pending_invs == 0) {
        std::vector<PacketPtr> pkt_list { m_cache_inv_pkt };
        m_cache_inv_pkt = nullptr;
        completeHitCallback(pkt_list);
    }
}

void
Sequencer::invL1()
{
    int size = m_dataCache_ptr->getNumBlocks();
    DPRINTF(RubySequencer,
            "There are %d Invalidations outstanding before Cache Walk\n",
            m_num_pending_invs);
    // Walk the cache
    for (int i = 0; i < size; i++) {
        Addr addr = m_dataCache_ptr->getAddressAtIdx(i);
        // Evict Read-only data
        RubyRequestType request_type = RubyRequestType_REPLACEMENT;
        std::shared_ptr<RubyRequest> msg = std::make_shared<RubyRequest>(
            clockEdge(), m_ruby_system->getBlockSizeBytes(), m_ruby_system,
            addr, 0, 0, request_type, RubyAccessMode_Supervisor,
            nullptr);
        DPRINTF(RubySequencer, "Evicting addr 0x%x\n", addr);
        assert(m_mandatory_q_ptr != NULL);
        Tick latency = cyclesToTicks(
            m_controller->mandatoryQueueLatency(request_type));
        m_mandatory_q_ptr->enqueue(msg, clockEdge(), latency,
                                   m_ruby_system->getRandomization(),
                                   m_ruby_system->getWarmupEnabled());
        m_num_pending_invs++;
    }
    DPRINTF(RubySequencer,
            "There are %d Invalidations outstanding after Cache Walk\n",
            m_num_pending_invs);
}

bool
Sequencer::empty() const
{
    return m_RequestTable.empty() &&
           (!m_dataCache_ptr || !m_dataCache_ptr->hasPendingDataFillResponses()) &&
           m_UnaddressedRequestTable.empty() &&
           m_store_prepare_outstanding == 0 && reservedLockedWrites == 0;
}

RequestStatus
Sequencer::makeRequest(PacketPtr pkt)
{
    if (pkt->req->isStorePrepare()) {
        const auto line = makeLineAddress(pkt->getAddr());
        if (pkt->req->isReadModifyWrite() && ownershipLoss(line) == line) {
            ++storePrepareStats.deferredLocks;
            return RequestStatus_Issued;
        }
        // The packet owns no store data and may outlive a squashed store.
        // Charge the existing shared transport limit, never a hint quota.
        if (outstandingCount() >= m_max_outstanding_requests)
            return RequestStatus_BufferFull;
        ++storePrepareStats.accepted;
        ++m_store_prepare_outstanding;
        auto msg = std::make_shared<RubyRequest>(clockEdge(),
            m_ruby_system->getBlockSizeBytes(), m_ruby_system,
            pkt->getAddr(), 0, pkt->req->hasPC() ? pkt->req->getPC() : 0,
            RubyRequestType_Store_Prepare, RubyAccessMode_Supervisor,
            nullptr, PrefetchBit_No,
            pkt->req->hasContextId() ? pkt->req->contextId() : InvalidContextID,
            coreId());
        msg->m_originalRequest = pkt->req;
        msg->m_isSecure = pkt->req->isSecure();
        msg->m_accessRole = RubyAccessRole_Prepare;
        assert(m_mandatory_q_ptr != nullptr);
        const Tick latency = cyclesToTicks(
            m_controller->mandatoryQueueLatency(RubyRequestType_Store_Prepare));
        assert(latency > 0);
        m_mandatory_q_ptr->enqueue(msg, clockEdge(), latency,
            m_ruby_system->getRandomization(),
            m_ruby_system->getWarmupEnabled());
        return RequestStatus_Issued;
    }

    // A cold PREFETCHW is advisory. Once admitted it becomes an exclusive
    // ordering barrier for later loads, unlike a shareable read hint. Do
    // not let it displace demand reads competing for a full read bank.
    // Without a competing request the hint can wait for its turn.
    if (pkt->cmd.isSWPrefetch() && pkt->needsWritable() &&
        usesPrivateL1Service(m_ruby_system) && m_dataCache_ptr &&
        !m_dataCache_ptr->canAllocateDataFill(false) &&
        m_dataCache_ptr->hasDemandReadFill() &&
        !m_dataCache_ptr->isTagPresent(makeLineAddress(pkt->getAddr()))) {
        ++dataFillServiceStats.noPrefetchCredit;
        TaoTraceNativeAccessRegistry::noteTerminal(
            pkt->req, TaoTraceNativeTerminalReason::PrefetchSkipped);
        return RequestStatus_PrefetchSkipped;
    }

    // HTM abort signals must be allowed to reach the Sequencer
    // the same cycle they are issued. They cannot be retried.
    // A transport ingress limit prevents unbounded protocol request queues;
    // it counts packets, not fill entries, and is configured separately.
    const bool locked_write = pkt->req->isLockedRMW() && pkt->isWrite() &&
        usesPrivateL1Service(m_ruby_system) &&
        m_controller->isBlocked(makeLineAddress(pkt->getAddr()));
    if (outstandingCount() >= m_max_outstanding_requests &&
        !pkt->req->isHTMAbort() && !locked_write) {
        const uint64_t cycle = uint64_t(curCycle());
        ++saturationStats.bufferFullRequests;
        if (lastBufferFullCycle != cycle) {
            ++saturationStats.bufferFullCycles;
            lastBufferFullCycle = cycle;
        }
        const bool demand_data = !pkt->req->isInstFetch() &&
            !pkt->req->isPrefetch() && !pkt->cmd.isSWPrefetch() &&
            (pkt->isRead() || pkt->isWrite());
        if (demand_data) {
            ++saturationStats.demandDataFullRequests;
            if (lastDemandDataFullCycle != cycle) {
                ++saturationStats.demandDataFullCycles;
                lastDemandDataFullCycle = cycle;
            }
        }
        perf_cache_native::observer().retry(m_version,uint64_t(curTick()));
        return RequestStatus_BufferFull;
    }

    RubyRequestType primary_type = RubyRequestType_NULL;
    RubyRequestType secondary_type = RubyRequestType_NULL;

    if (pkt->isLLSC()) {
        // LL/SC instructions need to be handled carefully by the cache
        // coherence protocol to ensure they follow the proper semantics. In
        // particular, by identifying the operations as atomic, the protocol
        // should understand that migratory sharing optimizations should not
        // be performed (i.e. a load between the LL and SC should not steal
        // away exclusive permission).
        //
        // The following logic works correctly with the semantics
        // of armV8 LDEX/STEX instructions.
        const ProtocolInfo &protocol_info = m_ruby_system->getProtocolInfo();

        if (pkt->isWrite()) {
            DPRINTF(RubySequencer, "Issuing SC\n");
            primary_type = RubyRequestType_Store_Conditional;
            if (protocol_info.getUseSecondaryStoreConditional()) {
                secondary_type = RubyRequestType_Store_Conditional;
            } else {
                secondary_type = RubyRequestType_ST;
            }
        } else {
            DPRINTF(RubySequencer, "Issuing LL\n");
            assert(pkt->isRead());
            primary_type = RubyRequestType_Load_Linked;
            if (protocol_info.getUseSecondaryLoadLinked()) {
                secondary_type = RubyRequestType_Load_Linked;
            } else {
                secondary_type = RubyRequestType_LD;
            }
        }
    } else if (pkt->req->isLockedRMW()) {
        //
        // x86 locked instructions are translated to store cache coherence
        // requests because these requests should always be treated as read
        // exclusive operations and should leverage any migratory sharing
        // optimization built into the protocol.
        //
        if (pkt->isWrite()) {
            DPRINTF(RubySequencer, "Issuing Locked RMW Write\n");
            primary_type = RubyRequestType_Locked_RMW_Write;
        } else {
            DPRINTF(RubySequencer, "Issuing Locked RMW Read\n");
            assert(pkt->isRead());
            primary_type = RubyRequestType_Locked_RMW_Read;
        }
        secondary_type = RubyRequestType_ST;
    } else if (pkt->req->isTlbiCmd()) {
        primary_type = secondary_type = tlbiCmdToRubyRequestType(pkt);
        DPRINTF(RubySequencer, "Issuing TLBI\n");
    } else if (pkt->isAtomicOp() &&
               m_ruby_system->getProtocolInfo().isChi()) {
        if (pkt->req->isAtomicReturn()){
            DPRINTF(RubySequencer, "Issuing ATOMIC RETURN \n");
            primary_type = secondary_type =
                           RubyRequestType_ATOMIC_RETURN;
        } else {
            DPRINTF(RubySequencer, "Issuing ATOMIC NO RETURN\n");
            primary_type = secondary_type = RubyRequestType_ATOMIC_NO_RETURN;
        }
    } else if (pkt->req->hasNoAddr()) {
        primary_type = secondary_type = RubyRequestType_hasNoAddr;
    } else {
        //
        // To support SwapReq, we need to check isWrite() first: a SwapReq
        // should always be treated like a write, but since a SwapReq implies
        // both isWrite() and isRead() are true, check isWrite() first here.
        //
        if (pkt->isStashOnce() && !pkt->isWrite()) {
            if (pkt->isStashOnceUnique()) {
                primary_type = secondary_type = RubyRequestType_Stash_Unique;
            } else if (pkt->isStashOnceShared()) {
                primary_type = secondary_type = RubyRequestType_Stash_Shared;
            }
        } else if (pkt->req->getExtension<StreamingStore>()) {
            fatal_if(!m_ruby_system->getProtocolInfo().isMesifThreeLevel() ||
                     !pkt->isWrite() || pkt->getSize() != 64 ||
                     pkt->req->getByteEnable().size() != 64 ||
                     makeLineAddress(pkt->getAddr()) != pkt->getAddr(),
                     "Invalid streaming store");
            primary_type = secondary_type = RubyRequestType_STREAM_WRITE;
        } else if (pkt->isWrite()) {
            //
            // Note: M5 packets do not differentiate ST from RMW_Write
            //
            primary_type = secondary_type = RubyRequestType_ST;
        } else if (pkt->cmd.isSWPrefetch() && pkt->needsWritable()) {
            // An exclusive software hint carries no store data. Keep its
            // read-style completion, but acquire permission through GetX.
            primary_type = RubyRequestType_RMW_Read;
            secondary_type = RubyRequestType_ST;
        } else if (pkt->isRead()) {
            // hardware transactional memory commands
            if (pkt->req->isHTMCmd()) {
                primary_type = secondary_type = htmCmdToRubyRequestType(pkt);
            } else if (pkt->req->isInstFetch()) {
                primary_type = secondary_type = RubyRequestType_IFETCH;
            } else {
                // The locked form was handled above. For an ordinary x86
                // memory ALU instruction the write check in the TLB is
                // still required. It need not force a GetX for the load.
                // The actual store retains normal TSO publication.
                const bool rmw = pkt->req->isReadModifyWrite();
                const bool load_first = rmw &&
                    m_ruby_system->getProtocolInfo().isMesifThreeLevel() &&
                    !pkt->needsWritable() && !pkt->isAtomicOp() &&
                    !pkt->isHtmTransactional() && !pkt->cmd.isSWPrefetch() &&
                    !pkt->req->isPrefetch() && !pkt->req->isUncacheable() &&
                    !pkt->req->isStrictlyOrdered() && !pkt->req->isMasked();
                if (rmw && !load_first) {
                    primary_type = RubyRequestType_RMW_Read;
                    secondary_type = RubyRequestType_ST;
                } else {
                    primary_type = secondary_type = RubyRequestType_LD;
                }
            }
        } else if (pkt->isFlush() || pkt->isCleanInvalidateRequest()) {
            primary_type = secondary_type = RubyRequestType_FLUSH;
        } else if (pkt->cmd == MemCmd::MemSyncReq) {
            primary_type = secondary_type = RubyRequestType_REPLACEMENT;
            assert(!m_cache_inv_pkt);
            m_cache_inv_pkt = pkt;
            invL1();
        } else {
            panic("Cannot convert packet [%s] to ruby request\n",
                  pkt->print());
        }
    }

    // Check if the line is blocked for a Locked_RMW
    if (!pkt->req->isMemMgmt() &&
        m_controller->isBlocked(makeLineAddress(pkt->getAddr())) &&
        (primary_type != RubyRequestType_Locked_RMW_Write)) {
        // Return that this request's cache line address aliases with
        // a prior request that locked the cache line. The request cannot
        // proceed until the cache line is unlocked by a Locked_RMW_Write
        perf_cache_native::observer().retry(m_version,uint64_t(curTick()));
        return RequestStatus_Aliased;
    }

    RequestStatus status = insertRequest(pkt, primary_type, secondary_type);
    if (locked_write) {
        assert(reservedLockedWrites > 0 && status == RequestStatus_Ready);
        --reservedLockedWrites;
    }

    // An aliased request was inserted behind an existing request. A skipped
    // software prefetch was intentionally consumed without entering Ruby.
    if (status != RequestStatus_Ready &&
        status != RequestStatus_Aliased &&
        status != RequestStatus_PrefetchSkipped) {
        return status;
    }
    if (status == RequestStatus_PrefetchSkipped) {
        return status;
    }
    // Only requests accepted into the Sequencer request table are native
    // Ruby line admissions. Buffer-full and locked-line retries return above;
    // MemSyncReq is an uninserted alias and is outside the retired data-UOP
    // population.
    if (pkt->cmd != MemCmd::MemSyncReq) {
        TaoTraceNativeAccessRegistry::noteAdmission(
            pkt->req, status == RequestStatus_Aliased);
        if (status == RequestStatus_Aliased)
            m_controller->notifyCoalescedAdmission(
                makeLineAddress(pkt->getAddr()), primary_type, pkt->req);
    }
    const bool independent_data_request =
        usesPrivateL1Service(m_ruby_system) &&
        pkt->req && !pkt->req->isMemMgmt() &&
        pkt->cmd != MemCmd::MemSyncReq &&
        [&]() {
            const auto it = m_RequestTable.find(makeLineAddress(pkt->getAddr()));
            return it != m_RequestTable.end() && !it->second.empty() &&
                it->second.back().pkt == pkt &&
                isIndependentDataRead(it->second.back());
        }();
    const bool independent_read =
        status == RequestStatus_Aliased && independent_data_request &&
        [&]() {
            const Addr line = makeLineAddress(pkt->getAddr());
            // A following load cannot issue through the exclusive hint.
            // Its data dependency starts at admission, not at writeback.
            if (m_dataCache_ptr && m_dataCache_ptr->dataFillPending(line) &&
                prefetchwHasReader(line))
                m_dataCache_ptr->observeDataFillDemandRead(line);
            return offerIndependentRead(line, m_RequestTable.at(line).back());
        }();
    if (!independent_data_request && usesPrivateL1Service(m_ruby_system) &&
        m_dataCache_ptr && pkt->req &&
        (pkt->req->isPTWalk() ||
         (!pkt->req->isPrefetch() && !pkt->cmd.isSWPrefetch())) &&
        (primary_type == RubyRequestType_LD ||
         primary_type == RubyRequestType_Load_Linked ||
         primary_type == RubyRequestType_RMW_Read ||
         primary_type == RubyRequestType_Locked_RMW_Read)) {
        const Addr line = makeLineAddress(pkt->getAddr());
        // A request merged before any FB admission remains unknown. Never
        // infer its source from the leading request's eventual response.
        if (m_dataCache_ptr->dataFillPresent(line)) {
            const bool joins = status != RequestStatus_Aliased ||
                tailCanFollow(line);
            if (joins)
                m_dataCache_ptr->observeDataFillDemandRead(line);
            // Detached ownership prepares have no request-table head.
            // A subsequent lock can still encounter the outstanding FB.
            if (status == RequestStatus_Ready &&
                primary_type == RubyRequestType_Locked_RMW_Read &&
                !m_dataCache_ptr->dataFillReady(line)) {
                TaoTraceNativeAccessRegistry::noteFillHitBeforeReady(pkt->req);
            }
            if (joins && status == RequestStatus_Aliased) {
                m_dataCache_ptr->observeSoftwarePrefetchHit(line);
                m_RequestTable.at(line).back().admissionDataSource = 2;
                m_RequestTable.at(line).back().admissionFillNotReady =
                    !pkt->req->isPTWalk() && !m_dataCache_ptr->dataFillReady(line);
            }
        } else if (status == RequestStatus_Aliased && tailCanFollow(line) &&
                   m_dataCache_ptr->hasReadableData(line)) {
            m_RequestTable.at(line).back().admissionDataSource = 1;
        }
    }
    // non-aliased with any existing request in the request table, just issue
    // to the cache
    if (status != RequestStatus_Aliased || independent_read)
        issueRequest(pkt, secondary_type);

    return RequestStatus_Issued;
}

void
Sequencer::deferL2Hint(Addr line, const DataBlock &data, Cycles delay)
{
    // Keep the clone outstanding through the tag response so repeated
    // T1/T2 requests merge. A demand has its own lookup and may issue
    // independently. A concurrent invalidation can retire the cache way.
    auto *response = new EventFunctionWrapper(
        [this, line, snapshot = DataBlock(data)]() mutable {
            readCallback(line, snapshot);
        }, name() + ".l2HintResponse", true);
    schedule(response, clockEdge(delay));
}

void
Sequencer::trainPrefetch(Addr pc, Addr line, bool miss)
{
    if (!dataPrefetcher)
        return;
    dataPrefetcher->observe(pc, line, [this, pc](Addr target) {
        offerHint(pc, target, true);
    });
    if (miss)
        trainStream(line, false);
}

void
Sequencer::trainStream(Addr line, bool hardware)
{
    if (dataPrefetcher) {
        const bool concurrent = m_dataCache_ptr->activeDemandReadFills() > 1;
        ++hintStats.requests;
        if (concurrent)
            ++hintStats.concurrent;
        dataPrefetcher->observeL2(line, hardware, [this](Addr target) {
            offerHint(0, target, false);
        }, concurrent);
    }
}

void
Sequencer::offerHint(Addr pc, Addr target, bool l1)
{
    // A stream can pass a load waiting at the L1 bank. An existing
    // fill wins in either case. The controller checks TBEs at admission.
    ++hintStats.offers;
    if ((l1 && m_RequestTable.contains(target)) ||
        m_dataCache_ptr->dataFillPresent(target) ||
        m_dataCache_ptr->hasReadableData(target)) {
        ++hintStats.covered;
        return;
    }
    auto &next = nextHint[l1];
    const uint64_t now = curCycle();
    if (next >= now + 8) {
        ++hintStats.full;
        return;
    }
    ++hintStats.sent;
    next = std::max(now, next) + 1;
    auto msg = std::make_shared<RubyRequest>(
        clockEdge(), 64, m_ruby_system, target, 64, pc,
        RubyRequestType_LD, RubyAccessMode_Supervisor, nullptr,
        l1 ? PrefetchBit_L1_HW : PrefetchBit_L2_HW);
    msg->m_accessRole = RubyAccessRole_HwPrefetch;
    m_mandatory_q_ptr->enqueue(msg, clockEdge(),
        cyclesToTicks(Cycles(next - now)), m_ruby_system->getRandomization(),
        m_ruby_system->getWarmupEnabled());
}

void
Sequencer::issueRequest(PacketPtr pkt, RubyRequestType secondary_type,
                        Cycles overlapped)
{
    assert(pkt != NULL);
    if (pkt->req && !pkt->req->isMemMgmt() &&
        pkt->cmd != MemCmd::MemSyncReq) {
        const auto it = m_RequestTable.find(makeLineAddress(pkt->getAddr()));
        if (it != m_RequestTable.end()) {
            for (auto &entry : it->second) {
                if (entry.pkt == pkt) {
                    // A contended line reacquires permission on the
                    // reserved lock path. Other cold prepares can finish
                    // outside that path. Protocol blocking still starts
                    // only at the actual read callback.
                    if (entry.m_type == RubyRequestType_Locked_RMW_Read &&
                        !entry.lockLookup && usesPrivateL1Service(m_ruby_system)
                        && m_dataCache_ptr) {
                        auto &lost = ownershipLoss(it->first);
                        const auto *line = m_dataCache_ptr->lookup(it->first);
                        if (lost == it->first ||
                            (line && line->m_Permission == AccessPermission_Read_Write)) {
                            m_dataCache_ptr->lockedTransition(true);
                            entry.lockLookup = true;
                            if (lost == it->first) lost.reset();
                        }
                    }
                    entry.issuedToL1 = true;
                    break;
                }
            }
        }
    }
    ContextID proc_id = pkt->req->hasContextId() ?
        pkt->req->contextId() : InvalidContextID;

    ContextID core_id = coreId();

    // If valid, copy the pc to the ruby request
    Addr pc = 0;
    if (pkt->req->hasPC()) {
        pc = pkt->req->getPC();
    }

    int blk_size = m_ruby_system->getBlockSizeBytes();

    // check if the packet has data as for example prefetch and flush
    // requests do not
    std::shared_ptr<RubyRequest> msg;
    if (pkt->req->isMemMgmt()) {
        msg = std::make_shared<RubyRequest>(clockEdge(), blk_size,
                                            m_ruby_system,
                                            pc, secondary_type,
                                            RubyAccessMode_Supervisor, pkt,
                                            proc_id, core_id);

        DPRINTFR(ProtocolTrace, "%15s %3s %10s%20s %6s>%-6s %s\n",
                curTick(), m_version, "Seq", "Begin", "", "",
                RubyRequestType_to_string(secondary_type));

        if (pkt->req->isTlbiCmd()) {
            msg->m_isTlbi = true;
            switch (secondary_type) {
              case RubyRequestType_TLBI_EXT_SYNC_COMP:
                msg->m_tlbiTransactionUid = pkt->req->getExtraData();
                break;
              case RubyRequestType_TLBI:
              case RubyRequestType_TLBI_SYNC:
                msg->m_tlbiTransactionUid = \
                    getCurrentUnaddressedTransactionID();
                break;
              default:
                panic("Unexpected TLBI RubyRequestType");
            }
            DPRINTF(RubySequencer, "Issuing TLBI %016x\n",
                    msg->m_tlbiTransactionUid);
        }
    } else {
        msg = std::make_shared<RubyRequest>(clockEdge(), blk_size,
                                            m_ruby_system,
                                            pkt->getAddr(), pkt->getSize(),
                                            pc, secondary_type,
                                            RubyAccessMode_Supervisor, pkt,
                                            PrefetchBit_No, proc_id, core_id);

        if (pkt->req->getExtension<StreamingStore>()) {
            msg->m_WTData.setData(pkt);
            const auto &mask = pkt->req->getByteEnable();
            for (unsigned i = 0; i < mask.size(); ++i)
                msg->m_writeMask.setMask(i, 1, mask[i]);
        }
        if (pkt->isAtomicOp() &&
            ((secondary_type == RubyRequestType_ATOMIC_RETURN) ||
             (secondary_type == RubyRequestType_ATOMIC_NO_RETURN))){
            // Create the blocksize, access mask and atomicops
            uint32_t offset = getOffset(pkt->getAddr());
            std::vector<std::pair<int,AtomicOpFunctor*>> atomicOps;
            atomicOps.push_back(std::make_pair<int,AtomicOpFunctor*>
                                (offset, pkt->getAtomicOp()));

            msg->setWriteMask(offset, pkt->getSize(), atomicOps);
        }

        DPRINTFR(ProtocolTrace, "%15s %3s %10s%20s %6s>%-6s %#x %s\n",
                curTick(), m_version, "Seq", "Begin", "", "",
                printAddress(msg->getPhysicalAddress()),
                RubyRequestType_to_string(secondary_type));
    }

    // hardware transactional memory
    // If the request originates in a transaction,
    // then mark the Ruby message as such.
    if (pkt->isHtmTransactional()) {
        msg->m_htmFromTransaction = true;
        msg->m_htmTransactionUid = pkt->getHtmTransactionUid();
    }

    // Stash Target ID fields
    if (pkt->isStashOnce()) {
        if (pkt->req->hasStashNID()) {
            msg->setStashNID(pkt->req->StashNID());
        }
        if (pkt->req->hasStashLPID()) {
            msg->setStashLPID(pkt->req->StashLPID());
        }
    }

    Cycles service = m_controller->mandatoryQueueLatency(secondary_type);
    const bool private_l1_service = m_dataCache_ptr &&
        secondary_type == RubyRequestType_LD &&
        m_dataCache_ptr->speculativeL1LookupEnabled();
    if (!private_l1_service && m_dataCache_ptr &&
        secondary_type != RubyRequestType_IFETCH &&
        m_dataCache_ptr->getDataLatency() > Cycles(1)) {
        // The baseline one-cycle queue covers the default array service.
        // A longer configured data-array pipeline delays hierarchy entry.
        service += m_dataCache_ptr->getDataLatency() - Cycles(1);
    }
    if (auto prepared = pkt->req->getExtension<L1IndexPreparation>();
        !private_l1_service && !pkt->req->isInstFetch() &&
        prepared && !prepared->consumed) {
        // The only assumed overlap is one model cycle of page-offset index
        // preparation.  Physical tag/permission checks still happen in L0.
        const bool ordinary = secondary_type == RubyRequestType_LD &&
            pkt->isRead() && !pkt->needsWritable() && !pkt->isAtomicOp() &&
            !pkt->isHtmTransactional() && !pkt->cmd.isSWPrefetch() &&
            !pkt->req->isPrefetch() && !pkt->req->isPTWalk() &&
            !pkt->req->isUncacheable() && !pkt->req->isStrictlyOrdered() &&
            !pkt->req->isLocalAccess() && !pkt->req->isLLSC() &&
            !pkt->req->isReadModifyWrite() && !pkt->req->isCacheMaintenance() &&
            !pkt->req->isMasked();
        const bool modeled_geometry = m_dataCache_ptr &&
            m_dataCache_ptr->getCacheSize() == 48 * 1024 &&
            m_dataCache_ptr->getCacheAssoc() == 12 &&
            m_ruby_system->getBlockSizeBytes() == 64;
        if (ordinary && modeled_geometry && prepared->readyTick <= curTick() &&
            prepared->index == ((pkt->getAddr() >> 6) & 0x3f) &&
            !m_mandatory_q_ptr->getOrdered() && service > Cycles(1)) {
            service = service - Cycles(1);
        }
        // A protocol reissue must not spend the same preparation twice.
        prepared->consumed = true;
    }
    if (overlapped > Cycles(0) && !m_mandatory_q_ptr->getOrdered()) {
        // The aliased request has waited for an earlier access to this same
        // line. Allow that wait to overlap the entry pipeline, while still
        // passing through the L0 state machine and its permission checks.
        const Cycles saved = std::min(overlapped, service - Cycles(1));
        service = service - saved;
        orderedStoreStats.overlappedCycles += uint64_t(saved);
    }
    Tick latency = cyclesToTicks(service);
    assert(latency > 0);

    assert(m_mandatory_q_ptr != NULL);
    // Count the exact request population that enters the Ruby hierarchy.
    // RequestStatus_Aliased alone cannot identify this population: a merged
    // read may share its parent's lookup, while an aliased write can be
    // reissued here after the parent response.
    TaoTraceNativeAccessRegistry::noteHierarchyRequest(pkt->req);
    // MESIF_Three_Level binds Sequencer version to the originating physical
    // CPU. coreId() is the unrelated CorePair tracking ID (default 99).
    // Independent transaction ID: includes ifetch, speculative/squashed and
    // software-prefetch packets without a committed DynInst/TraceValid identity.
    using perf_cache_native::Kind;
    Kind kind = Kind::Unknown;
    if (pkt->cmd.isSWPrefetch()) kind = Kind::SoftwarePrefetch;
    else if (secondary_type == RubyRequestType_IFETCH) kind = Kind::CodeRead;
    else if (secondary_type == RubyRequestType_FLUSH ||
             secondary_type == RubyRequestType_STREAM_WRITE) kind = Kind::Unknown;
    else if (pkt->needsWritable() &&
             (pkt->isRead() || pkt->isWrite() || pkt->isAtomicOp()))
        kind = Kind::Rfo;
    else if (isDataReadRequest(secondary_type)) kind = Kind::DataRead;
    else if (isWriteRequest(secondary_type) || pkt->isAtomicOp()) kind = Kind::Rfo;
    else if (secondary_type == RubyRequestType_REPLACEMENT) kind = Kind::Writeback;
    // Keep the originating operation when SLICC later requests a
    // different permission. Page walks and PREFETCHW share opcodes with
    // demand traffic but have different fill and accounting semantics.
    if (pkt->req->isPTWalk()) {
        msg->m_accessRole = RubyAccessRole_PageWalk;
    } else if (kind == Kind::SoftwarePrefetch) {
        msg->m_accessRole = pkt->needsWritable() ? RubyAccessRole_PrefetchW :
                                                  RubyAccessRole_SwPrefetch;
        if (pkt->req->getExtension<L2PrefetchTarget>())
            msg->m_Prefetch = PrefetchBit_L2_SW;
    } else if (kind == Kind::CodeRead) {
        msg->m_accessRole = RubyAccessRole_Code;
    } else if (kind == Kind::Rfo) {
        msg->m_accessRole = RubyAccessRole_Rfo;
    } else if (kind == Kind::DataRead) {
        msg->m_accessRole = RubyAccessRole_Data;
    }
    const auto previous_attempt = perf_cache_native::observer().attemptForPacket(
        uint64_t(reinterpret_cast<uintptr_t>(pkt)));
    msg->m_perfTransactionId = perf_cache_native::observer().issue(
        m_version, uint64_t(reinterpret_cast<uintptr_t>(pkt)), kind, uint64_t(curTick()));
    TaoTraceNativeAccessRegistry::noteHierarchyAttempt(
        pkt->req, msg->m_perfTransactionId, previous_attempt);
    m_mandatory_q_ptr->enqueue(msg, clockEdge(), latency,
                               m_ruby_system->getRandomization(),
                               m_ruby_system->getWarmupEnabled());
}

template <class KEY, class VALUE>
std::ostream &
operator<<(std::ostream &out, const std::unordered_map<KEY, VALUE> &map)
{
    for (const auto &[key, values] : map) {
        out << "[ " << key << " =";
        for (const auto &seq_req : values) {
            out << " " << RubyRequestType_to_string(seq_req.m_second_type);
        }
        out << " ]";
    }
    return out;
}

void
Sequencer::print(std::ostream& out) const
{
    out << "[Sequencer: " << m_version
        << ", outstanding requests: " << m_outstanding_count
        << ", outstanding store prepares: " << m_store_prepare_outstanding
        << ", request table: " << m_RequestTable
        << "]";
}

void
Sequencer::recordRequestType(SequencerRequestType requestType) {
    DPRINTF(RubyStats, "Recorded statistic: %s\n",
            SequencerRequestType_to_string(requestType));
}

void
Sequencer::evictionCallback(Addr address)
{
    evictionCallback(address, false);
}

void
Sequencer::instructionEvictionCallback(Addr address)
{
    // A capacity victim only loses its decoded copy. No coherence
    // invalidation, data monitor wakeup or LL/SC notification is due.
    auto req = std::make_shared<Request>(
        address, m_ruby_system->getBlockSizeBytes(), Request::INST_FETCH,
        Request::funcRequestorId);
    Packet packet(req, MemCmd::CleanEvict);
    for (auto *port : response_ports) {
        if (port->servesInstructions() && port->isSnooping())
            port->sendTimingSnoopReq(&packet);
    }
}

void
Sequencer::evictionCallback(Addr address, bool local_capacity)
{
    llscClearMonitor(address);
    ruby_eviction_callback(address, local_capacity);
}

void
Sequencer::incrementUnaddressedTransactionCnt()
{
    m_unaddressedTransactionCnt++;
    // Limit m_unaddressedTransactionCnt to 32 bits,
    // top 32 bits should always be zeroed out
    uint64_t aligned_txid = \
        m_unaddressedTransactionCnt << m_ruby_system->getBlockSizeBits();

    if (aligned_txid > 0xFFFFFFFFull) {
        m_unaddressedTransactionCnt = 0;
    }
}

uint64_t
Sequencer::getCurrentUnaddressedTransactionID() const
{
    return (
        uint64_t(m_version & 0xFFFFFFFF) << 32) |
        (m_unaddressedTransactionCnt << m_ruby_system->getBlockSizeBits()
    );
}

} // namespace ruby
} // namespace gem5
