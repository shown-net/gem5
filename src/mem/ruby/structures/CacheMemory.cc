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

#include "mem/ruby/structures/CacheMemory.hh"

#include <algorithm>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "mem/ferrer_coherence_observation.hh"
#include "mem/l1_data_access.hh"
#include "mem/store_refill.hh"
#include "mem/l1_fill_retry.hh"
#include "mem/taotrace_response.hh"
#include "mem/tso_ordered_store.hh"
#include "mem/inst_fetch_misses.hh"
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "mem/ruby/network/MessageBuffer.hh"
#include "mem/ruby/system/Sequencer.hh"
#include "mem/ruby/common/LLCBankHash.hh"
#include "debug/HtmMem.hh"
#include "debug/RubyCache.hh"
#include "debug/RubyCacheTrace.hh"
#include "debug/RubyResourceStalls.hh"
#include "debug/RubyStats.hh"
#include "mem/cache/replacement_policies/bip_rp.hh"
#include "mem/cache/replacement_policies/lru3_plru4_rp.hh"
#include "mem/cache/replacement_policies/qlru_h00_m1_r0_u1_rp.hh"
#include "mem/cache/replacement_policies/weighted_lru_rp.hh"
#include "mem/ruby/common/Address.hh"
#include "mem/ruby/protocol/AccessPermission.hh"
#include "mem/ruby/structures/ReadMissWindow.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

namespace
{
// The home and originating L2 share a request through MESIF. A private
// hardware prefetch also carries its live priority before the home lookup.
struct HomeReadMiss final : Extension<Request, HomeReadMiss>
{
    Tick home = MaxTick;
    Tick lookupTicks = 0;
    bool background = false;
    bool returning = false;
    ReadMissWindow window;
    std::unique_ptr<ExtensionBase>
    clone() const override
    {
        return std::make_unique<HomeReadMiss>(*this);
    }
};
} // anonymous namespace

std::ostream&
operator<<(std::ostream& out, const CacheMemory& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

CacheMemory::CacheMemory(const Params &p)
    : SimObject(p),
    dataArray(p.dataArrayBanks, p.dataAccessLatency, p.start_index_bit),
    tagArray(p.tagArrayBanks, p.tagAccessLatency, p.start_index_bit),
    atomicALUArray(p.atomicALUs, p.atomicLatency),
    homeLocalDDR(p.home_local_ddr),
    llcRequestorCount(p.llc_requestor_count),
    l1DataService(p.fill_install_bytes_per_cycle),
    dirtyWritebackCycles(p.dirty_writeback_cycles),
    instructionReturnInterval(p.instruction_return_interval),
    privateReadBankInterval(p.private_read_bank_interval),
    privateReadQueueCycles(p.private_read_queue_cycles),
    privateReadBurst(p.private_read_burst),
    demandFillActivity(getProbeManager(), "DemandReadFill"),
    speculativeL1Lookup(p.speculative_l1_lookup),
    cacheMemoryStats(this), l1Pending(this),
    lockCycles(this, "LOCK_CYCLES"),
    cacheLockDuration(&lockCycles, "CACHE_LOCK_DURATION",
                      "Core cycles with at least one locked RMW in L1D"),
    l1Data(this, "L1D"), prefetchHit(this, "LOAD_HIT_PREFETCH"),
    l2LinesIn(this, "L2_LINES_IN"),
    replacements(&l1Data, "REPLACEMENT", "Completed data-line installations in L1D"),
    swpfHits(&prefetchHit, "SWPF", "Operand loads joining a software-prefetch fill"),
    l2Installs(&l2LinesIn, "ALL", "New private L2 data or code fills"),
    hardwareMisses(&l1Data, "HWPF_MISS", "L1 hardware misses admitted to L2"),
    l2RequestStats(this), requestQueueStats(this), l2LineOutStats(this),
    l2TransStats(this), coreSnoopResponseStats(this), offcoreRequestStats(this),
    longestLatency(this, "LONGEST_LAT_CACHE"),
    llcReference(&longestLatency, "REFERENCE", "Cacheable reads and RFOs leaving L2"),
    llcMiss(&longestLatency, "MISS", "Reads and RFOs supplied outside local caches"),
    offcoreOutstandingStats(this), offcoreOcrStats(this),
    chaRequestStats(this), chaLookupStats(this), chaVictimStats(this),
    chaTorInsertStats(this), chaTorOccupancyStats(this)
{
    m_cache_size = p.size;
    m_cache_assoc = p.assoc;
    m_replacementPolicy_ptr = p.replacement_policy;
    m_start_index_bit = p.start_index_bit;
    m_index_divisor = p.index_divisor;
    fatal_if(!m_index_divisor, "Cache index divisor must be positive");
    m_index_xor_shift1 = p.index_xor_shift1;
    m_index_xor_shift2 = p.index_xor_shift2;
    fatal_if(m_index_xor_shift1 >= 64 || m_index_xor_shift2 >= 64,
             "Cache index XOR shifts must be less than 64");
    fatal_if((p.sf_num_sets == 0) != (p.sf_assoc == 0),
             "Snoop filter sets and associativity must both be zero or positive");
    sfWays = p.sf_assoc;
    sfSets.resize(p.sf_num_sets);
    m_is_instruction_only_cache = p.is_icache;
    m_resource_stalls = p.resourceStalls;
    m_block_size = p.block_size;  // may be 0 at this point. Updated in init()
    l2CacheService.setFillCapacity(p.fill_capacity);
    l2CacheService.setReadWindow(p.read_bank_capacity, p.read_return_cycles);
    l1DataService.setCapacity(p.fill_capacity);
    l1DataService.setWriteCapacity(p.write_fill_capacity);
    l1DataService.setReadBankCapacity(p.read_fill_bank_capacity,
                                      p.private_read_overlap_slots,
                                      p.fill_reuse_cycles);
    fatal_if(p.fill_install_bytes_per_cycle == 0,
             "L1 refill bandwidth must be positive");
    if (p.fill_stats_clock)
        dataFillClock = std::make_unique<DataFillClock>(*p.fill_stats_clock);
    if (p.request_queue) {
        fatal_if(!dataFillClock, "A request queue observer requires the core clock");
        p.request_queue->observeOccupancy(
            [this](unsigned level, unsigned limit) {
                requestQueueStats.observe(level, limit);
            });
    }
    fatal_if(speculativeL1Lookup && !p.fill_stats_clock,
             "Speculative L1 lookup requires the core clock domain");
    m_use_occupancy = dynamic_cast<replacement_policy::WeightedLRU*>(
                                    m_replacementPolicy_ptr) ? true : false;
}

bool
CacheMemory::canAllocateFill() const
{
    return l2CacheService.canAllocateFill();
}

void
CacheMemory::allocateFill()
{
    const auto occupancy = l2CacheService.allocateFill();
    ++cacheMemoryStats.fillAllocations;
    cacheMemoryStats.fillOccupancy = occupancy;
}

void
CacheMemory::releaseFill()
{
    const auto occupancy = l2CacheService.releaseFill();
    ++cacheMemoryStats.fillCompletions;
    cacheMemoryStats.fillOccupancy = occupancy;
}

void
CacheMemory::recordFillBlocked()
{
    ++cacheMemoryStats.fillBlockedRequests;
}

void
CacheMemory::recordL2DemandBlocked(bool fill)
{
    const uint64_t now = currentDataFillCycle();
    if (lastL2DemandBlockedCycle != now) {
        ++l1Pending.L2_STALLS;
        lastL2DemandBlockedCycle = now;
    }
    if (fill && lastL2DemandFillBlockedCycle != now) {
        ++cacheMemoryStats.l2DemandFillBlockedCycles;
        lastL2DemandFillBlockedCycle = now;
    }
}

void
CacheMemory::recordL1DataHitRead()
{
    ++cacheMemoryStats.l1DataHitReadRequests;
}

void
CacheMemory::recordL1DataFillRead()
{
    ++cacheMemoryStats.l1DataFillReadResponses;
}

void
CacheMemory::recordL1OrderedStore(unsigned logical_stores, unsigned enabled_bytes)
{
    ++cacheMemoryStats.l1OrderedStorePackets;
    cacheMemoryStats.l1OrderedStoreLogicalStores += logical_stores;
    cacheMemoryStats.l1OrderedStoreEnabledBytes += enabled_bytes;
}

void
CacheMemory::registerDataFillRead(SequencerRequest &request, bool follower,
                                  bool has_service_source)
{
    using Fill = SequencerRequest::Fill;
    if (!request.registered()) {
        const auto &req = request.pkt->req;
        const bool detached = bool(req->getExtension<DetachedLineRead>());
        if (!follower && detached) {
            // Registration follows allocation in the same transition.
            const auto line = makeLineAddress(req->getPaddr());
            const auto previous = l1DataService.consumerCount();
            l1DataService.markDetachedLeader(line);
            notifyDemandChange(previous);
            ++cacheMemoryStats.detachedReadLeaders;
        } else if (follower && !detached &&
                   l1DataService.detachedOnlyCount() && !req->isPrefetch() &&
                   !request.pkt->cmd.isSWPrefetch()) {
            const auto line = makeLineAddress(req->getPaddr());
            accountDataFillCycles();
            const auto previous = l1DataService.consumerCount();
            if (l1DataService.registerConsumer(line)) {
                notifyDemandChange(previous);
                ++cacheMemoryStats.detachedReadJoins;
            }
        }
        ++cacheMemoryStats.l1FillReadRegistrations;
        if (follower)
            ++cacheMemoryStats.l1FillFollowerRegistrations;
    }
    request.fill = follower ? Fill::Follower : Fill::Leader;
    request.hasServiceSource = has_service_source;
}

void
CacheMemory::cancelDataFillRead(SequencerRequest &request)
{
    if (request.registered()) {
        request.fill = SequencerRequest::Fill::None;
        ++cacheMemoryStats.l1FillReadCancellations;
    }
}

size_t
CacheMemory::selectDataFillReads(LineRequests &line)
{
    const size_t count = L1DataService::selectFillReads(line);
    cacheMemoryStats.l1FillReadSelections += count;
    return count;
}

uint64_t
CacheMemory::currentDataFillCycle() const
{
    return dataFillClock ? uint64_t(dataFillClock->curCycle()) :
                           uint64_t(m_ruby_system->curCycle());
}

void
CacheMemory::accountOffcoreReads(uint64_t elapsed)
{
    offcoreOutstandingStats.DEMAND_CODE_RD += elapsed * offcoreDemandCodeReads;
    if (offcoreDemandCodeReads)
        offcoreOutstandingStats.CYCLES_WITH_DEMAND_CODE_RD += elapsed;
    const unsigned reads = offcoreDataAndWalkReads + offcorePrefetchReads;
    offcoreOutstandingStats.DATA_RD += elapsed * reads;
    if (reads) {
        offcoreOutstandingStats.CYCLES_WITH_DATA_RD += elapsed;
        cacheMemoryStats.offcoreDataReadDepth[std::min(reads, 17u) - 1] += elapsed;
    }
    offcoreOutstandingStats.DEMAND_DATA_RD += elapsed * offcoreDemandDataReads;
    if (offcoreDemandDataReads)
        offcoreOutstandingStats.CYCLES_WITH_DEMAND_DATA_RD += elapsed;
    offcoreOutstandingStats.modelDataAndWalk += elapsed * offcoreDataAndWalkReads;
    if (offcoreDataAndWalkReads)
        offcoreOutstandingStats.modelCyclesWithDataAndWalk += elapsed;
}

void
CacheMemory::startDemandRead(const OffcoreTransaction &txn)
{
    ++offcoreDemandDataReads;
    ++offcoreRequestStats.DEMAND_DATA_RD;
    if (txn.l2Hint)
        ++offcoreRequestStats.modelPromotedReads;
}

void
CacheMemory::startOffcoreRead(OffcoreTransaction &txn)
{
    txn.dispatched = true;
    const auto role = txn.role;
    ++llcReference;
    ++offcoreRequestStats.ALL_REQUESTS;
    if (role == RubyAccessRole_Code) {
        ++offcoreDemandCodeReads;
        ++offcoreRequestStats.DEMAND_CODE_RD;
        return;
    }
    ++offcoreRequestStats.DATA_RD;
    if (role == RubyAccessRole_Data || role == RubyAccessRole_PageWalk) {
        ++offcoreDataAndWalkReads;
        ++offcoreRequestStats.trackedDataAndWalk;
    } else {
        ++offcorePrefetchReads;
    }
    if (txn.demandAt != MaxTick)
        startDemandRead(txn);
}

bool
CacheMemory::waitingOnReadBank() const
{
    return (demandFillReadWaiters[0] && l1DataService.readBankFull(0)) ||
           (demandFillReadWaiters[1] && l1DataService.readBankFull(1));
}

Tick
CacheMemory::firstAuthorizedPrepare() const
{
    if (l1DataService.canAllocate(true))
        return MaxTick;
    Tick start = MaxTick;
    for (auto *request : prepareFillWaiters) {
        if (auto obs = request->getExtension<StoreRefill>())
            start = std::min(start, obs->authorizedAt());
    }
    return start;
}

bool
CacheMemory::demandFillBlocked() const
{
    return ((demandFillReadWaiters[0] || demandFillReadWaiters[1]) &&
            (!l1DataService.canAllocate() || waitingOnReadBank())) ||
           (demandFillWriteWaiters && !l1DataService.canAllocate(true));
}

void
CacheMemory::accountFillWait(uint64_t elapsed)
{
    if (!elapsed) return;
    // A same-edge release and reuse need not expose a free cycle.
    const bool explicit_wait = demandFillBlocked();
    const Tick first = explicit_wait ? MaxTick : firstAuthorizedPrepare();
    uint64_t cycles = explicit_wait ? elapsed : 0;
    if (first != MaxTick) {
        // Authorization is a core edge. A dump or a Ruby event can cross
        // it, so clip at the actual retirement tick, not at the last sample.
        const Tick period = dataFillClock ? dataFillClock->clockPeriod() :
                                            m_ruby_system->clockPeriod();
        cycles = std::min(elapsed, (curTick() - first) / period);
        cacheMemoryStats.dataFillCommittedPrepareCycles += cycles;
    }
    if (cycles) {
        l1Pending.FB_FULL += cycles;
        if (l1DataService.canAllocate() && waitingOnReadBank())
            cacheMemoryStats.dataFillReadBankWaitCycles += elapsed;
        if (!lastAccountedDemandFillFull || cycles < elapsed)
            ++l1Pending.FB_FULL_PERIODS;
    }
    // Preserve an ongoing phase across a statistics snapshot.
    lastAccountedDemandFillFull = cycles != 0;
    // A speculative prepare can outlive its producer. Measure the
    // incremental exposure separately, never as a second demand.
    const bool with_prepare = explicit_wait ||
        (!prepareFillWaiters.empty() && !l1DataService.canAllocate(true));
    if (with_prepare)
        cacheMemoryStats.dataFillPrepareOnlyWaitCycles += elapsed - cycles;
    if (with_prepare && !lastFullIncludingPrepare)
        ++cacheMemoryStats.dataFillWithPrepareWaitPeriods;
    lastFullIncludingPrepare = with_prepare;
}

void
CacheMemory::lockedTransition(bool begin)
{
    accountDataFillCycles();
    if (begin) {
        ++lockedLines;
    } else {
        panic_if(!lockedLines, "Locked L1D write without a locked read");
        --lockedLines;
    }
}

void
CacheMemory::accountDataFillCycles()
{
    if (!m_ruby_system) return;
    const uint64_t now = currentDataFillCycle();
    const uint64_t elapsed = now - lastDataFillCycle;
    // A same-cycle dispatch can still start a deferred offcore read.
    if (!elapsed && (readStarts.empty() || readStarts.front().cycle > now))
        return;
    const auto consumers = l1DataService.consumerCount();
    l1Pending.PENDING += elapsed * consumers;
    if (lockedLines)
        cacheLockDuration += elapsed;
    cacheMemoryStats.dataFillReadyEntryCycles +=
        elapsed * l1DataService.readyCount();
    cacheMemoryStats.dataFillInstallServiceCycles +=
        l1DataService.installServiceCycles(lastDataFillCycle, now);
    if (consumers)
        l1Pending.PENDING_CYCLES += elapsed;
    if (elapsed) {
        const auto depth = l1DataService.demandReadCount();
        const auto led = l1DataService.detachedLeaderCount();
        const auto only = l1DataService.detachedOnlyCount();
        assert(only <= led && led <= depth);
        cacheMemoryStats.detachedReadPending += elapsed * led;
        cacheMemoryStats.detachedOnlyPending += elapsed * only;
        if (consumers) {
            cacheMemoryStats.dataFillConsumerDepth[
                std::min(consumers, 17u) - 1] += elapsed;
        }
        if (depth) {
            cacheMemoryStats.dataFillDemandReadDepth[
                std::min(depth, 17u) - 1] += elapsed;
        }
        accountFillWait(elapsed);
    }
    if (offcoreDemandRfos && elapsed) {
        offcoreOutstandingStats.CYCLES_WITH_DEMAND_RFO += elapsed;
        cacheMemoryStats.offcoreDemandRfoDepth[
            std::min(offcoreDemandRfos, 17u) - 1] += elapsed;
    }
    // Integrate at dispatch edges, including edges crossing a Marker or
    // stats reset. SLICC schedules the message; no extra event per miss.
    auto from = lastDataFillCycle;
    while (!readStarts.empty() && readStarts.front().cycle <= now) {
        const auto [start, line] = readStarts.front();
        readStarts.pop_front();
        assert(start >= from);
        accountOffcoreReads(start - from);
        startOffcoreRead(offcoreReads.at(line));
        from = start;
    }
    accountOffcoreReads(now - from);
    lastDataFillCycle = now;
}

bool
CacheMemory::canAllocateDataFill(bool write_initiated)
{
    return l1DataService.canAllocate(write_initiated);
}

bool
CacheMemory::canAllocateReadFill(Addr line)
{
    if (l1DataService.readBankFull(L1DataService::readBank(line))) {
        accountDataFillCycles();
        l1DataService.reclaimReadPositions(line, currentDataFillCycle());
    }
    return l1DataService.canAllocateRead(line);
}

void
CacheMemory::reserveUpgrade()
{
    accountDataFillCycles();
    l1DataService.reserveUpgrade();
    ++cacheMemoryStats.upgradeAllocations;
    cacheMemoryStats.fillOccupancy = l1DataService.occupiedCredits();
}

void
CacheMemory::releaseUpgrade()
{
    accountDataFillCycles();
    l1DataService.releaseUpgrade();
    ++cacheMemoryStats.upgradeCompletions;
    cacheMemoryStats.fillOccupancy = l1DataService.occupiedCredits();
}

// Start spacing at the responding private cache. Store no second copy of
// the transfer. SLICC snapshots the bytes into the existing response vnet.
Cycles
CacheMemory::reserveOwnerForward(Cycles interval)
{
    return ownershipBandwidth.reserve(currentDataFillCycle(), interval, 1);
}

Cycles
CacheMemory::reserveOwnershipResponse(Addr line, bool from_memory,
                                      Cycles interval, int burst, int refill)
{
    panic_if(refill <= 0 || refill > burst, "Invalid ownership credit refill");
    if (from_memory) {
        return l1DataService.reserveMemoryOwnership(
            line, currentDataFillCycle(), interval, burst, refill);
    }
    return ownershipBandwidth.reserve(currentDataFillCycle(), interval,
                                      burst, refill);
}

void
CacheMemory::recordLockedRestart(Cycles delay)
{
    ++cacheMemoryStats.lockedReadRestarts;
    cacheMemoryStats.lockedReadRestartCycles += uint64_t(delay);
}

void
CacheMemory::recordLockedRefill()
{
    ++cacheMemoryStats.lockedPrepareRefills;
}

Cycles
CacheMemory::reserveInstructionReturn()
{
    // Only an accepted private read takes a beat. Its data stays in
    // the transient entry until the L1I return port becomes available.
    // A previously idle path has credit for up to four lines.
    // Longer streams pay the return interval for every line.
    return instructionReturn.reserve(currentDataFillCycle(),
                                     instructionReturnInterval, 4);
}

Cycles
CacheMemory::dirtyReadDelay(bool l1_present, Cycles extra, Cycles interval)
{
    // A stable dirty GETS has two recipients but one supplying core.
    // Zero interval preserves the fixed dirty surcharge at either level.
    if (!l1_present) {
        ++coreSnoopResponseStats.dirtyReadL2Only;
        return interval ? Cycles(0) : extra;
    }
    ++coreSnoopResponseStats.dirtyReadL1;
    const Cycles wait = dirtyReadBandwidth.reserve(
        currentDataFillCycle(), interval, 1);
    coreSnoopResponseStats.dirtyReadWaitCycles += uint64_t(wait);
    return extra + wait;
}

void
CacheMemory::finishL2OnlyFill(Addr address)
{
    if (!l1DataService.fromSoftwarePrefetch(makeLineAddress(address)))
        ++cacheMemoryStats.l2OnlyPrepares;
    releaseDataFill(address, L1DataService::Release::L2Only);
}

void
CacheMemory::allocateDataFill(Addr address, bool demand_read, bool write_initiated)
{
    assert(canAllocateDataFill(write_initiated));
    accountDataFillCycles();
    const auto previous = l1DataService.consumerCount();
    l1DataService.allocate(makeLineAddress(address), demand_read,
                           write_initiated);
    notifyDemandChange(previous);
    ++cacheMemoryStats.fillAllocations;
    cacheMemoryStats.fillOccupancy = l1DataService.occupiedCredits();
}

void
CacheMemory::notifyDemandChange(unsigned previous)
{
    const bool active = l1DataService.consumerCount() != 0;
    if (active != bool(previous))
        demandFillActivity.notify(active);
}

bool
CacheMemory::dataFillReturning(Addr address) const
{
    return l1DataService.returning(makeLineAddress(address));
}

void
CacheMemory::startDataFillReturn(Addr address)
{
    accountDataFillCycles();
    const auto previous = l1DataService.consumerCount();
    l1DataService.startReturn(makeLineAddress(address));
    notifyDemandChange(previous);
    cacheMemoryStats.fillOccupancy = l1DataService.occupiedCredits();
}

void
CacheMemory::markDataFillReady(Addr address)
{
    accountDataFillCycles();
    l1DataService.markReady(makeLineAddress(address));
}

void
CacheMemory::markSoftwarePrefetchFill(Addr address)
{
    l1DataService.markSoftwarePrefetch(makeLineAddress(address));
}

void
CacheMemory::observeSoftwarePrefetchHit(Addr address)
{
    if (l1DataService.fromSoftwarePrefetch(makeLineAddress(address)))
        ++swpfHits;
}

void
CacheMemory::releaseDataFill(Addr address, L1DataService::Release reason)
{
    using Release = L1DataService::Release;
    accountDataFillCycles();
    const auto previous = l1DataService.consumerCount();
    if (!l1DataService.release(makeLineAddress(address), reason,
                               currentDataFillCycle()))
        return;
    notifyDemandChange(previous);
    switch (reason) {
      case Release::Installed:
        ++replacements;
        break;
      case Release::Cancelled:
        ++cacheMemoryStats.dataFillCancellations;
        break;
      case Release::L2Only:
        break;
    }
    ++cacheMemoryStats.fillCompletions;
    cacheMemoryStats.fillOccupancy = l1DataService.occupiedCredits();
}

void
CacheMemory::finishDataFill(Addr address)
{
    // Permission-only transactions do not own a data fill. The protocol
    // calls this after its data action and local callbacks, independently of
    // deallocating the coherence transaction.
    releaseDataFill(address, L1DataService::Release::Cancelled);
}

bool
CacheMemory::dataFillPresent(Addr address) const
{
    return l1DataService.contains(makeLineAddress(address));
}

bool
CacheMemory::dataFillReady(Addr address) const
{
    return l1DataService.ready(makeLineAddress(address));
}

bool
CacheMemory::advanceDataFillInstall(Addr address)
{
    // Permission-only responses consume no refill service. Reserve actual
    // transfer beats, independently of the load issue pipeline latency.
    const Addr line = makeLineAddress(address);
    const auto now = currentDataFillCycle();
    if (l1DataService.writebackAvailable(now))
        accountDataFillCycles();
    const auto result = l1DataService.advanceInstall(
        line, now, m_ruby_system->getBlockSizeBytes());
    if (result == L1DataService::InstallResult::Blocked)
        ++cacheMemoryStats.dataFillInstallBlocked;
    return result == L1DataService::InstallResult::Complete;
}

void
CacheMemory::installDataFill(Addr address)
{
    releaseDataFill(address, L1DataService::Release::Installed);
}

void
CacheMemory::recordDemandFillBlocked()
{
    ++cacheMemoryStats.fillBlockedRequests;
    const uint64_t now = currentDataFillCycle();
    if (lastDemandFillBlockedCycle != now) {
        ++cacheMemoryStats.dataFillDemandBlockedCycles;
        lastDemandFillBlockedCycle = now;
    }
}

void
CacheMemory::beginPrepareFillWait(const RequestPtr &request)
{
    assert(request && request->isStorePrepare());
    accountDataFillCycles();
    prepareFillWaiters.insert(request.get());
}

void
CacheMemory::endPrepareFillWait(const RequestPtr &request)
{
    if (prepareFillWaiters.empty()) return;
    const auto it = prepareFillWaiters.find(request.get());
    if (it == prepareFillWaiters.end()) return;
    accountDataFillCycles();
    prepareFillWaiters.erase(it);
}

void
CacheMemory::beginDemandFillWait(PacketPtr packet, bool write_initiated)
{
    if (!packet) return;
    accountDataFillCycles();
    const unsigned bank = L1DataService::readBank(packet->getAddr());
    const auto [it, inserted] =
        demandFillWaiters.emplace(packet, FillWaiter{write_initiated, bank});
    assert(inserted || (it->second.write == write_initiated &&
                        it->second.bank == bank));
    if (inserted) {
        if (write_initiated) ++demandFillWriteWaiters;
        else ++demandFillReadWaiters[bank];
    }
    if (!write_initiated) {
        if (auto *source = packet->findNextSenderState<L1ReadSender>())
            source->fillBlocked(packet->req);
    }
}

void
CacheMemory::endDemandFillWait(PacketPtr packet)
{
    const auto it = demandFillWaiters.find(packet);
    if (it == demandFillWaiters.end()) return;
    accountDataFillCycles();
    if (it->second.write) {
        assert(demandFillWriteWaiters);
        --demandFillWriteWaiters;
    } else {
        const unsigned bank = it->second.bank;
        assert(demandFillReadWaiters[bank]);
        --demandFillReadWaiters[bank];
    }
    demandFillWaiters.erase(it);
}

bool
CacheMemory::dataFillPending(Addr address) const
{
    return l1DataService.pending(makeLineAddress(address));
}

void
CacheMemory::observeDataFillDemandRead(Addr address)
{
    const Addr line = makeLineAddress(address);
    if (!l1DataService.needsDemandRead(line)) return;
    accountDataFillCycles();
    const auto previous = l1DataService.consumerCount();
    l1DataService.observeDemandRead(line);
    notifyDemandChange(previous);
}

bool
CacheMemory::hasReadableData(Addr address) const
{
    const auto *entry = lookup(makeLineAddress(address));
    return entry && (entry->m_Permission == AccessPermission_Read_Only ||
                     entry->m_Permission == AccessPermission_Read_Write);
}

void
CacheMemory::invalidateSpeculativeLookups(Addr address)
{
    if (speculativeL1Lookup) {
        const auto set = addressToCacheSet(makeLineAddress(address));
        ++speculativeSetGeneration.at(set);
        const auto way = findTagInSetIgnorePermissions(set,
                                                        makeLineAddress(address));
        if (way >= 0)
            speculativeWayGeneration.at(set).at(way) =
                speculativeSetGeneration.at(set);
    }
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::captureSpeculativeLookup(Addr address, Tick ready,
                                      unsigned fragment_bytes)
{
    // LSQ may offer an earlier edge than the array through its access
    // budget. Apply the array latency to both data and instruction lookups.
    ready = std::max(ready, dataFillClock->clockEdge(dataArray.getLatency()));
    const auto set = addressToCacheSet(makeLineAddress(address));
    const unsigned offset = address - makeLineAddress(address);
    panic_if(!fragment_bytes || offset + fragment_bytes > m_block_size,
             "Speculative L1 lookup at %#x of %u bytes must fit within "
             "one %u-byte cache line", address, fragment_bytes, m_block_size);
    auto result = std::make_shared<L1IndexPreparation>(ready, set);
    result->speculative = true;
    result->owner = this;
    result->generation = speculativeSetGeneration.at(set);
    ++cacheMemoryStats.numDataArrayReads;
    return result;
}

bool
CacheMemory::isSpeculativeLookupValid(const L1IndexPreparation &lookup,
                                      Addr address) const
{
    const Addr line = makeLineAddress(address);
    const auto set = addressToCacheSet(line);
    if (!speculativeL1Lookup || !lookup.speculative || lookup.owner != this ||
        lookup.index != set)
        return false;
    if (lookup.retainedAcrossStlbHit && !hasReadableData(line)) {
        // A translated tag miss does not need another data-array read.
        // An existing way without read permission must still be retried.
        return !m_is_instruction_only_cache &&
               findTagInSetIgnorePermissions(set, line) < 0;
    }
    if (lookup.generation == speculativeSetGeneration.at(set))
        return true;
    // Only resident bytes require a matching way generation. A physical
    // absence cannot consume stale data. The controller checks the current
    // tag, TBE and snoop conflict before issuing a miss.
    const auto way = findTagInSetIgnorePermissions(set, line);
    if (way < 0)
        return !m_is_instruction_only_cache;
    return speculativeWayGeneration.at(set).at(way) <= lookup.generation;
}

bool
CacheMemory::isSpeculativeLookupCurrent(const L1IndexPreparation &lookup,
                                        Addr address) const
{
    return isSpeculativeLookupValid(lookup, address) &&
        lookup.readyTick <= curTick();
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::beginInstructionLookup(Addr address, unsigned bytes)
{
    if (!speculativeL1Lookup || !m_is_instruction_only_cache)
        return nullptr;
    const auto cycle = currentDataFillCycle();
    if (lastInstructionLookupCycle == cycle)
        return nullptr;
    lastInstructionLookupCycle = cycle;
    return captureSpeculativeLookup(address, curTick(), bytes);
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::beginDataLookup(Addr address, unsigned access_bytes,
                             unsigned fragment_bytes, uint64_t operation,
                             bool instruction)
{
    if (!speculativeL1Lookup) return nullptr;
    return l1DataService.dataAccess()->beginLookup(address,
        dataFillClock->clockEdge(dataArray.getLatency()),
        currentDataFillCycle(), access_bytes, fragment_bytes, operation,
        instruction);
}

bool
CacheMemory::canReadSnoop()
{
    return !speculativeL1Lookup || l1DataService.dataAccess()->
        readServiceAvailable(64, currentDataFillCycle());
}

void
CacheMemory::recordReadSnoop()
{
    if (speculativeL1Lookup) {
        l1DataService.dataAccess()->noteReadService(64, currentDataFillCycle());
        ++cacheMemoryStats.numDataArrayReads;
    }
}

void
CacheMemory::setL1Permission(AbstractCacheEntry *entry,
                             AccessPermission permission)
{
    assert(entry && lookup(entry->m_Address) == entry);
    if (entry->getPermission() != permission)
        invalidateSpeculativeLookups(entry->m_Address);
    entry->changePermission(permission);
}

void
CacheMemory::setRubySystem(RubySystem* rs)
{
    dataArray.setClockPeriod(rs->clockPeriod());
    tagArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setBlockSize(rs->getBlockSizeBytes());

    if (m_block_size == 0) {
        m_block_size = rs->getBlockSizeBytes();
    }

    m_ruby_system = rs;
}

void
CacheMemory::init()
{
    assert(m_block_size != 0);
    m_cache_num_sets = (m_cache_size / m_cache_assoc) / m_block_size;
    assert(m_cache_num_sets > 1);
    m_cache_num_set_bits = floorLog2(m_cache_num_sets);

    if (m_cache_num_sets * m_cache_assoc * m_block_size != m_cache_size) {
        fatal("Cache size %s is not a multiple of associativity %d * "
              "block size %d\n",
              m_cache_size, m_cache_assoc, m_block_size);
    }

    if ((1 << m_cache_num_set_bits) == m_cache_num_sets) {
        m_is_power_of_2_sets = true;
        assert(m_cache_num_set_bits > 0);
    } else {
        m_is_power_of_2_sets = false;
    }

    m_cache.resize(m_cache_num_sets,
                    std::vector<AbstractCacheEntry*>(m_cache_assoc, nullptr));
    if (speculativeL1Lookup) {
        fatal_if(m_cache_num_sets != 64 || m_block_size != 64 ||
                 m_start_index_bit != 6 || m_index_divisor != 1,
                 "Speculative L1 lookup requires page-offset set indexing");
        speculativeSetGeneration.resize(m_cache_num_sets, 0);
        speculativeWayGeneration.resize(
            m_cache_num_sets, std::vector<uint64_t>(m_cache_assoc, 0));
        if (!m_is_instruction_only_cache) {
            auto *budget = static_cast<L1DataAccessBudget*>(
                l1DataService.dataAccess());
            budget->setLookup([this](Addr address, Tick ready, unsigned bytes) {
                return captureSpeculativeLookup(address, ready, bytes);
            });
        }
    }
    replacement_data.resize(m_cache_num_sets,
                               std::vector<ReplData>(m_cache_assoc, nullptr));
    // instantiate all the replacement_data here
    for (int i = 0; i < m_cache_num_sets; i++) {
        for ( int j = 0; j < m_cache_assoc; j++) {
            replacement_data[i][j] =
                                m_replacementPolicy_ptr->instantiateEntry();
        }
    }
}

CacheMemory::~CacheMemory()
{
    if (m_replacementPolicy_ptr)
        delete m_replacementPolicy_ptr;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            delete m_cache[i][j];
        }
    }
}

// convert a Address to its location in the cache
int64_t
CacheMemory::addressToCacheSet(Addr address) const
{
    assert(address == makeLineAddress(address));
    if (m_index_divisor != 1 || m_index_xor_shift1 || m_index_xor_shift2) {
        const Addr line = llcIndexLine(address >> m_start_index_bit,
                                      m_index_xor_shift1, m_index_xor_shift2);
        return (line / m_index_divisor) %
               m_cache_num_sets;
    }
    if (m_is_power_of_2_sets) {
        return bitSelect(address, m_start_index_bit,
                         m_start_index_bit + m_cache_num_set_bits - 1);
    }
    // Exclude the block offset and any bank-selection bits before indexing.
    return (address >> m_start_index_bit) % m_cache_num_sets;
}

size_t
CacheMemory::addressToSfSet(Addr address) const
{
    assert(address == makeLineAddress(address));
    assert(sfEnabled());
    // Keep the same slice folding/divisor as the data cache, but use the
    // filter's independent set count rather than the data-way geometry.
    const Addr line = llcIndexLine(address >> m_start_index_bit,
                                   m_index_xor_shift1, m_index_xor_shift2);
    return (line / m_index_divisor) % sfSets.size();
}

bool
CacheMemory::sfContains(Addr address) const
{
    if (!sfEnabled())
        return false;
    const auto &set = sfSets[addressToSfSet(address)];
    return std::find(set.begin(), set.end(), address) != set.end();
}

unsigned
CacheMemory::warmupSlots(Addr address, bool snoop) const
{
    if (snoop)
        return sfWays - sfSets[addressToSfSet(address)].size();
    const auto &ways = m_cache[addressToCacheSet(address)];
    return std::count_if(ways.begin(), ways.end(), [](const auto *entry) {
        return !entry || entry->m_Permission == AccessPermission_NotPresent;
    });
}

bool
CacheMemory::sfHasSpace(Addr address) const
{
    if (!sfEnabled())
        return true;
    const auto &set = sfSets[addressToSfSet(address)];
    return set.size() < sfWays ||
        std::find(set.begin(), set.end(), address) != set.end();
}

Addr
CacheMemory::sfVictim(Addr address) const
{
    panic_if(!sfEnabled(), "Cannot select a victim from a disabled snoop filter");
    const auto &set = sfSets[addressToSfSet(address)];
    panic_if(set.size() < sfWays || sfContains(address),
             "Snoop-filter victim requested for a non-full insertion");
    return set.front();
}

void
CacheMemory::sfAllocate(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto old = std::find(set.begin(), set.end(), address);
    if (old != set.end()) {
        set.erase(old);
    } else {
        panic_if(set.size() >= sfWays,
                 "Snoop-filter insertion attempted before victim release");
    }
    set.push_back(address);
}

void
CacheMemory::sfTouch(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto it = std::find(set.begin(), set.end(), address);
    panic_if(it == set.end(), "Touch of missing snoop-filter entry %#x", address);
    set.erase(it);
    set.push_back(address);
}

void
CacheMemory::sfRelease(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto it = std::find(set.begin(), set.end(), address);
    panic_if(it == set.end(), "Release of missing snoop-filter entry %#x", address);
    set.erase(it);
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSet(int64_t cacheSet, Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end())
        if (m_cache[cacheSet][it->second]->m_Permission !=
            AccessPermission_NotPresent)
            return it->second;
    return -1; // Not found
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSetIgnorePermissions(int64_t cacheSet,
                                           Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end())
        return it->second;
    return -1; // Not found
}

// Given an unique cache block identifier (idx): return the valid address
// stored by the cache block.  If the block is invalid/notpresent, the
// function returns the 0 address
Addr
CacheMemory::getAddressAtIdx(int idx) const
{
    Addr tmp(0);

    int set = idx / m_cache_assoc;
    assert(set < m_cache_num_sets);

    int way = idx - set * m_cache_assoc;
    assert (way < m_cache_assoc);

    AbstractCacheEntry* entry = m_cache[set][way];
    if (entry == NULL ||
        entry->m_Permission == AccessPermission_Invalid ||
        entry->m_Permission == AccessPermission_NotPresent) {
        return tmp;
    }
    return entry->m_Address;
}

bool
CacheMemory::tryCacheAccess(Addr address, RubyRequestType type,
                            DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "trying to access address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        if (entry->m_Permission == AccessPermission_Read_Write) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        if ((entry->m_Permission == AccessPermission_Read_Only) &&
            (type == RubyRequestType_LD || type == RubyRequestType_IFETCH)) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        // The line must not be accessible
    }
    DPRINTF(RubyCache, "Do not have permission to access address: %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

bool
CacheMemory::testCacheAccess(Addr address, RubyRequestType type,
                             DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "testing address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        DPRINTF(RubyCache, "have permission for address %#x?: %d\n",
                    address,
                    entry->m_Permission != AccessPermission_NotPresent);
        return entry->m_Permission != AccessPermission_NotPresent;
    }

    DPRINTF(RubyCache, "do not have permission for address %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

// tests to see if an address is present in the cache
bool
CacheMemory::isTagPresent(Addr address) const
{
    const AbstractCacheEntry* const entry = lookup(address);
    if (entry == nullptr) {
        // We didn't find the tag
        DPRINTF(RubyCache, "No tag match for address: %#x\n", address);
        return false;
    }
    DPRINTF(RubyCache, "address: %#x found\n", address);
    return true;
}

// Returns true if there is:
//   a) a tag match on this address or there is
//   b) an unused line in the same cache "way"
bool
CacheMemory::cacheAvail(Addr address) const
{
    assert(address == makeLineAddress(address));

    int64_t cacheSet = addressToCacheSet(address);

    for (int i = 0; i < m_cache_assoc; i++) {
        AbstractCacheEntry* entry = m_cache[cacheSet][i];
        if (entry != NULL) {
            if (entry->m_Address == address ||
                entry->m_Permission == AccessPermission_NotPresent) {
                // Already in the cache or we found an empty entry
                return true;
            }
        } else {
            return true;
        }
    }
    return false;
}

AbstractCacheEntry*
CacheMemory::allocate(Addr address, AbstractCacheEntry *entry)
{
    // TODO(SPR-MSR): If CAT is used, characterize CLOS fill eligibility;
    // changing cache size does not reproduce dynamic masks or existing lines.
    assert(address == makeLineAddress(address));
    assert(!isTagPresent(address));
    assert(cacheAvail(address));
    DPRINTF(RubyCache, "allocating address: %#x\n", address);

    entry->initBlockSize(m_block_size);
    entry->setRubySystem(m_ruby_system);

    // QLRU R2 takes the highest numbered invalid way; other policies
    // retain Ruby's normal first-open allocation.
    int64_t cacheSet = addressToCacheSet(address);
    std::vector<AbstractCacheEntry*> &set = m_cache[cacheSet];
    const auto *qlru = dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(
        m_replacementPolicy_ptr);
    const bool reverse = qlru && qlru->usesLastInvalid();
    for (int offset = 0; offset < m_cache_assoc; offset++) {
        const int i = reverse ? m_cache_assoc - 1 - offset : offset;
        if (!set[i] || set[i]->m_Permission == AccessPermission_NotPresent) {
            if (set[i] && (set[i] != entry)) {
                warn_once("This protocol contains a cache entry handling bug: "
                    "Entries in the cache should never be NotPresent! If\n"
                    "this entry (%#x) is not tracked elsewhere, it will memory "
                    "leak here. Fix your protocol to eliminate these!",
                    address);
            }
            set[i] = entry;  // Init entry
            set[i]->m_Address = address;
            set[i]->m_Permission = AccessPermission_Invalid;
            DPRINTF(RubyCache, "Allocate clearing lock for addr: 0x%x\n",
                    address);
            set[i]->m_locked = -1;
            m_tag_index[address] = i;
            // The selected way now holds a different tag. A pretranslation
            // lookup of the set must not use it without another array grant.
            invalidateSpeculativeLookups(address);
            set[i]->setPosition(cacheSet, i);
            set[i]->replacementData = replacement_data[cacheSet][i];
            set[i]->setLastAccess(curTick());

            // Call reset function here to set initial value for different
            // replacement policies.
            m_replacementPolicy_ptr->reset(entry->replacementData);

            return entry;
        }
    }
    panic("Allocate didn't find an available entry");
}

AbstractCacheEntry*
CacheMemory::lookupDirectory(Addr address)
{
    const auto it = m_directory.find(address);
    return it == m_directory.end() ? nullptr : it->second.get();
}

AbstractCacheEntry*
CacheMemory::allocateDirectory(Addr address, AbstractCacheEntry* entry)
{
    assert(address == makeLineAddress(address));
    assert(entry && !lookupDirectory(address));
    entry->m_Address = address;
    entry->m_Permission = AccessPermission_Invalid;
    entry->setRubySystem(m_ruby_system);
    m_directory.emplace(address, std::unique_ptr<AbstractCacheEntry>(entry));
    return entry;
}

void
CacheMemory::deallocateDirectory(Addr address)
{
    [[maybe_unused]] const auto erased = m_directory.erase(address);
    assert(erased == 1);
}

void
CacheMemory::deallocate(Addr address)
{
    DPRINTF(RubyCache, "deallocating address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    deallocate(entry);
}

void
CacheMemory::deallocate(AbstractCacheEntry *entry)
{
    assert(entry != nullptr);
    invalidateSpeculativeLookups(entry->m_Address);
    m_replacementPolicy_ptr->invalidate(entry->replacementData);
    uint32_t cache_set = entry->getSet();
    uint32_t way = entry->getWay();
    m_tag_index.erase(entry->m_Address);
    delete entry;
    m_cache[cache_set][way] = NULL;
}

void
CacheMemory::flushEntries()
{
    replacedWays.clear();
    for (auto &sets : m_cache) {
        for (auto &entry : sets) {
            if (entry) {
                deallocate(entry);
            }
        }
    }
}

// Returns with the physical address of the conflicting cache line
Addr
CacheMemory::cacheProbe(Addr address) const
{
    assert(address == makeLineAddress(address));
    assert(!cacheAvail(address));

    int64_t cacheSet = addressToCacheSet(address);
    std::vector<ReplaceableEntry*> candidates;
    for (int i = 0; i < m_cache_assoc; i++) {
        candidates.push_back(static_cast<ReplaceableEntry*>(
                                                       m_cache[cacheSet][i]));
    }
    return m_cache[cacheSet][m_replacementPolicy_ptr->
                        getVictim(candidates)->getWay()]->m_Address;
}

Addr
CacheMemory::probeUnlocked(Addr address, const Sequencer &sequencer) const
{
    const Addr victim = cacheProbe(address);
    if (!sequencer.isBlockedLine(victim))
        return victim;

    // A translation needed to finish a locked RMW may map to the same
    // set. PLRU and QLRU require the full set, so only when their choice
    // is pinned, select the oldest unlocked way without touching the set.
    // If all ways are pinned, check_on_cache_probe still stalls the request.
    AbstractCacheEntry *oldest = nullptr;
    for (auto *entry : m_cache[addressToCacheSet(address)]) {
        if (entry && !sequencer.isBlockedLine(entry->m_Address) &&
            (!oldest || entry->getLastAccess() < oldest->getLastAccess()))
            oldest = entry;
    }
    return oldest ? oldest->m_Address : victim;
}

// looks an address up in the cache
AbstractCacheEntry*
CacheMemory::lookup(Addr address)
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// looks an address up in the cache
const AbstractCacheEntry*
CacheMemory::lookup(Addr address) const
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// Sets the most recently used bit for a cache block
void
CacheMemory::setMRU(Addr address)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
    }
}

void
CacheMemory::setMRUOnFill(Addr address)
{
    // QLRU and BIP choose an insertion position at way reservation.
    // Touching again on return would promote even a BIP cold insert.
    // L1D updates its tree when data becomes visible.
    if (dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(
            m_replacementPolicy_ptr) ||
        dynamic_cast<replacement_policy::BIP*>(m_replacementPolicy_ptr)) {
        if (auto *entry = lookup(makeLineAddress(address)))
            entry->setLastAccess(curTick());
    } else {
        setMRU(address);
    }
}

void
CacheMemory::setMRUOnMergedRequest(Addr address)
{
    const auto *qlru = dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(
        m_replacementPolicy_ptr);
    if (qlru && qlru->usesLastInvalid())
        setMRU(address);
}

void
CacheMemory::setMRU(AbstractCacheEntry *entry)
{
    assert(entry != nullptr);
    auto *l1d = dynamic_cast<replacement_policy::LRU3PLRU4*>(
        m_replacementPolicy_ptr);
    if (l1d)
        l1d->touchRead(entry->replacementData,
                       l1DataService.demandReadCount() >= 2);
    else
        m_replacementPolicy_ptr->touch(entry->replacementData);
    entry->setLastAccess(curTick());
}

void
CacheMemory::setMRU(Addr address, int occupancy)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        // m_use_occupancy can decide whether we are using WeightedLRU
        // replacement policy. Depending on different replacement policies,
        // use different touch() function.
        if (m_use_occupancy) {
            static_cast<replacement_policy::WeightedLRU*>(
                m_replacementPolicy_ptr)->touch(
                entry->replacementData, occupancy);
        } else {
            m_replacementPolicy_ptr->touch(entry->replacementData);
        }
        entry->setLastAccess(curTick());
    }
}

int
CacheMemory::getReplacementWeight(int64_t set, int64_t loc)
{
    assert(set < m_cache_num_sets);
    assert(loc < m_cache_assoc);
    int ret = 0;
    if (m_cache[set][loc] != NULL) {
        ret = m_cache[set][loc]->getNumValidBlocks();
        assert(ret >= 0);
    }

    return ret;
}

void
CacheMemory::recordCacheContents(int cntrl, CacheRecorder* tr,
                                 AbstractController *owner) const
{
    uint64_t warmedUpBlocks = 0;
    [[maybe_unused]] uint64_t totalBlocks = (uint64_t)m_cache_num_sets *
                                         (uint64_t)m_cache_assoc;

    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                AccessPermission perm = m_cache[i][j]->m_Permission;
                if (perm != AccessPermission_Invalid &&
                    perm != AccessPermission_NotPresent) {
                    // The controller knows whether a Busy tag is already
                    // data/permission-ready in an FB, or still unavailable.
                    perm = owner->getAccessPermission(m_cache[i][j]->m_Address);
                }
                RubyRequestType request_type = RubyRequestType_NULL;
                if (perm == AccessPermission_Read_Only) {
                    if (m_is_instruction_only_cache) {
                        request_type = RubyRequestType_IFETCH;
                    } else {
                        request_type = RubyRequestType_LD;
                    }
                } else if (perm == AccessPermission_Read_Write) {
                    request_type = RubyRequestType_ST;
                }

                if (request_type != RubyRequestType_NULL) {
                    Tick lastAccessTick;
                    lastAccessTick = m_cache[i][j]->getLastAccess();
                    tr->addRecord(cntrl, m_cache[i][j]->m_Address,
                                  0, request_type, lastAccessTick,
                                  m_cache[i][j]->getDataBlk());
                    warmedUpBlocks++;
                }
            }
        }
    }

    DPRINTF(RubyCacheTrace, "%s: %lli blocks of %lli total blocks"
            "recorded %.2f%% \n", name().c_str(), warmedUpBlocks,
            totalBlocks, (float(warmedUpBlocks) / float(totalBlocks)) * 100.0);
}

void
CacheMemory::print(std::ostream& out) const
{
    out << "Cache dump: " << name() << std::endl;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: " << *m_cache[i][j] << std::endl;
            } else {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: NULL" << std::endl;
            }
        }
    }
}

void
CacheMemory::printData(std::ostream& out) const
{
    out << "printData() not supported" << std::endl;
}

void
CacheMemory::setLocked(Addr address, int context)
{
    DPRINTF(RubyCache, "Setting Lock for addr: %#x to %d\n", address, context);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->setLocked(context);
}

void
CacheMemory::clearLocked(Addr address)
{
    DPRINTF(RubyCache, "Clear Lock for addr: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->clearLocked();
}

void
CacheMemory::clearLockedAll(int context)
{
    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i) {
        std::vector<AbstractCacheEntry*> set = *i;
        for (auto j = set.begin(); j != set.end(); ++j) {
            AbstractCacheEntry *line = *j;
            if (line && line->isLocked(context)) {
                DPRINTF(RubyCache, "Clear Lock for addr: %#x\n",
                    line->m_Address);
                line->clearLocked();
            }
        }
    }
}

bool
CacheMemory::isLocked(Addr address, int context)
{
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    DPRINTF(RubyCache, "Testing Lock for addr: %#llx cur %d con %d\n",
            address, entry->m_locked, context);
    return entry->isLocked(context);
}

CacheMemory::
CacheMemoryStats::CacheMemoryStats(CacheMemory *parent)
    : statistics::Group(parent),
      owner(parent),
      ADD_STAT(numDataArrayReads, "Number of data array reads"),
      ADD_STAT(numDataArrayWrites, "Number of data array writes"),
      ADD_STAT(numTagArrayReads, "Number of tag array reads"),
      ADD_STAT(numTagArrayWrites, "Number of tag array writes"),
      ADD_STAT(numTagArrayStalls, "Number of stalls caused by tag array"),
      ADD_STAT(numDataArrayStalls, "Number of stalls caused by data array"),
      ADD_STAT(numAtomicALUOperations, "Number of atomic ALU operations"),
      ADD_STAT(numAtomicALUArrayStalls, "Number of stalls caused by atomic ALU array"),
      ADD_STAT(fillAllocations, "New cache-line fill transactions allocated"),
      ADD_STAT(upgradeAllocations, "Permission-only write credits acquired"),
      ADD_STAT(upgradeCompletions, "Permission-only write credits released"),
      ADD_STAT(l2OnlyPrepares,
               "Acquire in private L2 while a transient L1D victim blocks installation"),
      ADD_STAT(fillCompletions, "Cache-line fill transactions released"),
      ADD_STAT(fillBlockedRequests, "Fill admissions retried because the budget was full"),
      ADD_STAT(fillOccupancy, "Average number of live fill and upgrade credits"),
      ADD_STAT(l2DemandFillBlockedCycles,
               "Subset of demand rejection cycles at L2 fill allocation"),
      ADD_STAT(dataFillDemandBlockedCycles, "Candidate cycles a demand request waits for data fill-buffer capacity"),
      ADD_STAT(dataFillReadBankWaitCycles, "Cycles with a rejected read waiting on its bank while global fill capacity is available"),
      ADD_STAT(dataFillDemandWaitFullActive, "Whether a previously rejected demand still waits for L1 fill capacity at the snapshot"),
      ADD_STAT(dataFillPrepareOnlyWaitCycles,
               "FB wait cycles added by rejected ownership prepares only"),
      ADD_STAT(dataFillCommittedPrepareCycles,
               "FB cycles charged only after the requesting store retired"),
      ADD_STAT(lockedReadRestarts, "Locked reads restarting after an ownership prepare"),
      ADD_STAT(lockedReadRestartCycles, "Scheduled restart delays after ownership"),
      ADD_STAT(lockedPrepareRefills, "Local L2 fills initiated by a locked prepare"),
      ADD_STAT(dataFillWithPrepareWaitPeriods,
               "Starts of FB wait periods including ownership prepares"),
      ADD_STAT(dataFillDemandReadDepth, "Cycles with 1..16 or >=17 live demand-read fills"),
      ADD_STAT(detachedReadLeaders, "Read fills led by detached LSQ reads"),
      ADD_STAT(detachedReadJoins, "First consumer joins on detached reads"),
      ADD_STAT(detachedReadPending, "Entry-cycles of detached-led read fills"),
      ADD_STAT(detachedOnlyPending, "Detached-led entry-cycles before a join"),
      ADD_STAT(dataFillConsumerDepth, "Depth excluding detached-only reads"),
      ADD_STAT(dataFillReadyEntryCycles, "Integral of data-ready fill entries awaiting L1 installation"),
      ADD_STAT(dataFillCancellations, "Data fill entries released without L1 installation"),
      ADD_STAT(dataFillInstallBlocked, "L1 installation attempts waiting for refill bandwidth"),
      ADD_STAT(dataFillInstallServiceCycles, "Active refill cycles before the last beat"),
      ADD_STAT(l1DataHitReadRequests, "L1 data-hit read requests completed by the controller"),
      ADD_STAT(l1DataFillReadResponses, "Read responses supplied by L1 data fill, including prefetch hints"),
      ADD_STAT(l1OrderedStorePackets, "Committed ordinary store packets published in L1"),
      ADD_STAT(l1OrderedStoreLogicalStores, "Logical stores represented by published committed store packets"),
      ADD_STAT(l1OrderedStoreEnabledBytes, "Enabled bytes in published committed store packets"),
      ADD_STAT(l1FillReadRegistrations, "Read requests newly registered with an L1 data fill"),
      ADD_STAT(l1FillFollowerRegistrations, "New L1 data fill registrations classified as followers"),
      ADD_STAT(l1FillReadSelections, "Registered reads selected for L1 data-fill supply"),
      ADD_STAT(l1FillReadCancellations,
               "Registrations withdrawn before selection, including retries"),
      ADD_STAT(hardwarePrefetchHits, "Private L2 hardware-prefetch hits"),
      ADD_STAT(storePrepareHits, "Private L2 store-prepare ownership hits, also included in RFO hits"),
      ADD_STAT(storePrepareTrueMisses, "Private L2 early store-prepare true misses"),
      ADD_STAT(fillPhysicalColour, "Private L2 fills by guest PA[16:12]"),
      ADD_STAT(fillSetColour, "Private L2 fills by selected page colour"),
      ADD_STAT(modelL1CapacityReplacements, "Readable L1D lines evicted for L1 capacity; excludes empty insertions, explicit eviction, invalidations and L2 victims"),
      ADD_STAT(softwarePrefetchRfo, "Private L2 PREFETCHW ownership lookups"),
      ADD_STAT(modelL1DirtyWritebacks,
               "Locally written L1D capacity victims copied into private L2"),
      ADD_STAT(dirtyStoreVictimRetries,
               "Store victim retries waiting for L1 replacement bandwidth"),
      ADD_STAT(privateReadBankRetries,
               "Private L2 data retries due to line parity contention"),
      ADD_STAT(privateReadBankWaitCycles,
               "Cycles queued after admission at a private L2 bank"),
      ADD_STAT(privateReadIssueWaitCycles,
               "Cycles holding a private read at L1 before victim selection"),
      ADD_STAT(offcoreDataReadDepth,
               "Cycles with 1..16 or >=17 outstanding data reads including prefetches"),
      ADD_STAT(offcoreDemandRfoDepth,
               "Cycles with 1..16 or >=17 outstanding demand ownership requests"),
      ADD_STAT(currentDemandRfos,
               "Unfinished private L2 ownership transactions at the snapshot"),
      ADD_STAT(offcorePrepareRequests, "Store_Prepare ownership transactions sent to the shared hierarchy"),
      ADD_STAT(offcoreSoftwareRfoRequests, "Software-prefetch ownership transactions sent to the shared hierarchy"),
      ADD_STAT(llcCoreReferences, "Accepted shared LLC data lookups by private-cache requestor"),
      ADD_STAT(llcCoreMisses, "Accepted shared LLC data misses by private-cache requestor"),
      ADD_STAT(llcLocalMemoryReads, "Shared LLC line fetches issued to the local memory directory"),
      ADD_STAT(llcLocalMemoryWrites, "Dirty shared LLC lines issued to the local memory directory"),
      ADD_STAT(llcAbsentFlushRequests, "Accepted no-private-copy flushes with no shared directory or LLC data entry"),
      ADD_STAT(UNC_CHA_CLOCKTICKS, statistics::units::Cycle::get(),
               "Clock edges in this home agent's Ruby domain"),
      ADD_STAT(UNC_CHA_CMS_CLOCKTICKS, statistics::units::Cycle::get(),
               "Mesh stop edges in this home agent's Ruby domain"),
      imcWrites(this, "UNC_CHA_IMC_WRITES_COUNT"),
      writeFull(&imcWrites, "FULL", "Complete data lines sent by this home"),
      writePartial(&imcWrites, "PARTIAL", "Masked writes sent by this home"),
      ADD_STAT(htmTransCommitReadSet, "Read set size of a committed "
                                      "transaction"),
      ADD_STAT(htmTransCommitWriteSet, "Write set size of a committed "
                                       "transaction"),
      ADD_STAT(htmTransAbortReadSet, "Read set size of a aborted transaction"),
      ADD_STAT(htmTransAbortWriteSet, "Write set size of a aborted "
                                      "transaction"),
      ADD_STAT(m_demand_hits, "Number of cache demand hits"),
      ADD_STAT(m_demand_misses, "Number of cache demand misses"),
      ADD_STAT(m_demand_accesses, "Number of cache demand accesses",
               m_demand_hits + m_demand_misses),
      ADD_STAT(m_prefetch_hits, "Number of cache prefetch hits"),
      ADD_STAT(m_prefetch_misses, "Number of cache prefetch misses"),
      ADD_STAT(m_prefetch_accesses, "Number of cache prefetch accesses",
               m_prefetch_hits + m_prefetch_misses),
      ADD_STAT(m_accessModeType, "")
{
    llcCoreReferences.init(std::max(1u, owner->llcRequestorCount));
    llcCoreMisses.init(std::max(1u, owner->llcRequestorCount));
    dataFillDemandReadDepth.init(17);
    dataFillConsumerDepth.init(17);
    offcoreDataReadDepth.init(17);
    offcoreDemandRfoDepth.init(17);
    auto ticks = [parent] {
        return parent->m_ruby_system ?
            uint64_t(parent->m_ruby_system->curCycle()) : uint64_t(0);
    };
    UNC_CHA_CLOCKTICKS.functor(ticks);
    UNC_CHA_CMS_CLOCKTICKS.functor(ticks);
    fillPhysicalColour.init(32);
    fillSetColour.init(32);
    numDataArrayReads
        .flags(statistics::nozero);

    numDataArrayWrites
        .flags(statistics::nozero);

    numTagArrayReads
        .flags(statistics::nozero);

    numTagArrayWrites
        .flags(statistics::nozero);

    numTagArrayStalls
        .flags(statistics::nozero);

    numDataArrayStalls
        .flags(statistics::nozero);

    numAtomicALUOperations
        .flags(statistics::nozero);

    numAtomicALUArrayStalls
        .flags(statistics::nozero);

    htmTransCommitReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransCommitWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    m_prefetch_hits
        .flags(statistics::nozero);

    m_prefetch_misses
        .flags(statistics::nozero);

    m_prefetch_accesses
        .flags(statistics::nozero);

    m_accessModeType
        .init(RubyRequestType_NUM)
        .flags(statistics::pdf | statistics::total);

    for (int i = 0; i < RubyAccessMode_NUM; i++) {
        m_accessModeType
            .subname(i, RubyAccessMode_to_string(RubyAccessMode(i)))
            .flags(statistics::nozero)
            ;
    }
}

void
CacheMemory::CacheMemoryStats::preDumpStats()
{
    owner->accountDataFillCycles();
    currentDemandRfos = owner->offcoreDemandRfos;
    dataFillDemandWaitFullActive = owner->demandFillBlocked() ||
        owner->firstAuthorizedPrepare() != MaxTick;
    statistics::Group::preDumpStats();
}

void
CacheMemory::CacheMemoryStats::resetStats()
{
    owner->accountDataFillCycles();
    statistics::Group::resetStats();
}

CacheMemory::L1Pending::L1Pending(CacheMemory *parent)
    : statistics::Group(parent, "L1D_PEND_MISS"), owner(parent),
      ADD_STAT(PENDING, "Live demand-read fills integrated over core cycles"),
      ADD_STAT(PENDING_CYCLES, "Core cycles with a live demand-read fill"),
      ADD_STAT(FB_FULL, "Cycles with a rejected request waiting for an FB"),
      ADD_STAT(FB_FULL_PERIODS, "Rising edges of FB_FULL"),
      ADD_STAT(L2_STALLS, "Core cycles rejecting demand at private L2 admission")
{}

void
CacheMemory::L1Pending::preDumpStats()
{
    owner->accountDataFillCycles();
    statistics::Group::preDumpStats();
}

void
CacheMemory::L1Pending::resetStats()
{
    owner->accountDataFillCycles();
    statistics::Group::resetStats();
}

CacheMemory::L2RequestStats::L2RequestStats(CacheMemory *parent)
    : statistics::Group(parent, "L2_RQSTS"),
      ADD_STAT(ALL_DEMAND_MISS, "Private L2 demand data, code and ownership true misses"),
      ADD_STAT(MISS, "Private L2 classified true misses, including prefetch"),
      ADD_STAT(HIT, "Private L2 classified hits, including prefetch"),
      ADD_STAT(ALL_DEMAND_REFERENCES, "Private L2 classified demand lookups excluding merges"),
      ADD_STAT(ALL_HWPF, "Private L2 classified hardware-prefetch lookups"),
      ADD_STAT(REFERENCES, "Private L2 classified hits and misses including prefetch"),
      ADD_STAT(DEMAND_DATA_RD_HIT, "Cacheable demand data read requests observed hitting the private L2"),
      ADD_STAT(DEMAND_DATA_RD_MISS, "Cacheable demand data read requests observed missing the private L2, excluding merges and upgrades"),
      ADD_STAT(ALL_DEMAND_DATA_RD, "Private L2 consumed demand data and page-table read requests, excluding merges"),
      ADD_STAT(CODE_RD_HIT, "Private L2 instruction read hits"),
      ADD_STAT(CODE_RD_MISS, "Private L2 instruction read true misses"),
      ADD_STAT(ALL_CODE_RD, "Private L2 consumed instruction read requests, excluding merges"),
      ADD_STAT(RFO_HIT, "Private L2 ownership requests satisfied locally"),
      ADD_STAT(RFO_MISS, "Private L2 ownership misses including upgrades, excluding pending merges"),
      ADD_STAT(ALL_RFO, "Private L2 demand and prefetch ownership lookups, including Store_Prepare"),
      ADD_STAT(ALL_CODE_RD_USER, "Code lookups requested at CPL 3"),
      ADD_STAT(ALL_CODE_RD_NONUSER, "Code lookups requested outside CPL 3"),
      ADD_STAT(ALL_CODE_RD_UNKNOWN, "Code lookups with no request privilege"),
      ADD_STAT(SWPF_HIT, "Private L2 software-prefetch hits"),
      ADD_STAT(SWPF_MISS, "Private L2 software-prefetch true misses"),
      ADD_STAT(HWPF_MISS, "Private L2 hardware-prefetch true misses"),
      ADD_STAT(codeMissAddress, "Instruction misses by request VA half"),
      ADD_STAT(pageWalkMiss, "Demand data misses from page table walks")
{
    codeMissAddress.init(3);
    codeMissAddress.subname(0, "lower");
    codeMissAddress.subname(1, "upper");
    codeMissAddress.subname(2, "unknown");
}

CacheMemory::RequestQueueStats::RequestQueueStats(CacheMemory *parent)
    : statistics::Group(parent, "XQ"), owner(parent),
      ADD_STAT(FULL_CYCLES, "Core cycles with no outbound request slot"),
      ADD_STAT(modelFullPeriods, "Entries into the full queue state"),
      ADD_STAT(modelPeak, "Maximum resident outbound requests since reset"),
      ADD_STAT(modelCurrent, "Outbound requests at the observation edge"),
      ADD_STAT(modelEntryCycles, "Outbound request occupancy in core cycles"),
      ADD_STAT(modelEnqueues, "Requests placed on the outbound virtual network"),
      ADD_STAT(modelDequeues, "Requests removed from the outbound queue")
{}

void
CacheMemory::RequestQueueStats::sample()
{
    if (!owner->dataFillClock)
        return;
    const auto now = owner->currentDataFillCycle();
    const auto elapsed = now - last;
    if (full)
        FULL_CYCLES += elapsed;
    modelEntryCycles += depth * elapsed;
    last = now;
}

void
CacheMemory::RequestQueueStats::observe(unsigned level, unsigned capacity)
{
    sample();
    if (level > depth)
        modelEnqueues += level - depth;
    else
        modelDequeues += depth - level;
    depth = level;
    peak = std::max(depth, peak);
    const bool blocked = capacity && depth >= capacity;
    if (blocked && !full)
        ++modelFullPeriods;
    full = blocked;
}

void
CacheMemory::RequestQueueStats::preDumpStats()
{
    sample();
    modelCurrent = depth;
    modelPeak = peak;
}

void
CacheMemory::RequestQueueStats::resetStats()
{
    sample();
    statistics::Group::resetStats();
    peak = depth;
}

CacheMemory::L2LineOutStats::L2LineOutStats(CacheMemory *parent)
    : statistics::Group(parent, "L2_LINES_OUT"),
      ADD_STAT(SILENT, "L2 ways reused without a writeback, including invalid slots"),
      ADD_STAT(NON_SILENT, "Private L2 capacity victims returned to home (E or M)"),
      ADD_STAT(USELESS_HWPF, "Unused L2 hardware-prefetched capacity victims"),
      ADD_STAT(modelCleanWritebacks, "Clean exclusive L2 capacity writebacks"),
      ADD_STAT(modelDirtyWritebacks, "Dirty L2 capacity writebacks"),
      ADD_STAT(modelAllReplacements, "All classified private-L2 capacity victims"),
      ADD_STAT(modelInvalidWays, "Private L2 allocations into previously open slots")
{}

CacheMemory::L2TransStats::L2TransStats(CacheMemory *parent)
    : statistics::Group(parent, "L2_TRANS"),
      ADD_STAT(L2_WB, "Private-L2 capacity victims sent home, including clean exclusive victims")
{}

CacheMemory::CoreSnoopResponseStats::CoreSnoopResponseStats(CacheMemory *parent)
    : statistics::Group(parent, "CORE_SNOOP_RESPONSE"),
      ADD_STAT(MISS, "Stable absent private-cache responses"),
      ADD_STAT(I_HIT_FSE, "Clean private copies invalidated without forwarding data"),
      ADD_STAT(S_HIT_FSE, "Clean private copies retained shared without forwarding data"),
      ADD_STAT(S_FWD_M, "Dirty owner forwards and retains a shared copy"),
      ADD_STAT(I_FWD_M, "Dirty owner forwards and invalidates its copy"),
      ADD_STAT(I_FWD_FE, "Clean owner forwards and invalidates its copy"),
      ADD_STAT(S_FWD_FE, "Clean owner forwards and retains a shared copy"),
      ADD_STAT(modelOther, "Other received snoops without a classified response"),
      ADD_STAT(modelResponses, "All observed private-controller snoop responses"),
      ADD_STAT(dirtyReadL1, "Stable dirty GETS supplied with an L1D copy"),
      ADD_STAT(dirtyReadL2Only, "Stable dirty GETS supplied only from L2"),
      ADD_STAT(dirtyReadWaitCycles, "Sum of dirty L1D GETS queue delays in core cycles")
{}

CacheMemory::OffcoreRequestStats::OffcoreRequestStats(CacheMemory *parent)
    : statistics::Group(parent, "OFFCORE_REQUESTS"), owner(parent),
      ADD_STAT(DEMAND_RFO, "Ownership sends including prepares and PREFETCHW"),
      ADD_STAT(L3_MISS_DEMAND_DATA_RD, "First requester-visible demand L3 miss notices"),
      ADD_STAT(DATA_RD, "Data reads including page walks and private prefetches"),
      ADD_STAT(ALL_REQUESTS, "Outbound reads, RFOs, writebacks, flushes and streams"),
      ADD_STAT(DEMAND_DATA_RD, "Offcore reads acquiring a demand reader, including L2 hardware promotions"),
      ADD_STAT(DEMAND_CODE_RD, "Private-L2 demand instruction-fetch transactions sent to the shared hierarchy; excludes instruction prefetch"),
      ADD_STAT(trackedDataAndWalk, "Private-L2 demand data-read and page-walk transactions sent to the shared hierarchy; excludes prefetch"),
      ADD_STAT(trackedDataAndWalkResponses, "Completed tracked private-L2 demand-data and page-walk transactions"),
      ADD_STAT(modelPromotedReads, "L2 hardware reads acquiring their first demand reader"),
      ADD_STAT(modelPromotedResponses, "L2 hardware responses reclassified as demand"),
      ADD_STAT(modelDemandReadLatency, "Demand wait to private response, 16-cycle bins, last >=1024")
{
    modelDemandReadLatency.init(65);
}

void
CacheMemory::OffcoreRequestStats::preDumpStats()
{
    owner->accountDataFillCycles();
    owner->sampleReadMisses();
    statistics::Group::preDumpStats();
}

CacheMemory::OffcoreOutstandingStats::OffcoreOutstandingStats(CacheMemory *parent)
    : statistics::Group(parent, "OFFCORE_REQUESTS_OUTSTANDING"), owner(parent),
      ADD_STAT(DEMAND_DATA_RD, "Demand data-read transaction occupancy in originating core cycles"),
      ADD_STAT(CYCLES_WITH_DEMAND_DATA_RD, "Originating core cycles with at least one demand data-read transaction outstanding"),
      ADD_STAT(CYCLES_WITH_DEMAND_RFO, "Core cycles with an outstanding ownership request"),
      ADD_STAT(DATA_RD, "Data-read, page-walk and prefetch occupancy"),
      ADD_STAT(CYCLES_WITH_DATA_RD, "Cycles with any data read outstanding"),
      ADD_STAT(L3_MISS_DEMAND_DATA_RD, "Demand data cycles after estimated L3 miss indication at the originating core"),
      ADD_STAT(modelHomeMissPending, "Demand data cycles from home memory dispatch or join to the private response"),
      ADD_STAT(currentDemandDataReads, "Demand data-read transactions outstanding at the snapshot"),
      ADD_STAT(DEMAND_CODE_RD, "Demand instruction-fetch occupancy in originating core cycles; excludes instruction prefetch"),
      ADD_STAT(CYCLES_WITH_DEMAND_CODE_RD, "Originating core cycles with a demand instruction-fetch transaction outstanding"),
      ADD_STAT(currentDemandCodeReads, "Demand instruction-fetch transactions outstanding at the snapshot"),
      ADD_STAT(modelDataAndWalk, "Demand-data and page-walk transaction occupancy in originating core cycles; excludes prefetch"),
      ADD_STAT(modelCyclesWithDataAndWalk, "Originating core cycles with a demand-data or page-walk transaction outstanding; excludes prefetch"),
      ADD_STAT(currentDataAndWalk, "Demand-data and page-walk transactions outstanding at the snapshot")
{}

void
CacheMemory::OffcoreOutstandingStats::preDumpStats()
{
    owner->accountDataFillCycles();
    owner->sampleReadMisses();
    currentDemandDataReads = owner->offcoreDemandDataReads;
    currentDemandCodeReads = owner->offcoreDemandCodeReads;
    currentDataAndWalk = owner->offcoreDataAndWalkReads;
    statistics::Group::preDumpStats();
}

void
CacheMemory::OffcoreOutstandingStats::resetStats()
{
    owner->accountDataFillCycles();
    owner->sampleReadMisses();
    statistics::Group::resetStats();
}

CacheMemory::OffcoreOcrStats::DemandDataStats::DemandDataStats(statistics::Group *parent)
    : statistics::Group(parent, "DEMAND_DATA_RD"),
      ADD_STAT(ANY_RESPONSE, "Responses to outgoing demand data-read transactions"),
      ADD_STAT(LOCAL_DRAM, "Demand data-read responses supplied by the modeled local memory"),
      ADD_STAT(L3_HIT, "Demand data-read responses supplied by the LLC or a same-socket private peer"),
      ADD_STAT(L3_MISS, "Demand data-read responses supplied by modeled local memory"),
      ADD_STAT(unknownResponse, "Demand data-read responses without a classified socket source"),
      ADD_STAT(peerResponse, "Demand data-read responses supplied directly by a private peer"),
      ADD_STAT(invalidatedResponse, "Demand data-read responses discarded after invalidation"),
      ADD_STAT(llcLookupHit, "Demand data-read responses with a confirmed LLC data-array hit"),
      ADD_STAT(llcLookupMiss, "Demand data-read responses with a confirmed LLC data-array miss"),
      ADD_STAT(llcLookupUnknown, "Demand data-read responses without a confirmed LLC data-array outcome"),
      ADD_STAT(llcLookupForwarded, "Peer read without an LLC data-array outcome"),
      snoopHitWithFwd(this, "L3_HIT.SNOOP_HIT_WITH_FWD", "Responses forwarded by a clean private peer"),
      snoopHitm(this, "L3_HIT.SNOOP_HITM", "Responses forwarded by a dirty private peer"),
      snoopHitNoFwd(this, "L3_HIT.SNOOP_HIT_NO_FWD", "LLC data checked by a clean owner"),
      ADD_STAT(modelFirstLineMemory, "Local memory supplies a first observed line request"),
      ADD_STAT(modelPriorDataMemory, "Local memory supplies a line with an earlier data return"),
      ADD_STAT(modelNoPriorDataMemory, "Repeated line request without prior classified data"),
      ADD_STAT(modelFirstLineHit, "First observed request supplied by the LLC or a peer")
{}

CacheMemory::OffcoreOcrStats::DemandCodeStats::DemandCodeStats(statistics::Group *parent)
    : statistics::Group(parent, "DEMAND_CODE_RD"),
      ADD_STAT(ANY_RESPONSE, "Responses to outgoing demand instruction fetches; excludes instruction prefetch"),
      ADD_STAT(LOCAL_DRAM, "Demand instruction-fetch responses supplied by modeled local memory"),
      ADD_STAT(L3_HIT, "Demand instruction-fetch responses supplied by LLC or a same-socket private peer"),
      ADD_STAT(L3_MISS, "Demand instruction-fetch responses supplied by modeled local memory"),
      ADD_STAT(unknownResponse, "Demand instruction-fetch responses without a classified socket source"),
      ADD_STAT(peerResponse, "Demand instruction-fetch responses supplied by a private peer"),
      ADD_STAT(invalidatedResponse, "Demand instruction-fetch responses discarded after invalidation"),
      snoopHitm(this, "L3_HIT.SNOOP_HITM", "Instruction bytes from a dirty owner")
{}

CacheMemory::OffcoreOcrStats::DemandRfoStats::DemandRfoStats(statistics::Group *parent)
    : statistics::Group(parent, "DEMAND_RFO"),
      ADD_STAT(ANY_RESPONSE, "Completed private-L2 ownership transactions, including permission-only completion"),
      ADD_STAT(LOCAL_DRAM, "Ownership responses supplied by modeled local memory"),
      ADD_STAT(L3_HIT, "Ownership responses with LLC or peer data, or a confirmed stable clean sharer"),
      ADD_STAT(L3_MISS, "Ownership data responses supplied by modeled local memory"),
      ADD_STAT(unknownResponse, "Ownership completions without a classified source or confirmed permission-only grant"),
      ADD_STAT(noDataResponse, "Ownership completions without an observed data response"),
      ADD_STAT(peerResponse, "Ownership data responses supplied by a private peer"),
      ADD_STAT(grantOnly, "Completed upgrades with neither data nor a stable shared snoop hit"),
      ADD_STAT(llcLookupHit, "Ownership data responses recording an LLC data-array hit"),
      ADD_STAT(llcLookupMiss, "Ownership data responses recording an LLC data-array miss"),
      ADD_STAT(llcLookupUnknown, "Ownership completions without a classified LLC lookup"),
      ADD_STAT(llcLookupForwarded, "Peer ownership data without an LLC data-array outcome"),
      ADD_STAT(llcLookupUpgrade, "Completed upgrades with no data returned or LLC data-array outcome"),
      snoopHitm(this, "L3_HIT.SNOOP_HITM", "Ownership data responses supplied by a dirty private peer"),
      ADD_STAT(modelSnoopHitNoFwd, "Completed ownership transactions with at least one stable clean private sharer invalidated without forwarding data")
{}

CacheMemory::OffcoreOcrStats::ReadsToCoreStats::ReadsToCoreStats(
        statistics::Group *parent)
    : statistics::Group(parent, "READS_TO_CORE"),
      ADD_STAT(ANY_RESPONSE, "Read, instruction and ownership responses"),
      ADD_STAT(LOCAL_DRAM, "Reads supplied from local DRAM"),
      ADD_STAT(L3_HIT, "Reads supplied by local LLC or peer"),
      ADD_STAT(L3_MISS, "Reads supplied from outside the local cache hierarchy"),
      snoopHitWithFwd(this, "L3_HIT.SNOOP_HIT_WITH_FWD", "Clean private forwarding"),
      snoopHitm(this, "L3_HIT.SNOOP_HITM", "Modified private forwarding"),
      snoopHitNoFwd(this, "L3_HIT.SNOOP_HIT_NO_FWD", "Positive snoop without forwarding"),
      ADD_STAT(unknownResponse, "Unclassified read responses including plain grants"),
      ADD_STAT(prefetchResponses, "Private prefetch read responses")
{}

void
CacheMemory::OffcoreOcrStats::ReadsToCoreStats::complete(
        int source, bool dirty, bool checked)
{
    ++ANY_RESPONSE;
    if (source == 3) {
        ++LOCAL_DRAM;
        ++L3_MISS;
    } else if (source == 2 || source == 4 || checked) {
        ++L3_HIT;
        if (source == 4)
            ++(dirty ? snoopHitm : snoopHitWithFwd);
        else if (checked)
            ++snoopHitNoFwd;
    } else {
        ++unknownResponse;
    }
}

CacheMemory::OffcoreOcrStats::OffcoreOcrStats(CacheMemory *parent)
    : statistics::Group(parent, "OCR"), demandData(this), demandCode(this),
      demandRfo(this), reads(this),
      l1Hardware(this, "HWPF_L1D"), l2Hardware(this, "HWPF_L2"),
      l1Response(&l1Hardware, "ANY_RESPONSE", "L1 hardware read responses"),
      l2Response(&l2Hardware, "ANY_RESPONSE", "L2 hardware read responses"),
      streaming(this, "STREAMING_WR"), modified(this, "MODIFIED_WRITE"),
      rfoToCore(this, "RFO_TO_CORE"), writeEstimate(this, "WRITE_ESTIMATE"),
      streamAny(&streaming, "ANY_RESPONSE", "Streaming publication responses"),
      streamHit(&streaming, "L3_HIT", "Stream hit in local LLC or SF"),
      streamMiss(&streaming, "L3_MISS", "Stream absent from LLC and SF"),
      modifiedAny(&modified, "ANY_RESPONSE", "Dirty victim and streaming acknowledgments"),
      rfoHitM(&rfoToCore, "L3_HIT_M", "RFO data supplied by a modified home copy"),
      writeMemory(&writeEstimate, "MEMORY", "Clean/missing RFO and streaming responses")
{}

CacheMemory::ChaRequestStats::ChaRequestStats(CacheMemory *parent)
    : statistics::Group(parent, "UNC_CHA_REQUESTS"),
      ADD_STAT(READS, "Data-bearing requests sent to the memory directory"),
      ADD_STAT(WRITES, "Dirty victim, streaming and snoop data admissions"),
      ADD_STAT(READS_LOCAL, "Local CPU requests absent from the modeled SF and LLC when issued to the memory directory"),
      ADD_STAT(dataRead, "SF/LLC-absent data read requests sent downstream"),
      ADD_STAT(codeRead, "SF/LLC-absent instruction read requests sent downstream"),
      ADD_STAT(ownershipRead, "SF/LLC-absent data-bearing ownership reads sent downstream"),
      ADD_STAT(WRITES_LOCAL, "Local dirty victims, streams and modified snoop responses"),
      ADD_STAT(writeVictim, "Dirty private victims or flush data accepted at the home"),
      ADD_STAT(writeStream, "Streaming writes admitted by the home"),
      ADD_STAT(writeSnoop, "Dirty private snoop data consumed at the home"),
      ADD_STAT(unclassifiedUpgrade, "Original permission upgrades with no home metadata; not counted as data reads"),
      ADD_STAT(ntAbsent, "Streams admitted without a directory record"),
      ADD_STAT(ntShared, "Streams admitted with shared copies"),
      ADD_STAT(ntHome, "Streams admitted with home ownership"),
      ADD_STAT(ntLocalRecall, "Streams recalling the requesting core"),
      ADD_STAT(ntRemoteRecall, "Streams recalling a different core"),
      ADD_STAT(ntInvTargets, "Invalidation targets excluding the writer"),
      ADD_STAT(ntWritebackBlocked, "Stream requests parked behind same-line writeback"),
      ADD_STAT(ntWritebacks, "Streaming writebacks acknowledged by memory"),
      ADD_STAT(ntFull, "Full streaming writes published at this home"),
      ADD_STAT(ntPartial, "Masked streaming writes published at this home"),
      ADD_STAT(ntReadMerge, "Masked writes requiring memory data"),
      ADD_STAT(ntOwnerMerge, "Masked writes requiring owner data"),
      ADD_STAT(ntPublishCycles, statistics::units::Cycle::get(),
               "Home cycles from admission to streaming publication"),
      ADD_STAT(ntWritebackCycles, statistics::units::Cycle::get(),
               "Home cycles from streaming publication to memory ack")
{}

CacheMemory::ChaLookupStats::ChaLookupStats(CacheMemory *parent)
    : statistics::Group(parent, "UNC_CHA_LLC_LOOKUP"),
      ADD_STAT(ALL,
               "LLC and snoop filter probes admitted at the local CPU home"),
      ADD_STAT(MISS_ALL,
               "Lookups absent from both the data tags and the snoop filter"),
      ADD_STAT(LOCALLY_HOMED_ADDRESS,
               "Probes to memory homed on the modeled socket"),
      ADD_STAT(DATA_RD,
               "Data and page table read lookups including software and hardware prefetches"),
      ADD_STAT(LOCAL_DATA_RD,
               "Data read probes originating on this socket"),
      ADD_STAT(LOCAL_DMND_DATA_RD,
               "Demand data and page table lookups from the local socket"),
      ADD_STAT(LOCAL_PF_DATA_RD,
               "Local software or hardware data prefetch lookups"),
      ADD_STAT(DATA_READ_ALL,
               "Data reads from all requesters reaching the home"),
      ADD_STAT(DATA_READ_LOCAL,
               "Data read lookups to locally homed memory"),
      ADD_STAT(DATA_READ_MISS,
               "Data reads missing both the data tags and the snoop filter"),
      ADD_STAT(RFO,
               "Lookups for ownership, including upgrades and write prefetches"),
      ADD_STAT(RFO_LOCAL,
               "Ownership probes for locally homed memory"),
      ADD_STAT(LOCAL_RFO,
               "Ownership probes originating on this socket"),
      ADD_STAT(LOCAL_DMND_RFO,
               "Store and upgrade probes from this socket"),
      ADD_STAT(LOCAL_PF_RFO,
               "Write prefetch probes from this socket"),
      ADD_STAT(CODE,
               "Instruction read probes at the home"),
      ADD_STAT(LOCAL_CODE,
               "Instruction read probes from local cores"),
      ADD_STAT(LOCAL_DMND_CODE,
               "Demand instruction read probes from local cores"),
      ADD_STAT(FLUSH_INV,
               "Flush and streaming invalidate probes at the home"),
      ADD_STAT(LOCAL_FLUSH_INV,
               "Local flush and streaming invalidate probes"),
      ADD_STAT(LOCAL_PF,
               "Local read and write prefetch probes"),
      ADD_STAT(WRITE_LOCAL,
               "Victim probes for locally homed lines")
{}

CacheMemory::ChaVictimStats::ChaVictimStats(CacheMemory *parent)
    : statistics::Group(parent, "UNC_CHA_LLC_VICTIMS"),
      ADD_STAT(LOCAL_ALL,
               "Valid line evictions for a data fill to locally homed memory"),
      ADD_STAT(LOCAL_M,
               "Modified home lines evicted by a local fill"),
      ADD_STAT(LOCAL_E,
               "Clean exclusive home lines evicted by a local fill"),
      ADD_STAT(LOCAL_S,
               "Clean shared home lines evicted by a local fill"),
      ADD_STAT(M_STATE,
               "Evictions of modified data for a fill"),
      ADD_STAT(E_STATE,
               "Evictions of clean exclusive data for a fill"),
      ADD_STAT(S_STATE,
               "Evictions of clean shared data for a fill")
{}

CacheMemory::TorEvents::TorEvents(CacheMemory *parent, const char *name)
    : statistics::Group(parent, name), owner(parent),
      ADD_STAT(IA, "Requests admitted at this modeled home"),
      ADD_STAT(IA_MISS, "Requests missing both LLC and snoop filter"),
      ADD_STAT(IA_HIT, "Requests hitting the LLC or snoop filter"),
      ADD_STAT(IA_WBMTOI, "Modified private evictions"),
      ADD_STAT(IA_WBEFTOI, "Clean private evictions"),
      ADD_STAT(IA_WBEFTOE, "Clean instruction returns"),
      ADD_STAT(IA_DRD, "Demand data reads"),
      ADD_STAT(IA_CRD, "Instruction reads"),
      ADD_STAT(IA_RFO, "Ownership reads including PREFETCHW"),
      ADD_STAT(IA_DRDPTE, "Page-walker reads"),
      ADD_STAT(IA_HIT_DRD, "Data reads hitting the SF or LLC"),
      ADD_STAT(IA_HIT_CRD, "Code reads hitting the SF or LLC"),
      ADD_STAT(IA_HIT_RFO, "Ownership reads hitting the SF or LLC"),
      ADD_STAT(IA_HIT_DRDPTE, "Page-walker reads hitting the SF or LLC"),
      ADD_STAT(IA_MISS_DRD, "Data reads missing both SF and LLC"),
      ADD_STAT(IA_MISS_CRD, "Code reads missing both SF and LLC"),
      ADD_STAT(IA_MISS_RFO, "Ownership reads missing both SF and LLC"),
      ADD_STAT(IA_MISS_DRDPTE, "Page-walker reads missing both SF and LLC"),
      ADD_STAT(IA_CLFLUSH, "Line flushes initiated by the core"),
      ADD_STAT(IA_WCIL, "Partial streaming writes"),
      ADD_STAT(IA_WCILF, "Full-line streaming writes"),
      ADD_STAT(IA_MISS_WCIL, "Partial stream misses"),
      ADD_STAT(IA_MISS_WCILF, "Full stream misses"),
      ADD_STAT(IA_MISS_DRD_LOCAL, "Data misses routed to local memory"),
      ADD_STAT(IA_MISS_CRD_LOCAL, "Code misses routed to local memory"),
      ADD_STAT(IA_MISS_RFO_LOCAL, "Ownership misses routed to local memory"),
      ADD_STAT(IA_MISS_DRD_DDR, "Data misses targeting DDR"),
      ADD_STAT(IA_MISS_DRD_LOCAL_DDR, "Data misses targeting local DDR"),
      ADD_STAT(IA_MISS_WCIL_DDR, "Partial stream misses targeting DDR"),
      ADD_STAT(IA_MISS_WCILF_DDR, "Full stream misses targeting DDR"),
      ADD_STAT(IA_MISS_LOCAL_WCIL_DDR, "Partial stream misses to local DDR"),
      ADD_STAT(IA_MISS_LOCAL_WCILF_DDR, "Full stream misses to local DDR")
{}

void
CacheMemory::TorEvents::add(HomeOp op, bool miss, uint64_t amount)
{
    IA += amount;
    (miss ? IA_MISS : IA_HIT) += amount;
    const bool ddr = miss && owner->homeLocalDDR;
    switch (op) {
      case HomeOp::Data:
        IA_DRD += amount;
        (miss ? IA_MISS_DRD : IA_HIT_DRD) += amount;
        if (ddr) {
            IA_MISS_DRD_LOCAL += amount;
            IA_MISS_DRD_DDR += amount;
            IA_MISS_DRD_LOCAL_DDR += amount;
        }
        break;
      case HomeOp::Code:
        IA_CRD += amount;
        (miss ? IA_MISS_CRD : IA_HIT_CRD) += amount;
        if (ddr) IA_MISS_CRD_LOCAL += amount;
        break;
      case HomeOp::Ownership:
      case HomeOp::PrefetchW:
        IA_RFO += amount;
        (miss ? IA_MISS_RFO : IA_HIT_RFO) += amount;
        if (ddr) IA_MISS_RFO_LOCAL += amount;
        break;
      case HomeOp::PageWalk:
        IA_DRDPTE += amount;
        (miss ? IA_MISS_DRDPTE : IA_HIT_DRDPTE) += amount;
        break;
      case HomeOp::Flush:
        IA_CLFLUSH += amount;
        break;
      case HomeOp::FullStream:
        IA_WCILF += amount;
        if (miss) IA_MISS_WCILF += amount;
        if (ddr) {
            IA_MISS_WCILF_DDR += amount;
            IA_MISS_LOCAL_WCILF_DDR += amount;
        }
        break;
      case HomeOp::PartialStream:
        IA_WCIL += amount;
        if (miss) IA_MISS_WCIL += amount;
        if (ddr) {
            IA_MISS_WCIL_DDR += amount;
            IA_MISS_LOCAL_WCIL_DDR += amount;
        }
        break;
      case HomeOp::ModifiedWB:
        IA_WBMTOI += amount;
        break;
      case HomeOp::CleanWB:
        IA_WBEFTOI += amount;
        break;
      case HomeOp::CodeWB:
        IA_WBEFTOE += amount;
        break;
      case HomeOp::Other:
        break;
    }
}

CacheMemory::ChaTorInsertStats::ChaTorInsertStats(CacheMemory *parent)
    : TorEvents(parent, "UNC_CHA_TOR_INSERTS"),
      ADD_STAT(modelWorkerIA, "IA admissions from private requesters 1..N"),
      ADD_STAT(modelWorkerIAMiss, "IA misses from private requesters 1..N"),
      ADD_STAT(modelWorkerIAData, "DRD from private requesters 1..N"),
      ADD_STAT(modelWorkerIAMissData, "DRD misses from private requesters 1..N"),
      ADD_STAT(modelWorkerIACode, "CRD from private requesters 1..N"),
      ADD_STAT(modelWorkerIAMissCode, "CRD misses from private requesters 1..N"),
      ADD_STAT(modelWorkerIARfo, "RFO from private requesters 1..N"),
      ADD_STAT(modelWorkerIAMissRfo, "RFO misses from private requesters 1..N"),
      ADD_STAT(modelWorkerIAPte, "DRDPTE from private requesters 1..N"),
      ADD_STAT(modelWorkerIAMissPte, "DRDPTE misses from private requesters 1..N"),
      ADD_STAT(modelWorkerIAModifiedWB, "WBMTOI from private requesters 1..N"),
      ADD_STAT(modelWorkerIACleanWB, "WBEFTOI from private requesters 1..N"),
      ADD_STAT(modelWorkerIACodeWB, "WBEFTOE from private requesters 1..N"),
      ADD_STAT(modelAllCompletions, "Home admissions released, including writebacks"),
      ADD_STAT(modelMerged, "Admissions joining a busy home line"),
      ADD_STAT(modelWBCompletions, "Writeback acknowledgements released to the network"),
      ADD_STAT(modelBypassClean, "Exclusive clean returns released without an LLC way"),
      ADD_STAT(modelBypassDirty, "Modified returns written directly to local memory"),
      ADD_STAT(modelPrefetchwInserts, "PREFETCHW ownership requests within the tracked RFO subset"),
      ADD_STAT(modelCompletions, "Tracked demand-data home transactions completed"),
      ADD_STAT(modelCodeCompletions, "Tracked instruction-read home transactions completed"),
      ADD_STAT(modelRfoCompletions, "Tracked ownership home transactions completed, including PREFETCHW"),
      ADD_STAT(modelPrefetchwCompletions, "Tracked PREFETCHW home transactions completed")
{}

CacheMemory::ChaTorOccupancyStats::ChaTorOccupancyStats(CacheMemory *parent)
    : TorEvents(parent, "UNC_CHA_TOR_OCCUPANCY"),
      ADD_STAT(modelPrefetchwOccupancy, "PREFETCHW ownership subset of modeled RFO occupancy"),
      ADD_STAT(modelDataGrantPending,
               "Exclusive demand-read home cycles after TBE release until unblock"),
      ADD_STAT(modelRfoGrantPending,
               "Ownership home cycles after TBE release until unblock"),
      ADD_STAT(modelCurrent, "Tracked NP-state demand-data home transactions at the snapshot"),
      ADD_STAT(modelCurrentCode, "Tracked instruction-read home transactions at the snapshot"),
      ADD_STAT(modelCurrentRfo, "Tracked ownership home transactions at the snapshot, including PREFETCHW"),
      ADD_STAT(modelCurrentPrefetchw, "Tracked PREFETCHW home transactions at the snapshot"),
      ADD_STAT(modelCurrentAll, "All active home admissions"),
      ADD_STAT(modelCurrentWB, "Accepted private victims awaiting acknowledgement"),
      ADD_STAT(modelLookupCycles, "Home transaction cycles before a destination is chosen"),
      ADD_STAT(modelPeerCycles, "Home transaction cycles waiting for a peer or sharers"),
      ADD_STAT(modelMemoryCycles, "Home transaction cycles waiting for memory"),
      ADD_STAT(modelGrantCycles, "Home transaction cycles waiting for grant acknowledgement"),
      ADD_STAT(modelWritebackCycles, "Home transaction cycles processing a private eviction")
{}

void
CacheMemory::ChaTorOccupancyStats::preDumpStats()
{
    unsigned data = 0, code = 0, ownership = 0, prefetch = 0;
    unsigned all = 0, wb = 0;
    if (owner->m_ruby_system)
        owner->homeTransactions.sample(
            uint64_t(owner->m_ruby_system->curCycle()),
            [&](const HomeRequest &r, uint64_t n) {
                owner->accountHome(r, n);
                ++all;
                wb += r.phase == HomePhase::Writeback;
                if (!r.miss) return;
                data += r.op == HomeOp::Data;
                code += r.op == HomeOp::Code;
                ownership += r.op == HomeOp::Ownership;
                prefetch += r.op == HomeOp::PrefetchW;
            });
    modelCurrent = data;
    modelCurrentCode = code;
    modelCurrentRfo = ownership + prefetch;
    modelCurrentPrefetchw = prefetch;
    modelCurrentAll = all;
    modelCurrentWB = wb;
    statistics::Group::preDumpStats();
}

void
CacheMemory::ChaTorOccupancyStats::resetStats()
{
    // Retain all live requests, restarting each interval at this edge.
    if (owner->m_ruby_system)
        owner->homeTransactions.sample(
            uint64_t(owner->m_ruby_system->curCycle()),
            [](const HomeRequest &, uint64_t) {});
    statistics::Group::resetStats();
}

// assumption: SLICC generated files will only call this function
// once **all** resources are granted
void
CacheMemory::recordRequestType(CacheRequestType requestType, Addr addr)
{
    DPRINTF(RubyStats, "Recorded statistic: %s\n",
            CacheRequestType_to_string(requestType));
    switch(requestType) {
    case CacheRequestType_DataArrayRead:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayReads++;
        return;
    case CacheRequestType_DataArrayWrite:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayWrites++;
        return;
    case CacheRequestType_TagArrayRead:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayReads++;
        return;
    case CacheRequestType_TagArrayWrite:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayWrites++;
        return;
    case CacheRequestType_AtomicALUOperation:
        if (m_resource_stalls)
            atomicALUArray.reserve(addr);
        cacheMemoryStats.numAtomicALUOperations++;
        return;
    default:
        warn("CacheMemory access_type not found: %s",
             CacheRequestType_to_string(requestType));
    }
}

bool
CacheMemory::checkResourceAvailable(CacheResourceType res, Addr addr)
{
    if (!m_resource_stalls) {
        return true;
    }

    if (res == CacheResourceType_TagArray) {
        if (tagArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Tag array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numTagArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_DataArray) {
        if (dataArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Data array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numDataArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_AtomicALUArray) {
        if (atomicALUArray.tryAccess(addr)) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Atomic ALU array stall on addr %#x in line address %#x\n",
                    addr, makeLineAddress(addr));
            cacheMemoryStats.numAtomicALUArrayStalls++;
            return false;
        }
    } else {
        panic("Unrecognized cache resource type.");
    }
}

bool
CacheMemory::isBlockInvalid(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission == AccessPermission_Invalid);
}

bool
CacheMemory::isBlockNotBusy(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission != AccessPermission_Busy);
}

/* hardware transactional memory */

void
CacheMemory::htmAbortTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;

            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                if (line->getInHtmWriteSet()) {
                    line->invalidateEntry();
                }
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
            }
        }
    }

    cacheMemoryStats.htmTransAbortReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransAbortWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmAbortTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::htmCommitTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;
            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
             }
        }
    }

    cacheMemoryStats.htmTransCommitReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransCommitWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmCommitTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::profileDemandHit()
{
    cacheMemoryStats.m_demand_hits++;
}

void
CacheMemory::profileDemandMiss()
{
    cacheMemoryStats.m_demand_misses++;
}

void
CacheMemory::profileLlcLookup(int requestor, bool miss)
{
    if (requestor < 0 || unsigned(requestor) >= llcRequestorCount)
        return;
    ++cacheMemoryStats.llcCoreReferences[requestor];
    if (miss)
        ++cacheMemoryStats.llcCoreMisses[requestor];
}

void
CacheMemory::profileLlcReadRequest()
{
    ++cacheMemoryStats.llcLocalMemoryReads;
}

void
CacheMemory::profileLlcWriteRequest(bool partial)
{
    ++cacheMemoryStats.llcLocalMemoryWrites;
    ++(partial ? cacheMemoryStats.writePartial : cacheMemoryStats.writeFull);
}

void
CacheMemory::profileLlcAbsentFlush()
{
    ++cacheMemoryStats.llcAbsentFlushRequests;
}

void
CacheMemory::profileStreamShared(int targets)
{
    ++chaRequestStats.ntShared;
    chaRequestStats.ntInvTargets += targets;
}

void
CacheMemory::profileStreamRecall(bool local, bool partial)
{
    if (partial)
        ++chaRequestStats.ntOwnerMerge;
    ++(local ? chaRequestStats.ntLocalRecall : chaRequestStats.ntRemoteRecall);
}

void
CacheMemory::profileStreamPublish(Cycles elapsed, bool full, bool fetched)
{
    ++(full ? chaRequestStats.ntFull : chaRequestStats.ntPartial);
    if (fetched)
        ++chaRequestStats.ntReadMerge;
    chaRequestStats.ntPublishCycles += elapsed;
}

Tick
CacheMemory::streamReturnDelay(RequestPtr request) const
{
    const auto stream = request->getExtension<StreamingStore>();
    panic_if(!stream || !stream->drain, "Lost streaming store obligation");
    return stream->returnDelay;
}

void
CacheMemory::finishStreamWriteback(RequestPtr request, Cycles elapsed, Tick visible)
{
    const auto stream = request->getExtension<StreamingStore>();
    stream->drain->acknowledge(visible + stream->returnDelay);
    ++chaRequestStats.ntWritebacks;
    chaRequestStats.ntWritebackCycles += elapsed;
}

void
CacheMemory::ChaTorInsertStats::insert(int sender, HomeOp op, bool miss)
{
    add(op, miss, 1);
    // The SPR board assigns private controller 0 to the housekeeping CPU.
    // Preserve the socket counters, including its traffic, for unfiltered PMU.
    if (sender <= 0)
        return;
    ++modelWorkerIA;
    if (miss)
        ++modelWorkerIAMiss;
    switch (op) {
      case HomeOp::Data:
        ++modelWorkerIAData;
        if (miss) ++modelWorkerIAMissData;
        break;
      case HomeOp::Code:
        ++modelWorkerIACode;
        if (miss) ++modelWorkerIAMissCode;
        break;
      case HomeOp::Ownership:
      case HomeOp::PrefetchW:
        ++modelWorkerIARfo;
        if (miss) ++modelWorkerIAMissRfo;
        break;
      case HomeOp::PageWalk:
        ++modelWorkerIAPte;
        if (miss) ++modelWorkerIAMissPte;
        break;
      case HomeOp::ModifiedWB:
        ++modelWorkerIAModifiedWB;
        break;
      case HomeOp::CleanWB:
        ++modelWorkerIACleanWB;
        break;
      case HomeOp::CodeWB:
        ++modelWorkerIACodeWB;
        break;
      case HomeOp::Other:
      case HomeOp::Flush:
      case HomeOp::FullStream:
      case HomeOp::PartialStream:
        break;
    }
}

void
CacheMemory::admitHome(Addr address, int sender, HomeOp op, bool miss)
{
    chaTorInsertStats.insert(sender, op, miss);
    if (miss && op == HomeOp::PrefetchW)
        ++chaTorInsertStats.modelPrefetchwInserts;
    if (homeTransactions.admit(makeLineAddress(address), op, miss,
                               uint64_t(m_ruby_system->curCycle())))
        ++chaTorInsertStats.modelMerged;
}

void
CacheMemory::profileChaLookup(RubyAccessRole role, bool miss, bool writeback,
                              bool invalidate)
{
    // All requesters and homes are on a single modeled socket. Match
    // requester and home filters independently of the data supplier.
    auto &s = chaLookupStats;
    ++s.ALL;
    ++s.LOCALLY_HOMED_ADDRESS;
    if (miss)
        ++s.MISS_ALL;
    if (invalidate) {
        ++s.FLUSH_INV;
        ++s.LOCAL_FLUSH_INV;
        return;
    }
    if (writeback) {
        ++s.WRITE_LOCAL;
        return;
    }
    switch (role) {
      case RubyAccessRole_SwPrefetch:
      case RubyAccessRole_HwPrefetch:
      case RubyAccessRole_PageWalk:
      case RubyAccessRole_Data:
        ++s.DATA_RD;
        ++s.LOCAL_DATA_RD;
        ++s.DATA_READ_ALL;
        ++s.DATA_READ_LOCAL;
        if (miss)
            ++s.DATA_READ_MISS;
        if (role == RubyAccessRole_Data || role == RubyAccessRole_PageWalk) {
            ++s.LOCAL_DMND_DATA_RD;
        } else {
            ++s.LOCAL_PF_DATA_RD;
            ++s.LOCAL_PF;
        }
        break;
      case RubyAccessRole_Code:
        ++s.CODE;
        ++s.LOCAL_CODE;
        ++s.LOCAL_DMND_CODE;
        break;
      case RubyAccessRole_PrefetchW:
      case RubyAccessRole_Rfo:
      case RubyAccessRole_Prepare:
        ++s.RFO;
        ++s.RFO_LOCAL;
        ++s.LOCAL_RFO;
        if (role == RubyAccessRole_PrefetchW) {
            ++s.LOCAL_PF_RFO;
            ++s.LOCAL_PF;
        } else {
            ++s.LOCAL_DMND_RFO;
        }
        break;
      default:
        break;
    }
}

void
CacheMemory::profileChaEviction(bool dirty, bool shared)
{
    // An SF-only replacement or a software flush never enters here.
    auto &s = chaVictimStats;
    ++s.LOCAL_ALL;
    if (dirty) {
        ++s.M_STATE;
        ++s.LOCAL_M;
    } else if (shared) {
        ++s.S_STATE;
        ++s.LOCAL_S;
    } else {
        ++s.E_STATE;
        ++s.LOCAL_E;
    }
}

void
CacheMemory::profileChaRequest(Addr address, int sender, bool miss,
                               RubyAccessRole role)
{
    HomeOp op = HomeOp::Other;
    switch (role) {
      case RubyAccessRole_Data: op = HomeOp::Data; break;
      case RubyAccessRole_Code: op = HomeOp::Code; break;
      case RubyAccessRole_Rfo:
      case RubyAccessRole_Prepare: op = HomeOp::Ownership; break;
      case RubyAccessRole_PrefetchW: op = HomeOp::PrefetchW; break;
      case RubyAccessRole_PageWalk: op = HomeOp::PageWalk; break;
      default: break;
    }
    admitHome(address, sender, op, miss);
}

void
CacheMemory::profileChaFlush(Addr address, int sender, bool miss)
{
    admitHome(address, sender, HomeOp::Flush, miss);
}

void
CacheMemory::profileChaStream(Addr address, int sender, bool miss, bool full)
{
    admitHome(address, sender,
              full ? HomeOp::FullStream : HomeOp::PartialStream, miss);
}

void
CacheMemory::profileChaVictim(Addr address, int sender, bool miss, bool dirty,
                              RubyAccessRole role)
{
    const auto op = dirty ? HomeOp::ModifiedWB :
        role == RubyAccessRole_Code ? HomeOp::CodeWB : HomeOp::CleanWB;
    panic_if(!homeTransactions.admitVictim(makeLineAddress(address), sender,
             miss, op, uint64_t(m_ruby_system->curCycle())),
             "Duplicate writeback admission for %#x from %d", address, sender);
    chaTorInsertStats.insert(sender, op, miss);
}

void
CacheMemory::bypassVictim(bool dirty)
{
    auto &s = chaTorInsertStats;
    ++(dirty ? s.modelBypassDirty : s.modelBypassClean);
}

void
CacheMemory::releaseChaVictim(Addr address, int sender)
{
    const bool found = homeTransactions.releaseVictim(
        makeLineAddress(address), sender, uint64_t(m_ruby_system->curCycle()),
        [this](const HomeRequest &r, uint64_t n) { accountHome(r, n); });
    panic_if(!found, "Writeback release without admission for %#x from %d",
             address, sender);
    ++chaTorInsertStats.modelAllCompletions;
    ++chaTorInsertStats.modelWBCompletions;
}

void
CacheMemory::accountHome(const HomeRequest &r, uint64_t elapsed)
{
    if (!elapsed) return;
    auto &s = chaTorOccupancyStats;
    s.add(r.op, r.miss, elapsed);
    const auto lookup = r.lookupCycles(elapsed);
    s.modelLookupCycles += lookup;
    const auto service = elapsed - lookup;
    switch (r.phase) {
      case HomePhase::Lookup: break;
      case HomePhase::Peer: s.modelPeerCycles += service; break;
      case HomePhase::Memory: s.modelMemoryCycles += service; break;
      case HomePhase::Grant: s.modelGrantCycles += service; break;
      case HomePhase::Writeback: s.modelWritebackCycles += service; break;
    }
    if (!r.miss) return;
    if (r.op == HomeOp::PrefetchW)
        s.modelPrefetchwOccupancy += elapsed;
    if (r.phase == HomePhase::Grant && r.op == HomeOp::Data)
        s.modelDataGrantPending += service;
    if (r.phase == HomePhase::Grant &&
        (r.op == HomeOp::Ownership || r.op == HomeOp::PrefetchW))
        s.modelRfoGrantPending += service;
}

void
CacheMemory::advanceHome(Addr address, HomePhase phase, Cycles lookup)
{
    homeTransactions.advance(makeLineAddress(address), phase,
        uint64_t(m_ruby_system->curCycle()),
        [this](const HomeRequest &r, uint64_t n) { accountHome(r, n); },
        uint64_t(lookup));
}

void
CacheMemory::grantChaRequest(Addr address, Cycles lookup)
{
    advanceHome(address, HomePhase::Grant, lookup);
}

void
CacheMemory::completeChaRequests(Addr address)
{
    homeTransactions.complete(makeLineAddress(address),
        uint64_t(m_ruby_system->curCycle()),
        [this](const HomeRequest &r, uint64_t n) {
            accountHome(r, n);
            ++chaTorInsertStats.modelAllCompletions;
            if (!r.miss) return;
            auto &s = chaTorInsertStats;
            if (r.op == HomeOp::Data) ++s.modelCompletions;
            if (r.op == HomeOp::Code) ++s.modelCodeCompletions;
            if (r.op == HomeOp::Ownership || r.op == HomeOp::PrefetchW)
                ++s.modelRfoCompletions;
            if (r.op == HomeOp::PrefetchW) ++s.modelPrefetchwCompletions;
        });
}

void
CacheMemory::profileChaWrite(bool stream, bool snoop)
{
    auto &s = chaRequestStats;
    ++s.WRITES;
    ++s.WRITES_LOCAL;
    ++(stream ? s.writeStream : snoop ? s.writeSnoop : s.writeVictim);
}

void
CacheMemory::profileWriteResponse(int stream_outcome)
{
    auto &s = offcoreOcrStats;
    ++s.modifiedAny;
    if (stream_outcome) {
        ++s.streamAny;
        ++s.writeMemory;
        ++(stream_outcome == 1 ? s.streamHit : s.streamMiss);
    }
}

void
CacheMemory::profileChaLocalRead(int kind)
{
    if (kind == 3) {
        ++chaRequestStats.unclassifiedUpgrade;
        return;
    }
    panic_if(kind < 0 || kind > 2, "Unknown home read kind");
    ++chaRequestStats.READS;
    ++chaRequestStats.READS_LOCAL;
    if (kind == 0) ++chaRequestStats.dataRead;
    else if (kind == 1) ++chaRequestStats.codeRead;
    else ++chaRequestStats.ownershipRead;
}

void
CacheMemory::profileNativeRequest(RubyAccessRole role, bool miss,
                                  bool ownership, RequestPtr request)
{
    // A lookup for permission on a prior read is not another demand
    // read. Followers merged into a running miss have no new outcome.
    auto &s = cacheMemoryStats;
    auto &l2 = l2RequestStats;
    switch (role) {
      case RubyAccessRole_Data:
      case RubyAccessRole_PageWalk:
        if (ownership)
            return;
        ++l2.ALL_DEMAND_DATA_RD;
        ++(miss ? l2.DEMAND_DATA_RD_MISS : l2.DEMAND_DATA_RD_HIT);
        if (miss && role == RubyAccessRole_PageWalk)
            ++l2.pageWalkMiss;
        break;
      case RubyAccessRole_Code:
        if (ownership)
            return;
        ++l2.ALL_CODE_RD;
        ++(miss ? l2.CODE_RD_MISS : l2.CODE_RD_HIT);
        if (miss) {
            // Virtual address, not CPL. Never infer an instruction's
            // privilege from a physical address or a later CPU state.
            const auto high = request && request->hasVaddr() ?
                request->getVaddr() >> 47 : MaxAddr;
            ++l2.codeMissAddress[high == 0 ? 0 : high == 0x1ffff ? 1 : 2];
        }
        if (auto facts = request ? request->getExtension<InstFetchMisses>() :
                                   nullptr) {
            ++(facts->user ? l2.ALL_CODE_RD_USER : l2.ALL_CODE_RD_NONUSER);
            facts->bits |= InstFetchMisses::L1i;
            if (miss)
                facts->bits |= InstFetchMisses::L2;
        } else {
            ++l2.ALL_CODE_RD_UNKNOWN;
        }
        break;
      case RubyAccessRole_Rfo:
      case RubyAccessRole_Prepare:
      case RubyAccessRole_PrefetchW:
        // All three issue a real GetX. Preserve the two subcategories.
        ++l2.ALL_RFO;
        ++(miss ? l2.RFO_MISS : l2.RFO_HIT);
        if (role == RubyAccessRole_Prepare)
            ++(miss ? s.storePrepareTrueMisses : s.storePrepareHits);
        if (role == RubyAccessRole_PrefetchW)
            ++s.softwarePrefetchRfo;
        break;
      case RubyAccessRole_SwPrefetch:
        ++(miss ? l2.SWPF_MISS : l2.SWPF_HIT);
        break;
      case RubyAccessRole_HwPrefetch:
        ++(miss ? l2.HWPF_MISS : s.hardwarePrefetchHits);
        ++l2RequestStats.ALL_HWPF;
        break;
      case RubyAccessRole_Other:
        return;
      default:
        panic("Invalid private L2 request role %d", int(role));
    }

    auto &total = l2RequestStats;
    ++(miss ? total.MISS : total.HIT);
    ++total.REFERENCES;
    if (role != RubyAccessRole_SwPrefetch &&
        role != RubyAccessRole_HwPrefetch) {
        ++total.ALL_DEMAND_REFERENCES;
        if (miss)
            ++total.ALL_DEMAND_MISS;
    }
}

void
CacheMemory::profileDataLineFill()
{
    ++l2Installs;
}

void
CacheMemory::profilePrivateL2Fill(Addr address)
{
    profileDataLineFill();
    const Addr index = Addr(addressToCacheSet(address)) << m_start_index_bit;
    ++cacheMemoryStats.fillPhysicalColour[(address >> 12) & 31];
    ++cacheMemoryStats.fillSetColour[(index >> 12) & 31];
}

void
CacheMemory::allocatePrivateL2(Addr address, AbstractCacheEntry *entry)
{
    allocate(address, entry);
    // Count each incoming allocation once. A valid victim was already
    // classified when the way was released, possibly by a different retry.
    if (!replacedWays.erase(entry->getSet() * m_cache_assoc + entry->getWay())) {
        ++l2LineOutStats.modelInvalidWays;
        ++l2LineOutStats.SILENT;
    }
}

void
CacheMemory::profileL2Replacement(Addr line, bool dirty, bool writeback,
                                  bool unused)
{
    assert(!dirty || writeback);
    const auto *entry = lookup(line);
    assert(entry);
    replacedWays.insert(entry->getSet() * m_cache_assoc + entry->getWay());
    ++l2LineOutStats.modelAllReplacements;
    if (unused)
        ++l2LineOutStats.USELESS_HWPF;
    if (!writeback) {
        ++l2LineOutStats.SILENT;
    } else {
        ++l2TransStats.L2_WB;
        ++offcoreRequestStats.ALL_REQUESTS;
        ++l2LineOutStats.NON_SILENT;
        ++(dirty ? l2LineOutStats.modelDirtyWritebacks :
                   l2LineOutStats.modelCleanWritebacks);
    }
}

void
CacheMemory::profileCoreSnoopResponse(CoreSnoopResponse kind)
{
    ++coreSnoopResponseStats.modelResponses;
    switch (kind) {
      case CoreSnoopResponse_Other: ++coreSnoopResponseStats.modelOther; break;
      case CoreSnoopResponse_MISS: ++coreSnoopResponseStats.MISS; break;
      case CoreSnoopResponse_I_HIT_FSE: ++coreSnoopResponseStats.I_HIT_FSE; break;
      case CoreSnoopResponse_S_FWD_M: ++coreSnoopResponseStats.S_FWD_M; break;
      case CoreSnoopResponse_I_FWD_M: ++coreSnoopResponseStats.I_FWD_M; break;
      case CoreSnoopResponse_I_FWD_FE: ++coreSnoopResponseStats.I_FWD_FE; break;
      case CoreSnoopResponse_S_FWD_FE: ++coreSnoopResponseStats.S_FWD_FE; break;
      case CoreSnoopResponse_S_HIT_FSE: ++coreSnoopResponseStats.S_HIT_FSE; break;
      default: panic("Invalid private snoop response %d", kind);
    }
}

void
CacheMemory::beginOffcoreOwnership(Addr address, RubyAccessRole role,
                                   RequestPtr request)
{
    if (role != RubyAccessRole_Rfo && role != RubyAccessRole_Prepare &&
        role != RubyAccessRole_PrefetchW)
        return;
    accountDataFillCycles();
    const bool inserted = offcoreOwnership.emplace(
        makeLineAddress(address), OffcoreTransaction{role, std::move(request)}).second;
    panic_if(!inserted, "Duplicate ownership transaction for the same private L2 line");
    m_ruby_system->beginOffcoreLine(makeLineAddress(address));
    ++offcoreDemandRfos;
    if (role == RubyAccessRole_PrefetchW) {
        const auto &req = offcoreOwnership.at(makeLineAddress(address)).request;
        if (req)
            if (auto hint = req->getExtension<PrefetchMissObservation>())
                hint->send(curTick());
    }
    ++offcoreRequestStats.DEMAND_RFO;
    ++offcoreRequestStats.ALL_REQUESTS;
    ++llcReference;
    if (role == RubyAccessRole_Prepare)
        ++cacheMemoryStats.offcorePrepareRequests;
    else if (role == RubyAccessRole_PrefetchW)
        ++cacheMemoryStats.offcoreSoftwareRfoRequests;
}

void
CacheMemory::observeOffcoreOwnershipData(Addr address, int source,
                                         int l3_outcome, bool dirty, bool dirty_home)
{
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it == offcoreOwnership.end()) return;
    it->second.source = source;
    it->second.l3Outcome = l3_outcome;
    it->second.dirty = dirty;
    it->second.dirtyHome = dirty_home;
    it->second.dataObserved = true;
    if (source == 2 || source == 3 || source == 4)
        m_ruby_system->observeOffcoreData(it->first);
}

void
CacheMemory::endOffcoreOwnership(Addr address, bool upgrade)
{
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it == offcoreOwnership.end()) return;
    accountDataFillCycles();
    assert(offcoreDemandRfos);
    --offcoreDemandRfos;
    auto &ocr = offcoreOcrStats.demandRfo;
    ++ocr.ANY_RESPONSE;
    offcoreOcrStats.reads.complete(it->second.source, it->second.dirty,
                                  it->second.cleanSharedSnoop);
    if (it->second.cleanSharedSnoop) ++ocr.modelSnoopHitNoFwd;
    if (!it->second.dataObserved) ++ocr.noDataResponse;
    // Only an explicit protocol upgrade can legitimately finish with
    // just permission. A stale upgrade may have received fresh data.
    const bool permission = upgrade && !it->second.dataObserved;
    // The modified-home filter and private HITM are distinct responses.
    // Estimate only newly dirtied ownership, never actual iMC traffic.
    if (it->second.source == 2 && it->second.dirtyHome) {
        ++offcoreOcrStats.rfoHitM;
    } else if (it->second.source == 3 || it->second.source == 2 ||
               (it->second.source == 4 && !it->second.dirty) ||
               (permission && it->second.cleanSharedSnoop)) {
        ++offcoreOcrStats.writeMemory;
    }
    if (it->second.l3Outcome == 1) ++ocr.llcLookupHit;
    else if (it->second.l3Outcome == 2) ++ocr.llcLookupMiss;
    else if (permission) ++ocr.llcLookupUpgrade;
    else if (it->second.source == 4) ++ocr.llcLookupForwarded;
    else ++ocr.llcLookupUnknown;
    if (it->second.source == 3) {
        ++llcMiss;
        ++ocr.LOCAL_DRAM;
        ++ocr.L3_MISS;
    } else if (it->second.source == 2 || it->second.source == 4 ||
               (!it->second.dataObserved && it->second.cleanSharedSnoop)) {
        // A control-only upgrade can invalidate a real peer. The ACK
        // carries PrivateSharedHit only for a stable shared copy. A grant
        // alone, or an ACK from a stale directory target, is insufficient.
        ++ocr.L3_HIT;
        if (it->second.source == 4) {
            ++ocr.peerResponse;
            if (it->second.dirty) ++ocr.snoopHitm;
        }
    } else if (permission) {
        ++ocr.grantOnly;
    } else {
        ++ocr.unknownResponse;
    }
    if (it->second.request)
        if (const auto phase = it->second.request->getExtension<FerrerCoherenceObservation>())
            phase->finish();
    offcoreOwnership.erase(it);
}

static bool
usesReadBank(RubyAccessRole role)
{
    return role == RubyAccessRole_Data || role == RubyAccessRole_Code;
}

bool
CacheMemory::canIssueOffcoreRead(Addr address, RubyAccessRole role)
{
    return !usesReadBank(role) ||
        l2CacheService.canIssueRead(address, currentDataFillCycle());
}

RequestPtr
CacheMemory::beginOffcoreRead(Addr address, RubyAccessRole role,
                              RequestPtr request, Cycles lookup, bool l2_hint)
{
    if (role != RubyAccessRole_Data && role != RubyAccessRole_Code &&
        role != RubyAccessRole_PageWalk && role != RubyAccessRole_SwPrefetch &&
        role != RubyAccessRole_HwPrefetch)
        return request;
    accountDataFillCycles();
    if (l2_hint) {
        // A hardware hint has no CPU packet. Only an accepted L2 miss
        // needs an observation shared with the home and a future reader.
        assert(!request && role == RubyAccessRole_HwPrefetch);
        request = std::make_shared<Request>();
        request->setExtension(std::make_shared<PrefetchMissObservation>());
        auto miss = std::make_shared<HomeReadMiss>();
        miss->background = true;
        request->setExtension(miss);
    }
    const auto [it, inserted] = offcoreReads.emplace(
        makeLineAddress(address), OffcoreTransaction{role, std::move(request)});
    panic_if(!inserted, "Duplicate offcore read transaction for the same private L2 line");
    auto &txn = it->second;
    txn.history = m_ruby_system->beginOffcoreLine(it->first);
    txn.l2Hint = l2_hint;
    if (usesReadBank(role))
        l2CacheService.issueRead(it->first, currentDataFillCycle());
    if (lookup) {
        assert(dataFillClock);
        txn.sent = dataFillClock->clockEdge(lookup);
        readStarts.push_back({lastDataFillCycle + uint64_t(lookup), it->first});
    }
    if (role == RubyAccessRole_Data)
        txn.demandAt = txn.sent;
    if (!lookup)
        startOffcoreRead(txn);
    if (!txn.request)
        return nullptr;
    if (role == RubyAccessRole_Data) {
        if (auto demand = txn.request->getExtension<DemandMissObservation>())
            demand->noteOffcoreSend(txn.sent);
    } else if (role == RubyAccessRole_SwPrefetch ||
               role == RubyAccessRole_HwPrefetch) {
        if (auto hint = txn.request->getExtension<PrefetchMissObservation>())
            hint->send(txn.sent);
    }
    return txn.request;
}

void
CacheMemory::promoteOffcoreRead(Addr address, RequestPtr request)
{
    auto &txn = offcoreReads.at(makeLineAddress(address));
    assert(txn.l2Hint && txn.demandAt == MaxTick);
    accountDataFillCycles();
    // No second L2 miss, read credit, home request or data response.
    // A pre-dispatch merge acquires demand status at the send edge.
    txn.demandAt = std::max(txn.sent, curTick());
    auto miss = txn.request->getExtension<HomeReadMiss>();
    if (!miss->returning)
        miss->background = false;
    if (txn.dispatched)
        startDemandRead(txn);
    if (request) {
        if (auto reader = request->getExtension<DemandMissObservation>())
            txn.request->getExtension<PrefetchMissObservation>()->join(reader);
    }
}

void
CacheMemory::sampleReadMisses()
{
    // Normal service is O(1) per response. Only a statistics boundary
    // scans live transactions, including those straddling a nested dump.
    for (const auto &[line, txn] : offcoreReads)
        accountReadMiss(txn, false);
}

void
CacheMemory::accountReadMiss(const OffcoreTransaction &txn, bool complete)
{
    if (txn.demandAt == MaxTick || !txn.request)
        return;
    const auto miss = txn.request->getExtension<HomeReadMiss>();
    if (!miss || miss->home == MaxTick)
        return;
    // No separate notification packet exists in MESIF. Estimate the
    // return of a control indication by mirroring observed outward time.
    // Keep the earlier home boundary as a separately measurable bound.
    const auto to_cycle = [this](Tick tick) {
        return uint64_t(dataFillClock ? dataFillClock->ticksToCycles(tick) :
                                      m_ruby_system->ticksToCycles(tick));
    };
    const auto delta = miss->window.sample(
        to_cycle(miss->home), to_cycle(ReadMissWindow::notice(
            txn.sent, miss->home, miss->lookupTicks)),
        currentDataFillCycle(), complete, to_cycle(txn.demandAt));
    offcoreOutstandingStats.L3_MISS_DEMAND_DATA_RD += delta.known;
    offcoreOutstandingStats.modelHomeMissPending += delta.home;
    if (delta.first)
        ++offcoreRequestStats.L3_MISS_DEMAND_DATA_RD;
    if (complete)
        txn.request->removeExtension<HomeReadMiss>();
}

void
CacheMemory::endOffcoreRead(Addr address, int source, int l3_outcome,
                            bool dirty, bool invalidated, bool checked)
{
    const auto it = offcoreReads.find(makeLineAddress(address));
    if (it == offcoreReads.end()) return;
    accountDataFillCycles();
    if (source == 2 || source == 3 || source == 4)
        m_ruby_system->observeOffcoreData(it->first);
    offcoreOcrStats.reads.complete(source, dirty, checked);
    if (source == 3)
        ++llcMiss;
    if (it->second.role == RubyAccessRole_SwPrefetch ||
        it->second.role == RubyAccessRole_HwPrefetch) {
        assert(offcorePrefetchReads);
        --offcorePrefetchReads;
        ++offcoreOcrStats.reads.prefetchResponses;
    } else if (it->second.role != RubyAccessRole_Code) {
        assert(offcoreDataAndWalkReads);
        --offcoreDataAndWalkReads;
        ++offcoreRequestStats.trackedDataAndWalkResponses;
    }
    const auto &txn = it->second;
    bool demandResponse = txn.role == RubyAccessRole_Data;
    if (usesReadBank(txn.role))
        l2CacheService.completeRead(it->first, currentDataFillCycle());
    if (txn.l2Hint && txn.demandAt != MaxTick) {
        // The response class freezes when memory returns to the home.
        // For private suppliers without a home memory wait, only a
        // pre-dispatch promotion is known to have arrived in time.
        const auto miss = txn.request->getExtension<HomeReadMiss>();
        demandResponse = miss->returning ? !miss->background :
                                            txn.demandAt == txn.sent;
        if (demandResponse)
            ++offcoreRequestStats.modelPromotedResponses;
    }
    if (txn.role == RubyAccessRole_HwPrefetch && !demandResponse)
        ++(txn.l2Hint ? offcoreOcrStats.l2Response : offcoreOcrStats.l1Response);
    if (txn.demandAt != MaxTick) {
        const Tick latency = curTick() - txn.demandAt;
        const auto cycles = dataFillClock ?
            dataFillClock->ticksToCycles(latency) :
            m_ruby_system->ticksToCycles(latency);
        ++offcoreRequestStats.modelDemandReadLatency[
            std::min<uint64_t>(64, uint64_t(cycles) / 16)];
        accountReadMiss(it->second, true);
        assert(offcoreDemandDataReads);
        --offcoreDemandDataReads;
    }
    if (demandResponse) {
        auto &ocr = offcoreOcrStats.demandData;
        ++ocr.ANY_RESPONSE;
        if (source == 2 && checked) ++ocr.snoopHitNoFwd;
        const auto history = it->second.history;
        if (source == 3) {
            ++ocr.LOCAL_DRAM;
            if (history == OffcoreLineHistory::First)
                ++ocr.modelFirstLineMemory;
            else if (history == OffcoreLineHistory::PriorData)
                ++ocr.modelPriorDataMemory;
            else if (history == OffcoreLineHistory::NoPriorData)
                ++ocr.modelNoPriorDataMemory;
        } else if ((source == 2 || source == 4) &&
                   history == OffcoreLineHistory::First) {
            ++ocr.modelFirstLineHit;
        }
        // Intel's local-socket L3 hit response includes data snooped from
        // another core, even if the LLC data-array result is not known.
        if (source == 2 || source == 4) ++ocr.L3_HIT;
        else if (source == 3) ++ocr.L3_MISS;
        else ++ocr.unknownResponse;
        if (l3_outcome == 1) ++ocr.llcLookupHit;
        else if (l3_outcome == 2) ++ocr.llcLookupMiss;
        else if (source == 4) ++ocr.llcLookupForwarded;
        else ++ocr.llcLookupUnknown;
        if (source == 4) {
            ++ocr.peerResponse;
            if (dirty) ++ocr.snoopHitm;
            else ++ocr.snoopHitWithFwd;
        }
        if (invalidated) ++ocr.invalidatedResponse;
    } else if (it->second.role == RubyAccessRole_Code) {
        assert(offcoreDemandCodeReads);
        --offcoreDemandCodeReads;
        auto &ocr = offcoreOcrStats.demandCode;
        ++ocr.ANY_RESPONSE;
        if (source == 3) ++ocr.LOCAL_DRAM;
        if (source == 2 || source == 4) ++ocr.L3_HIT;
        else if (source == 3) ++ocr.L3_MISS;
        else ++ocr.unknownResponse;
        if (source == 4) {
            ++ocr.peerResponse;
            if (dirty) ++ocr.snoopHitm;
        }
        if (invalidated) ++ocr.invalidatedResponse;
    }
    if (it->second.request)
        if (const auto phase = it->second.request->getExtension<FerrerCoherenceObservation>())
            phase->finish();
    offcoreReads.erase(it);
}

void
CacheMemory::endOffcoreForward(Addr address)
{
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it == offcoreOwnership.end() || !it->second.request) return;
    if (const auto phase = it->second.request->getExtension<FerrerCoherenceObservation>())
        phase->endForward();
}

void
CacheMemory::acknowledgeOffcoreInvalidation(Addr address, int count)
{
    if (count <= 0) return;
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it == offcoreOwnership.end() || !it->second.request) return;
    if (const auto phase = it->second.request->getExtension<FerrerCoherenceObservation>())
        phase->acknowledge(unsigned(count));
}

void
CacheMemory::observeOffcoreSharedSnoop(Addr address)
{
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it != offcoreOwnership.end()) it->second.cleanSharedSnoop = true;
}

void
CacheMemory::beginHomeMemoryWait(Addr address, RequestPtr request,
                                 RubyAccessRole role, Cycles lookup)
{
    advanceHome(address, HomePhase::Memory, lookup);
    if (!request) return;
    if (auto hint = request->getExtension<PrefetchMissObservation>();
        hint && hint->sendTick() != MaxTick) {
        hint->homeMiss(ReadMissWindow::notice(hint->sendTick(), curTick(),
            uint64_t(lookup) * m_ruby_system->clockPeriod()));
    }
    if (role == RubyAccessRole_Data || role == RubyAccessRole_HwPrefetch) {
        // Mirror only the outbound travel. Home service is paid once,
        // using the same uncore delay as the actual directory request.
        auto miss = request->getExtension<HomeReadMiss>();
        if (!miss) {
            miss = std::make_shared<HomeReadMiss>();
            request->setExtension(miss);
        }
        miss->home = curTick();
        miss->lookupTicks = uint64_t(lookup) * m_ruby_system->clockPeriod();
        if (const auto demand =
                request->getExtension<DemandMissObservation>()) {
            // Without an outgoing L2 read there is no matching notice.
            const auto sent = demand->offcoreSend();
            demand->observeHomeMemory(sent == MaxTick ? MaxTick :
                ReadMissWindow::notice(sent, miss->home, miss->lookupTicks));
        }
    }
    const auto phase = request->getExtension<FerrerCoherenceObservation>();
    if (phase && phase->beginMemory())
        ferrerMemoryWaiters[makeLineAddress(address)].push_back(phase);
}

bool
CacheMemory::endHomeMemoryWait(Addr address, RequestPtr request)
{
    grantChaRequest(address, Cycles(0));
    const auto it = ferrerMemoryWaiters.find(makeLineAddress(address));
    if (it != ferrerMemoryWaiters.end()) {
        for (const auto &phase : it->second)
            phase->endMemory();
        ferrerMemoryWaiters.erase(it);
    }
    // Once this grant has been scheduled, a later demand may join it
    // but can no longer change its priority or response class.
    if (request) {
        if (auto miss = request->getExtension<HomeReadMiss>()) {
            miss->returning = true;
            return miss->background;
        }
    }
    return false;
}

void
CacheMemory::profileDataReplacement(Addr address)
{
    if (hasReadableData(address)) ++cacheMemoryStats.modelL1CapacityReplacements;
}

bool
CacheMemory::storeVictimAvailable()
{
    if (l1DataService.writebackAvailable(currentDataFillCycle()))
        return true;
    ++cacheMemoryStats.dirtyStoreVictimRetries;
    return false;
}

bool
CacheMemory::canIssuePrivateRead(Addr line)
{
    const auto now = currentDataFillCycle();
    if (l1DataService.canIssuePrivateRead(line, now))
        return true;
    if (lastPrivateReadIssueWaitCycle != now) {
        ++cacheMemoryStats.privateReadIssueWaitCycles;
        lastPrivateReadIssueWaitCycle = now;
    }
    return false;
}

bool
CacheMemory::privateReadAvailable(Addr line)
{
    if (l1DataService.privateReadAvailable(line, currentDataFillCycle(),
                                           privateReadQueueCycles))
        return true;
    ++cacheMemoryStats.privateReadBankRetries;
    return false;
}

Cycles
CacheMemory::reservePrivateRead(Addr line)
{
    const Cycles wait = l1DataService.reservePrivateRead(
        line, currentDataFillCycle(), privateReadBankInterval,
        privateReadBurst);
    cacheMemoryStats.privateReadBankWaitCycles += uint64_t(wait);
    return wait;
}

void
CacheMemory::reserveDirtyWriteback()
{
    ++cacheMemoryStats.modelL1DirtyWritebacks;
    if (dirtyWritebackCycles)
        l1DataService.reserveWriteback(currentDataFillCycle(),
                                       dirtyWritebackCycles);
}

void
CacheMemory::profilePrefetchHit()
{
    cacheMemoryStats.m_prefetch_hits++;
}

void
CacheMemory::profilePrefetchMiss()
{
    cacheMemoryStats.m_prefetch_misses++;
}

} // namespace ruby
} // namespace gem5
