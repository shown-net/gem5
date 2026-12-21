/*
 * Copyright (c) 2010-2014, 2017-2021, 2025 Arm Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#include "cpu/o3/lsq_unit.hh"

#include <array>

#include "arch/generic/debugfaults.hh"
#include "arch/generic/mmu.hh"
#include "base/cprintf.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/ldstflags.hh"
#include "arch/x86/mmu.hh"
#include "mem/functional_translation.hh"
#include "base/str.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/o3/physical_byte_coverage.hh"
#include "debug/Activity.hh"
#include "debug/HtmCpu.hh"
#include "debug/LSQUnit.hh"
#include "mem/htm.hh"
#include "debug/MemoryOrdering.hh"
#include "mem/cache_eviction.hh"
#include "mem/ferrer_coherence_observation.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "mem/request.hh"
#include "sim/cur_tick.hh"
#include "sim/eventq.hh"
#include "sim/faults.hh"
#include "mem/tso_ordered_store.hh"
#include "sim/system.hh"

namespace gem5
{

namespace o3
{

LSQEntry::~LSQEntry()
{
    if (_request != nullptr)
        _request->freeLSQEntry();
}

void
LSQEntry::clear()
{
    _inst = nullptr;
    if (_request != nullptr)
        _request->freeLSQEntry();
    _request = nullptr;
    physicalReady = false;
    physicalLines.clear();
    _valid = false;
    _size = 0;
    _forwardBlockObserved = false;
    _forwardWaitActive = false;
}

void
LSQEntry::set(const DynInstPtr &new_inst)
{
    assert(!_valid);
    _inst = new_inst;
    _valid = true;
    _size = 0;
    _overlapFailed = false;
    _forwardBlockObserved = false;
    _forwardWaitActive = false;
}

SQEntry::SQEntry()
{
    std::memset(_data, 0, DataSize);
}

SQEntry::~SQEntry() = default;

void
SQEntry::set(const DynInstPtr &inst)
{
    LSQEntry::set(inst);
}

void
SQEntry::clear()
{
    LSQEntry::clear();
    publication = {};
    _storePrepareIssued = _isAllZeros = false;
    _dataInstruction = nullptr;
    operands = {};
    _dataBytes = 0;
    _addressReadyTick = MaxTick;
}

void
LSQUnit::scheduleWriteback(const DynInstPtr &inst, PacketPtr pkt, Tick due)
{
    auto *request = inst->savedRequest;
    assert(request);
    request->writebackScheduled();
    writebacks.append(due, {inst, pkt, this, request});
    cpu->refreshPipelineWake();
}

void
LSQUnit::Writeback::process()
{
    assert(!lsqPtr->cpu->switchedOut());

    if (inst->isSquashed() || inst->savedRequest != request) {
        ++lsqPtr->stats.ignoredResponses;
        request->writebackDone();
        delete pkt;
        return;
    }
    if (lsqPtr->lsq->usesLoadCompletion(inst, request->mainReq())) {
        lsqPtr->lsq->enqueueLoadCompletion(
            inst, request, std::unique_ptr<Packet>(pkt));
        return;
    }
    lsqPtr->writeback(inst, pkt);

    request->writebackDone();
    delete pkt;
}

bool
LSQUnit::recvTimingResp(PacketPtr pkt)
{
    LSQRequest *request = dynamic_cast<LSQRequest*>(pkt->senderState);
    assert(request != nullptr);
    bool ret = true;
    /* Check that the request is still alive before any further action. */
    if (!request->isReleased()) {
        ret = request->recvTimingResp(pkt);
    }
    return ret;
}

void
LSQUnit::completeDataAccess(PacketPtr pkt)
{
    LSQRequest *request = dynamic_cast<LSQRequest *>(pkt->senderState);
    DynInstPtr inst = request->instruction();

    // hardware transactional memory
    // sanity check
    if (pkt->isHtmTransactional() && !inst->isSquashed()) {
        assert(inst->getHtmTransactionUid() == pkt->getHtmTransactionUid());
    }

    // if in a HTM transaction, it's possible
    // to abort within the cache hierarchy.
    // This is signalled back to the processor
    // through responses to memory requests.
    if (pkt->htmTransactionFailedInCache()) {
        // cannot do this for write requests because
        // they cannot tolerate faults
        const HtmCacheFailure htm_rc =
            pkt->getHtmTransactionFailedInCacheRC();
        if (pkt->isWrite()) {
            DPRINTF(HtmCpu,
                "store notification (ignored) of HTM transaction failure "
                "in cache - addr=0x%lx - rc=%s - htmUid=%d\n",
                pkt->getAddr(), htmFailureToStr(htm_rc),
                pkt->getHtmTransactionUid());
        } else {
            HtmFailureFaultCause fail_reason =
                HtmFailureFaultCause::INVALID;

            if (htm_rc == HtmCacheFailure::FAIL_SELF) {
                fail_reason = HtmFailureFaultCause::SIZE;
            } else if (htm_rc == HtmCacheFailure::FAIL_REMOTE) {
                fail_reason = HtmFailureFaultCause::MEMORY;
            } else if (htm_rc == HtmCacheFailure::FAIL_OTHER) {
                // these are likely loads that were issued out of order
                // they are faulted here, but it's unlikely that these will
                // ever reach the commit head.
                fail_reason = HtmFailureFaultCause::OTHER;
            } else {
                panic("HTM error - unhandled return code from cache (%s)",
                      htmFailureToStr(htm_rc));
            }

            inst->fault =
            std::make_shared<GenericHtmFailureFault>(
                inst->getHtmTransactionUid(),
                fail_reason);

            DPRINTF(HtmCpu,
                "load notification of HTM transaction failure "
                "in cache - pc=%s - addr=0x%lx - "
                "rc=%u - htmUid=%d\n",
                inst->pcState(), pkt->getAddr(),
                htmFailureToStr(htm_rc), pkt->getHtmTransactionUid());
        }
    }

    if (cpu->ppDataAccessComplete->hasListeners())
        cpu->ppDataAccessComplete->notify(std::make_pair(inst, pkt));

    assert(!cpu->switchedOut());
    auto stale = [&] {
        return inst->isSquashed() || inst->savedRequest != request;
    };
    auto returnsValue = [&] { return request->needWBToRegister(); };
    auto preserve = [&] {
        assert(inst->isLoad() || inst->isStoreConditional() || inst->isAtomic());
        if (pkt->htmTransactionFailedInCache())
            request->mainPacket()->setHtmTransactionFailedInCache(
                pkt->getHtmTransactionFailedInCacheRC());
    };
    auto shared = [&] { return lsq->usesLoadCompletion(inst, request->mainReq()); };
    auto enqueue = [&] {
        auto &partial = loadQueue[inst->lqIdx].partial;
        if (partial && partial->halfWidth) {
            ++stats.partialResponses;
            stats.partialResponseCycles +=
                cpu->ticksToCycles(curTick() - partial->selected);
        }
        queueLoadResult(inst, request);
    };
    auto direct = [&] {
        if (lsq->usesSplitLoadResources())
            lsq->releaseSplitLoadResource(request);
        cpu->recordCompletedLoad(inst);
        writeback(inst, request->mainPacket());
    };
    auto atomic = [&] { return inst->isStore() || inst->isAtomic(); };
    auto release = [&] { request->writebackDone(); };
    auto store = [&] { return inst->isStore(); };
    auto publish = [&] { completeStore(inst->sqIt); };
    auto prefetch = [&] {
        return (inst->isDataPrefetch() || inst->isInstPrefetch()) &&
               !inst->isExecuted();
    };
    auto finish = [&] {
        // A fault-free non-HTM prefetch already completed on acceptance.
        iewStage->wakeCPU();
        inst->setExecuted();
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
    };
    if (!stale()) {
        if (returnsValue()) {
            preserve();
            if (shared()) {
                enqueue();
            } else {
                direct();
                if (atomic()) {
                    release();
                    publish();
                }
            }
        } else if (store()) {
            publish();
        } else if (prefetch()) {
            finish();
        }
    }
}

void
LSQUnit::queueLoadResult(const DynInstPtr &inst, LSQRequest *request)
{
    request->writebackScheduled();
    const auto &entry = loadQueue[inst->lqIdx];
    const auto &partial = entry.partial;
    const bool merge = partial && partial->halfWidth;
    Cycles merge_delay(0);
    if (merge) {
        assert(!request->isSplit());
        merge_delay = halfWidthPartialMergeLatency;
        stats.partialDelayedCycles += uint64_t(merge_delay);
    }
    const Cycles blocked_delay = !merge && entry.forwardBlockObserved() ?
        blockedLoadReturnExtraLatency : Cycles(0);
    const Cycles split_delay = request->isSplit() ?
        splitLoadExtraLatency : Cycles(0);
    if (split_delay > Cycles(0))
        ++cpu->loadBlockedStats.modelSplitCompletionDelayed;
    if (request->isSplit() && lsq->usesSplitLoadAssembly()) {
        lsq->enqueueSplitLoadAssembly(inst, request, blocked_delay + split_delay);
    } else {
        lsq->enqueueLoadCompletion(inst, request, nullptr, true,
            blocked_delay + split_delay + merge_delay);
    }
}

void
LSQUnit::finishLoadResult(const DynInstPtr &inst, LSQRequest *request,
                          PacketPtr forwarded)
{
    if (!forwarded && lsq->usesSplitLoadResources())
        lsq->releaseSplitLoadResource(request);
    if (inst->isSquashed() || inst->savedRequest != request) {
        ++stats.ignoredResponses;
    } else if (forwarded) {
        writeback(inst, forwarded);
    } else {
        cpu->recordCompletedLoad(inst);
        writeback(inst, request->mainPacket());
    }
    // May release the last reference and delete request and its packet.
    request->writebackDone();
}

LSQUnit::LSQUnit(uint32_t lqEntries, uint32_t sqEntries)
    : lsqID(-1), storeQueue(sqEntries), loadQueue(lqEntries),
      storesToWB(0),
      htmStarts(0), htmStops(0),
      lastRetiredHtmUid(0),
      cacheBlockMask(0), stats(*this)
{
}

void
LSQUnit::init(CPU *cpu_ptr, IEW *iew_ptr, const BaseO3CPUParams &params,
        LSQ *lsq_ptr, unsigned id)
{
    lsqID = id;

    cpu = cpu_ptr;
    iewStage = iew_ptr;

    lsq = lsq_ptr;

    cpu->addStatGroup(csprintf("lsq%i", lsqID).c_str(), &stats);
    stats.storeAdmissionLogicalLive.functor(
        [this]() { return storeQueue.size() + committedStores; });
    stats.storeBufferInFlight.functor([this] {
        return std::count_if(committedStoreBuffer.begin(),
            committedStoreBuffer.end(),
            [](const auto &group) { return group.progress.issued(); });
    });
    stats.storeBufferLogicalInFlight.functor([this] {
        unsigned stores = 0;
        for (const auto &group : committedStoreBuffer) {
            if (group.progress.issued())
                stores += group.logicalStores;
        }
        return stores;
    });
    stats.addressReadLive.functor(
        [this]() { return addressReadsInFlight; });
    stats.ntWcSlotsLive.functor([this]() { return ntSlots(); });
    stats.ntInFlightLive.functor([this]() { return ntInFlight; });

    DPRINTF(LSQUnit, "Creating LSQUnit%i object.\n",lsqID);

    const auto &lsq_params = params.lsq->params();
    committedStoreLineCapacity = lsq_params.committedStoreLineCapacity;
    retainStoreEntries = lsq_params.retainStoreEntries;
    ntMaxResidence = lsq_params.ntMaxResidence;
    fatal_if(!lsq_params.ntCombineSlots || (lsq_params.ntCombineSlots & 1),
             "ntCombineSlots must divide evenly between two WC banks");
    ntBankSlots = lsq_params.ntCombineSlots / 2;
    ntOutstandingLimit = lsq_params.ntOutstandingLimit;
    ntFullFenceLatency = lsq_params.ntFullFenceLatency;
    fatal_if(!ntMaxResidence || !ntOutstandingLimit,
             "NT residence and in-flight capacity must be positive");
    // The checker validates original SQ requests, so it cannot use
    // line writes synthesized by the committed store buffer.
    fatal_if(params.checker && committedStoreLineCapacity,
             "Independent committed store credits require the TSO buffer");
    storePrepareLookahead = lsq_params.storePrepareLookahead;
    storeForwardingLatency = lsq_params.storeForwardingLatency;
    storeCompletionCycles = lsq_params.storeCompletionCycles;
    storeAddressForwardLatency = lsq_params.storeAddressForwardLatency;
    blockedLoadReturnExtraLatency = lsq_params.blockedLoadReturnExtraLatency;
    halfWidthPartialMergeLatency = lsq_params.halfWidthPartialMergeLatency;
    splitLoadExtraLatency = lsq_params.splitLoadExtraLatency;
    fatal_if(blockedLoadReturnExtraLatency > Cycles(0) &&
             !lsq_params.loadCompletionWidth,
             "Blocked-load return latency requires load completion service");
    fatal_if(halfWidthPartialMergeLatency > Cycles(0) &&
             !lsq_params.loadCompletionWidth,
             "Half-width partial merge requires load completion service");
    fatal_if(splitLoadExtraLatency > Cycles(0) &&
             !lsq_params.loadCompletionWidth,
             "Split-load assembly latency requires load completion service");

    resetState();
}


void
LSQUnit::resetState()
{
    storePrepareChanged = true;
    while (!capacityReadLines.empty())
        releaseCapacityRead(capacityReadLines.begin()->first);
    panic_if(!committedStoreBuffer.empty(),
             "Cannot reset a nonempty committed store buffer");
    assert(committedStores == 0);
    assert(readyStoreLines == 0);
    assert(!ntInFlight && !ntSlots());
    assert(nextNtSeal == MaxTick);
    ntFenceReady = 0;
    storesToWB = 0;
    tsoStoresInFlight = 0;
    tsoInFlightSameLineEligible = false;
    selectiveBlockedLoads.clear();

    // hardware transactional memory
    // nesting depth
    htmStarts = htmStops = 0;

    storeWBIt = storeQueue.begin();

    memDepViolator = NULL;

    cacheBlockMask = ~(cpu->cacheLineSize() - 1);
}

std::string
LSQUnit::name() const
{
    if (MaxThreads == 1) {
        return iewStage->name() + ".lsq";
    } else {
        return iewStage->name() + ".lsq.thread" + std::to_string(lsqID);
    }
}

LSQUnit::LSQUnitStats::LSQUnitStats(LSQUnit &unit)
    : statistics::Group(nullptr), unit(unit),
      ADD_STAT(executionEndpoints, statistics::units::Count::get(),
               "Local or forwarded writeback records processed"),
      ADD_STAT(forwLoads, statistics::units::Count::get(),
               "Number of loads that had data forwarded from stores"),
      ADD_STAT(sameStartPartialLoads, statistics::units::Count::get(),
               "Same-start partial store forwarding merged with cache data"),
      ADD_STAT(halfWidthLoads, statistics::units::Count::get(),
               "Accepted half-width load merges"),
      ADD_STAT(partialResponses, statistics::units::Count::get(),
               "Cache returns for selected half-width reads"),
      ADD_STAT(partialResponseCycles, statistics::units::Cycle::get(),
               "Half-width selection to cache return, including retries"),
      ADD_STAT(partialDelayedCycles, statistics::units::Cycle::get(),
               "Additional load completion delay after half-width replies"),
      ADD_STAT(dualHalfForwards, statistics::units::Count::get(),
               "Loads fully supplied by older high and newer low halves"),
      ADD_STAT(dualHalfServiceCycles, statistics::units::Cycle::get(),
               "Parallel store read plus merge delay scheduled for pairs"),
      ADD_STAT(sameStartMixedStoreProducers, statistics::units::Count::get(),
               "Same-start forwarding attempts with both SQ and committed-buffer producers"),
      ADD_STAT(sameStartMixedStoreRejected, statistics::units::Count::get(),
               "Mixed SQ and committed-buffer forwarding attempts rejected by the multi-store policy"),
      ADD_STAT(samePageSplitCandidates, statistics::units::Count::get(),
               "Validated complete same-start split-line SQ forwarding attempts"),
      ADD_STAT(samePageSplitForwarded, statistics::units::Count::get(),
               "Validated complete same-start split-line SQ forwards"),
      ADD_STAT(noncontiguousTranslations, statistics::units::Count::get(),
               "Complete split requests with noncontiguous physical byte mapping"),
      ADD_STAT(repReadBatches, statistics::units::Count::get(),
               "Retired bounded REP read requests"),
      ADD_STAT(repWriteBatches, statistics::units::Count::get(),
               "Retired bounded REP write requests"),
      ADD_STAT(repReadBytes, statistics::units::Byte::get(),
               "Active bytes of retired bounded REP reads"),
      ADD_STAT(repWriteBytes, statistics::units::Byte::get(),
               "Active bytes of retired bounded REP writes"),
      ADD_STAT(squashedLoads, statistics::units::Count::get(),
               "Number of loads squashed"),
      ADD_STAT(ignoredResponses, statistics::units::Count::get(),
               "Number of memory responses ignored because the instruction is "
               "squashed"),
      ADD_STAT(localCapacityEvictions, statistics::units::Count::get(),
               "Private capacity eviction notifications; do not change coherent values"),
      ADD_STAT(coherenceInvalidations, statistics::units::Count::get(),
               "Invalidations without a private capacity replacement origin"),
      ADD_STAT(capacityReadRegistrations, statistics::units::Count::get(),
               "LQ line observations retained across private replacements"),
      ADD_STAT(capacityReadWrites, statistics::units::Count::get(),
               "Real writes observed after private cache replacement"),
      ADD_STAT(memOrderViolation, statistics::units::Count::get(),
               "Number of memory ordering violations"),
      ADD_STAT(returnedLoadOrderViolations, statistics::units::Count::get(),
               "Store violations after load data returned but before execution"),
      ADD_STAT(storeOrderCandidateExecuted, statistics::units::Count::get(),
               "Physical store-order candidates whose load has executed"),
      ADD_STAT(storeOrderCandidateForwarded, statistics::units::Count::get(),
               "Physical store-order candidates with unexecuted selected forwarding"),
      ADD_STAT(storeOrderCandidateReturned, statistics::units::Count::get(),
               "Physical store-order candidates with unexecuted returned data and no selected forwarding"),
      ADD_STAT(storeOrderCandidateOutstanding, statistics::units::Count::get(),
               "Other physical store-order candidates with an outstanding load packet"),
      ADD_STAT(squashedStores, statistics::units::Count::get(),
               "Number of stores squashed"),
      ADD_STAT(rescheduledLoads, statistics::units::Count::get(),
               "Number of loads that were rescheduled"),
      ADD_STAT(selectivePartialWaits, statistics::units::Count::get(),
               "Partial-overlap loads registered with a blocking store"),
      ADD_STAT(storeForwardBlockedLoads, statistics::units::Count::get(),
               "Distinct speculative loads blocked by an overlapping older store; SQ and committed-buffer waits count once"),
      ADD_STAT(storeAddressForwardDelayed, statistics::units::Count::get(),
               "SQ forwards whose delivery waited for the modeled store-address timing endpoint"),
      ADD_STAT(selectivePartialWakeups, statistics::units::Count::get(),
               "Tracked loads individually woken after their blocking store"),
      ADD_STAT(selectivePartialSquashedWaits, statistics::units::Count::get(),
               "Tracked partial-overlap loads removed by squash"),
      ADD_STAT(splitStoreAddressFirst, statistics::units::Count::get(),
               "Split stores whose address arrived before their data"),
      ADD_STAT(splitStoreDataFirst, statistics::units::Count::get(),
               "Split stores whose data arrived before their address"),
      ADD_STAT(splitStoreDataWaits, statistics::units::Count::get(),
               "Loads waiting for an older split store's data"),
      ADD_STAT(loadTranslationsReady, statistics::units::Count::get(),
               "Non-prefetch LSQ load requests whose full translation succeeded"),
      ADD_STAT(storeTranslationsReady, statistics::units::Count::get(),
               "Non-prefetch LSQ store requests whose full translation succeeded"),
      ADD_STAT(retainedStoreDataWaits, statistics::units::Count::get(),
               "Overlapping loads waiting for store data with their translated request"),
      ADD_STAT(retainedStoreDataWaitCycles, statistics::units::Cycle::get(),
               "Sum of elapsed cycles for retained store-data waits when woken"),
      ADD_STAT(retainedStoreDataWaitAtLeast4, statistics::units::Count::get(),
               "Retained store-data waits lasting at least four cycles when woken"),
      ADD_STAT(retainedStoreDataResumes, statistics::units::Count::get(),
               "Retained loads resumed without a new IQ or AGU issue"),
      ADD_STAT(retainedStoreAddressResumes, statistics::units::Count::get(),
               "Retained loads resumed after an older store address wait"),
      ADD_STAT(storeAddressReplays, statistics::units::Count::get(),
               "Loads queued for reissue after an older store address wait"),
      ADD_STAT(loadBankConflicts, statistics::units::Count::get(),
               "Load packet attempts delayed by the same-bank limit"),
      ADD_STAT(storeBufferOffloaded, statistics::units::Count::get(),
               "Retired stores transferred to the committed store buffer"),
      ADD_STAT(storeBufferMerged, statistics::units::Count::get(),
               "Retired stores merged into an unsent line entry"),
      ADD_STAT(storeBufferSent, statistics::units::Count::get(),
               "Masked line writes sent by the committed store buffer"),
      ADD_STAT(storeBufferCompleted, statistics::units::Count::get(),
               "Committed store buffer line responses"),
      ADD_STAT(storeBufferLogicalSent, statistics::units::Count::get(),
               "Logical committed stores represented by accepted line requests"),
      ADD_STAT(storeBufferLogicalCompleted, statistics::units::Count::get(),
               "Logical committed stores whose line response returned"),
      ADD_STAT(storeAdmissionLogicalLive, statistics::units::Count::get(),
               "SQ plus uncompleted committed logical stores at the endpoint"),
      ADD_STAT(storeBufferInFlight, statistics::units::Count::get(),
               "Published line groups without a response at the endpoint"),
      ADD_STAT(storeBufferLogicalInFlight, statistics::units::Count::get(),
               "Logical stores in outstanding line groups at the endpoint"),
      ADD_STAT(storeAdmissionLogicalEntryCycles,
               statistics::units::Count::get(),
               "SQ plus uncompleted logical stores sampled each active edge"),
      ADD_STAT(addressReadAttempts, statistics::units::Count::get(),
               "Loads trying a cache-only read before the older store address"),
      ADD_STAT(addressReadLocalRejects, statistics::units::Count::get(),
               "Cache-only reads skipped for credit, port, bank or backpressure"),
      ADD_STAT(addressReadCreditRejects, statistics::units::Count::get(),
               "Cache-only read attempts rejected for lack of an outstanding-read credit"),
      ADD_STAT(addressReadCacheRejects, statistics::units::Count::get(),
               "Cache-only reads rejected at the memory port"),
      ADD_STAT(addressReadAccepted, statistics::units::Count::get(),
               "Accepted cache-only reads during store address waits"),
      ADD_STAT(addressReadResponses, statistics::units::Count::get(),
               "Cache-only read responses discarded without forwarding"),
      ADD_STAT(addressReadLive, statistics::units::Count::get(),
               "Outstanding cache-only reads at this endpoint"),
      ADD_STAT(storeBufferForwardedLoads, statistics::units::Count::get(),
               "Loads fully forwarded from committed store buffer bytes"),
      ADD_STAT(storeBufferPartialWaits, statistics::units::Count::get(),
               "Loads waiting for incomplete committed-store coverage"),
      ADD_STAT(storeBufferEntryCycles, statistics::units::Count::get(),
               "Committed logical stores sampled each active LSQ cycle"),
      ADD_STAT(storeBufferLineEntryCycles, statistics::units::Count::get(),
               "Uncompleted committed store line credits sampled each active LSQ cycle"),
      ADD_STAT(committedStoreLineFullCycles, statistics::units::Cycle::get(),
               "Active cycles with the independent committed line budget full"),
      ADD_STAT(committedStoreLineFullAttempts, statistics::units::Count::get(),
               "Store transfers held in the SQ by the independent line budget"),
      ADD_STAT(sharedStoreEntryCycles, statistics::units::Count::get(),
               "SQ entries plus committed line credits sampled each active LSQ cycle"),
      ADD_STAT(sharedStoreFullCycles, statistics::units::Cycle::get(),
               "Active LSQ cycles with the shared store budget full"),
      ADD_STAT(storeDrainCacheBlocked, statistics::units::Count::get(),
               "Committed store drain attempts stopped by a blocked cache port"),
      ADD_STAT(storeDrainPortBlocked, statistics::units::Count::get(),
               "Committed store drain attempts stopped by store port or width budget"),
      ADD_STAT(ntOpened, statistics::units::Count::get(),
               "New committed WC groups"),
      ADD_STAT(ntMerged, statistics::units::Count::get(),
               "NT stores appended to an open group"),
      ADD_STAT(ntCoveredBytes, statistics::units::Byte::get(),
               "Distinct enabled bytes across sealed NT groups"),
      ADD_STAT(ntCompleted, statistics::units::Count::get(),
               "Publication replies consumed by this core"),
      ADD_STAT(ntWcSlotCycles, statistics::units::Cycle::get(),
               "WC slot cycles including accepted partial writes"),
      ADD_STAT(ntInFlightCycles, statistics::units::Cycle::get(),
               "NT request cycles from admission to publication reply"),
      ADD_STAT(ntWcSlotsLive, statistics::units::Count::get(),
               "WC slots owned at this endpoint"),
      ADD_STAT(ntInFlightLive, statistics::units::Count::get(),
               "NT requests awaiting publication at this endpoint"),
      ADD_STAT(ntOutstandingWaitCycles, statistics::units::Cycle::get(),
               "NT drain stopped by the outstanding limit"),
      ADD_STAT(ntSameLineWaitCycles, statistics::units::Cycle::get(),
               "Only same-line successors remained ready"),
      ADD_STAT(ordinarySameLineWaitCycles, statistics::units::Cycle::get(),
               "Ordinary publication held behind a prior same-line group"),
      ADD_STAT(ntCacheWaitCycles, statistics::units::Cycle::get(),
               "NT drain stopped by downstream backpressure"),
      ADD_STAT(ntPortWaitCycles, statistics::units::Cycle::get(),
               "NT drain stopped by the store port budget"),
      ADD_STAT(ntFenceTailCycles, statistics::units::Cycle::get(),
               "Fence service after all publication replies"),
      ADD_STAT(ntLineGroups, statistics::units::Count::get(),
               "Sealed NT groups accepted by Ruby"),
      ADD_STAT(ntFullLines, statistics::units::Count::get(),
               "Streaming writes with all physical line bytes enabled"),
      ADD_STAT(ntFenceWaitCycles, statistics::units::Cycle::get(),
               "Head store barriers waiting for streaming publication"),
      ADD_STAT(ntSealPressure, statistics::units::Count::get(),
               "Oldest open NT group sealed to free its full WC bank"),
      ADD_STAT(ntCreditWaitCycles, statistics::units::Cycle::get(),
               "Cycles with an NT transfer blocked by line credits"),
      ADD_STAT(ntSendRetries, statistics::units::Count::get(),
               "Rejected NT group sends awaiting a retry"),
      ADD_STAT(ntSendWaitCycles, statistics::units::Cycle::get(),
               "Sum of NT group cycles from seal to Ruby admission"),
      ADD_STAT(ntResponseCycles, statistics::units::Cycle::get(),
               "Sum of NT group cycles from admission to publication ack"),
      ADD_STAT(ntSealFull, statistics::units::Count::get(),
               "NT groups sealed by full byte coverage"),
      ADD_STAT(ntSealSwitch, statistics::units::Count::get(),
               "NT groups sealed by a store type change"),
      ADD_STAT(ntSealFence, statistics::units::Count::get(),
               "NT groups sealed by store barriers"),
      ADD_STAT(ntSealConflict, statistics::units::Count::get(),
               "NT groups sealed for a conflicting access or forced drain"),
      ADD_STAT(ntSealTimeout, statistics::units::Count::get(),
               "NT groups sealed at the residence limit"),
      ADD_STAT(ntResidenceCycles, statistics::units::Cycle::get(),
               "Sum of cycles from first NT byte to seal"),
      ADD_STAT(blockedByCache, statistics::units::Count::get(),
               "Number of times an access to memory failed due to the cache "
               "being blocked"),
      ADD_STAT(storePrepareIssued, statistics::units::Count::get(),
               "Store and locked-read permission probes issued"),
      ADD_STAT(lockedPrepareIssued, statistics::units::Count::get(),
               "Permission probes issued for locked reads"),
      ADD_STAT(lockedOrderReplays, statistics::units::Count::get(),
               "Locked reads awaiting original barrier order after address issue"),
      ADD_STAT(storePrepareSpeculativeIssued, statistics::units::Count::get(),
               "Store preparation requests issued before retirement"),
      ADD_STAT(storePrepareBeforeData, statistics::units::Count::get(),
               "Store preparation requests issued before split data arrived"),
      ADD_STAT(storePrepareReadConflicts, statistics::units::Count::get(),
               "Speculative permission probes deferred by an older same-line read"),
      ADD_STAT(storePrepareSquashed, statistics::units::Count::get(),
               "Squashed stores that had issued a preparation request"),
      ADD_STAT(storePrepareBlocked, statistics::units::Count::get(),
               "Buffer-mode permission prefetches rejected for retry"),
      ADD_STAT(storeOverwriteElisions, statistics::units::Count::get(),
               "Committed stores elided by a consecutive full overwrite"),
      ADD_STAT(storeSameLineConcurrentIssued, statistics::units::Count::get(),
               "TSO stores sent while an older same-line store is in flight"),
      ADD_STAT(storeOrderedCrossLineIssued, statistics::units::Count::get(),
               "Ordered TSO stores sent with a prior different line in flight"),
      ADD_STAT(loadToUse, statistics::units::Cycle::get(),
               "Distribution of cycle latency between the "
               "first time a load is issued and its completion"),
      ADD_STAT(addedLoadsAndStores, statistics::units::Count::get(),
               "Number of loads and stores written to the Load Store Queue"),
      ADD_STAT(lqAvgOccupancy, statistics::units::Ratio::get(),
               "Average LQ Occupancy (UsedSlots/TotalSlots)"),
      ADD_STAT(sqAvgOccupancy, statistics::units::Ratio::get(),
               "Average SQ Occupancy (UsedSlots/TotalSlots)")
{
    loadToUse
        .init(0, 299, 10)
        .flags(statistics::nozero);

    lqAvgOccupancy.precision(2);

    sqAvgOccupancy.precision(2);
}

void
LSQUnit::setDcachePort(RequestPort *dcache_port)
{
    dcachePort = dcache_port;
}

void
LSQUnit::drainSanityCheck() const
{
    assert(!addressReadsInFlight);
    assert(demandLoads.empty());
    for (int i = 0; i < loadQueue.capacity(); ++i)
        assert(!loadQueue[i].valid());

    assert(storesToWB == 0);
    assert(tsoStoresInFlight == 0);
    assert(committedStoreBuffer.empty());
    assert(committedStores == 0);
    assert(readyStoreLines == 0);
    assert(!ntInFlight && !ntSlots());
    assert(nextNtSeal == MaxTick);
    assert(selectiveBlockedLoads.empty());
    assert(capacityReadLines.empty());
    assert(capacityReadLineCounts.empty());
}

void
LSQUnit::takeOverFrom()
{
    resetState();
}

void
LSQUnit::insert(const DynInstPtr &inst)
{
    assert(inst->isMemRef());

    assert(inst->isLoad() || inst->isStore() || inst->isAtomic());

    if (inst->isLoad()) {
        insertLoad(inst);
    } else {
        insertStore(inst);
    }

    inst->setInLSQ();
}

void
LSQUnit::insertLoad(const DynInstPtr &load_inst)
{
    assert(!loadQueue.full());
    assert(loadQueue.size() < loadQueue.capacity());
    ++stats.addedLoadsAndStores;

    DPRINTF(LSQUnit, "Inserting load PC %s, idx:%i [sn:%lli]\n",
            load_inst->pcState(), loadQueue.tail(), load_inst->seqNum);

    /* Grow the queue. */
    loadQueue.advance_tail();

    load_inst->sqIt = storeQueue.end();

    assert(!loadQueue.back().valid());
    loadQueue.back().set(load_inst);
    load_inst->lqIdx = loadQueue.tail();
    assert(load_inst->lqIdx > 0);
    load_inst->lqIt = loadQueue.getIterator(load_inst->lqIdx);

    stats.lqAvgOccupancy = queueOccupancy(loadQueue);

    // hardware transactional memory
    // transactional state and nesting depth must be tracked
    // in the in-order part of the core.
    if (load_inst->isHtmStart()) {
        htmStarts++;
        DPRINTF(HtmCpu, ">> htmStarts++ (%d) : htmStops (%d)\n",
                htmStarts, htmStops);

        const int htm_depth = htmStarts - htmStops;
        const auto& htm_cpt = cpu->tcBase(lsqID)->getHtmCheckpointPtr();
        auto htm_uid = htm_cpt->getHtmUid();

        // for debugging purposes
        if (!load_inst->inHtmTransactionalState()) {
            htm_uid = htm_cpt->newHtmUid();
            DPRINTF(HtmCpu, "generating new htmUid=%u\n", htm_uid);
            if (htm_depth != 1) {
                DPRINTF(HtmCpu,
                    "unusual HTM transactional depth (%d)"
                    " possibly caused by mispeculation - htmUid=%u\n",
                    htm_depth, htm_uid);
            }
        }
        load_inst->setHtmTransactionalState(htm_uid, htm_depth);
    }

    if (load_inst->isHtmStop()) {
        htmStops++;
        DPRINTF(HtmCpu, ">> htmStarts (%d) : htmStops++ (%d)\n",
                htmStarts, htmStops);

        if (htmStops==1 && htmStarts==0) {
            DPRINTF(HtmCpu,
            "htmStops==1 && htmStarts==0. "
            "This generally shouldn't happen "
            "(unless due to misspeculation)\n");
        }
    }
}

void
LSQUnit::insertStore(const DynInstPtr& store_inst)
{
    storePrepareChanged = true;
    // Make sure it is not full before inserting an instruction.
    assert(!storeQueue.full());
    assert(storeQueue.size() < storeQueue.capacity());
    ++stats.addedLoadsAndStores;

    DPRINTF(LSQUnit, "Inserting store PC %s, idx:%i [sn:%lli]\n",
            store_inst->pcState(), storeQueue.tail(), store_inst->seqNum);
    storeQueue.advance_tail();

    store_inst->sqIdx = storeQueue.tail();
    store_inst->sqIt = storeQueue.getIterator(store_inst->sqIdx);

    store_inst->lqIdx = loadQueue.tail() + 1;
    assert(store_inst->lqIdx > 0);
    store_inst->lqIt = loadQueue.end();

    storeQueue.back().set(store_inst);

    stats.sqAvgOccupancy = queueOccupancy(storeQueue);
}

void
LSQUnit::insertStoreData(const DynInstPtr &inst)
{
    // Dispatch is in program order. A split store has exactly one SQ
    // reservation, made by its address before either action may issue.
    panic_if(storeQueue.empty(), "Store data without an SQ reservation");
    auto &entry = storeQueue.back();
    const auto &address = entry.instruction();
    panic_if(!address->isStoreAddress() || entry.dataInstruction() ||
             address->macroInstance != inst->macroInstance ||
             address->macroop != inst->macroop ||
             address->pcState().instAddr() != inst->pcState().instAddr(),
             "Store data does not match the dispatched store address");
    entry.dataInstruction() = inst;
    inst->sqIdx = address->sqIdx;
    inst->sqIt = address->sqIt;
}

Fault
LSQUnit::writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size)
{
    auto &entry = storeQueue[inst->sqIdx];
    panic_if(!entry.valid() || entry.dataInstruction() != inst ||
             !entry.instruction()->isStoreAddress(),
             "Store data writes a stale SQ entry");
    panic_if(size > SQEntry::DataSize ||
             (entry.addressReady() && entry.size() != size),
             "Store address and data sizes disagree");
    std::memcpy(entry.data(), data, size);
    if (!entry.dataReady() && !entry.addressReady())
        ++stats.splitStoreDataFirst;
    entry.dataBytes() = size;
    entry.acceptData();
    wakeSelectiveBlockedLoads(entry.instruction()->seqNum, WaitFor::Data);
    return NoFault;
}

DynInstPtr
LSQUnit::getMemDepViolator()
{
    DynInstPtr temp = memDepViolator;

    memDepViolator = NULL;

    return temp;
}

unsigned
LSQUnit::numFreeLoadEntries()
{
        DPRINTF(LSQUnit, "LQ size: %d, #loads occupied: %d\n",
                loadQueue.capacity(), loadQueue.size());
        return loadQueue.capacity() - loadQueue.size();
}

unsigned
LSQUnit::numFreeStoreEntries()
{
    DPRINTF(LSQUnit, "SQ size: %d, #stores occupied: %d\n",
            storeQueue.capacity(), storeQueue.size());
    const size_t used = usedStoreAdmissionEntries();
    assert(used <= storeQueue.capacity());
    return storeQueue.capacity() - used;
}

size_t
LSQUnit::usedStoreAdmissionEntries() const
{
    if (committedStoreBuffer.empty() || committedStoreBuffer.front().streaming)
        return storeQueue.size();
    // A WB group may contain several stores even though one merged packet
    // will publish their bytes. NT combining uses separate WC credits.
    if (retainStoreEntries)
        return storeQueue.size() + committedStores;
    if (committedStoreLineCapacity)
        return storeQueue.size();
    return storeQueue.size() + committedStoreBuffer.size();
}

void
LSQUnit::LSQUnitStats::accountNt()
{
    // Integrate the old counts up to this core edge. A reply may wake
    // an idle core after many cycles. A snapshot just cuts the interval.
    const uint64_t now = unit.cpu->curCycle();
    const uint64_t elapsed = now - lastNtCycle;
    ntWcSlotCycles += unit.ntSlots() * elapsed;
    ntInFlightCycles += unit.ntInFlight * elapsed;
    if (unit.ntSlots() == 2 * unit.ntBankSlots)
        committedStoreLineFullCycles += elapsed;
    lastNtCycle = now;
}

void
LSQUnit::LSQUnitStats::preDumpStats()
{
    accountNt();
    statistics::Group::preDumpStats();
}

void
LSQUnit::LSQUnitStats::resetStats()
{
    statistics::Group::resetStats();
    lastNtCycle = unit.cpu->curCycle();
}

void
LSQUnit::sampleStoreOccupancy(uint64_t cycles)
{
    const auto used = usedStoreAdmissionEntries();
    assert(used <= storeQueue.capacity());
    stats.storeBufferEntryCycles += committedStoreCount() * cycles;
    stats.storeAdmissionLogicalEntryCycles +=
        (storeQueue.size() + committedStores) * cycles;
    stats.storeBufferLineEntryCycles += committedStoreBuffer.size() * cycles;
    stats.sharedStoreEntryCycles += (storeQueue.size() + committedStoreBuffer.size()) * cycles;
    if ((retainStoreEntries || !committedStoreLineCapacity) &&
        used == storeQueue.capacity())
        stats.sharedStoreFullCycles += cycles;
    if (committedStoreLineCapacity && !committedStoreBuffer.empty() &&
        !committedStoreBuffer.front().streaming &&
        committedStoreBuffer.size() == committedStoreLineCapacity)
        stats.committedStoreLineFullCycles += cycles;
}

void
LSQUnit::watchDemandLoad(LSQRequest *request)
{
    assert(!request->demandPosition);
    request->demandPosition = demandLoads.size();
    demandLoads.push_back(request);
}

void
LSQUnit::forgetDemandLoad(LSQRequest *request)
{
    if (!request->demandPosition)
        return;

    const auto i = *request->demandPosition;
    assert(i < demandLoads.size() && demandLoads[i] == request);
    demandLoads[i] = demandLoads.back();
    demandLoads[i]->demandPosition = i;
    demandLoads.pop_back();
    request->demandPosition.reset();
}

unsigned
LSQUnit::demandLoadStages()
{
    unsigned stages = 0;
    for (size_t i = demandLoads.size(); i != 0; --i) {
        auto *request = demandLoads[i - 1];
        const auto &inst = request->_inst;
        assert(!request->isReleased());
        // Execution and squash are terminal for this request. A replay
        // with a replacement request obtains a new position at install.
        if (inst->isSquashed() || inst->isExecuted()) {
            forgetDemandLoad(request);
            continue;
        }
        if (inst->fault != NoFault || inst->savedRequest != request)
            continue;
        if (!request->isTranslationComplete()) {
            stages |= LSQ::LoadTranslationStage;
        } else if (request->outstandingPackets()) {
            stages |= LSQ::LoadResponseStage;
        } else if (request->isComplete()) {
            stages |= LSQ::LoadCompletionStage;
        } else {
            stages |= LSQ::LoadAdmissionStage;
            if (cpu->collectLoadStoreAddressWait && inst->lqIdx >= 0) {
                const auto &wait = loadQueue[inst->lqIdx].storeWait;
                if (wait && wait->reason == WaitFor::Address &&
                    wait->retained == request && wait->service.waiting())
                    stages |= LSQ::LoadStoreAddressWaitStage;
            }
        }
    }
    return stages;
}

bool
LSQUnit::hasDemandLoadOperandWait() const
{
    for (const auto &entry : loadQueue) {
        if (!entry.valid() || entry.storeWait)
            continue;
        const auto &inst = entry.instruction();
        if (inst->isIssued() || inst->isExecuted() || inst->isSquashed() ||
            inst->isDataPrefetch() || inst->isNonSpeculative() ||
            inst->isAtomic() || inst->translationStarted() ||
            inst->fault != NoFault || inst->savedRequest)
            continue;
        for (size_t source = 0; source < inst->numSrcs(); ++source) {
            if (!inst->readySrcIdx(source))
                return true;
        }
    }
    return false;
}

void
LSQUnit::checkSnoop(PacketPtr pkt)
{
    // Should only ever get invalidations in here
    assert(pkt->isInvalidate());

    const auto origin = pkt->req->getExtension<CacheEvictionOrigin>();
    const bool local_capacity = origin && origin->localCapacity;
    if (local_capacity)
        ++stats.localCapacityEvictions;
    else
        ++stats.coherenceInvalidations;
    DPRINTF(LSQUnit, "Got snoop for address %#x local capacity %d\n",
            pkt->getAddr(), local_capacity);

    const Addr snoop_line = pkt->getAddr() & cacheBlockMask;
    for (auto &entry : committedStoreBuffer) {
        if (entry.line == snoop_line)
            sealNtLine(entry, stats.ntSealConflict);
        if (entry.progress.issued() && !entry.progress.returned() &&
            entry.line == snoop_line)
            entry.invalidated = true;
    }

    for (int x = 0; x < cpu->numContexts(); x++) {
        gem5::ThreadContext *tc = cpu->getContext(x);
        bool no_squash = cpu->thread[x]->noSquashFromTC;
        cpu->thread[x]->noSquashFromTC = true;
        tc->getIsaPtr()->handleLockedSnoop(pkt, cacheBlockMask);
        cpu->thread[x]->noSquashFromTC = no_squash;
    }

    if (loadQueue.empty())
        return;

    auto iter = loadQueue.begin();

    Addr invalidate_addr = pkt->getAddr() & cacheBlockMask;

    DynInstPtr ld_inst = iter->instruction();
    assert(ld_inst);
    LSQRequest *request = iter->request();

    // Check that this snoop didn't just invalidate our lock flag
    if (ld_inst->effAddrValid() && request &&
        request->isCacheBlockHit(invalidate_addr, cacheBlockMask)
        && ld_inst->memReqFlags & Request::LLSC) {
        ld_inst->tcBase()->getIsaPtr()->handleLockedSnoopHit(ld_inst.get());
    }

    // The directory can forget a replaced private copy. Keep a bounded
    // observation for each affected live read, rather than replaying on
    // replacement itself. Real Ruby writes notify these observations.
    bool older_read_pending = !ld_inst->isExecuted();
    bool force_squash = false;

    while (++iter != loadQueue.end()) {
        ld_inst = iter->instruction();
        assert(ld_inst);
        request = iter->request();
        const bool preserve_read_observation = older_read_pending;
        older_read_pending |= !ld_inst->isExecuted();
        if (!ld_inst->effAddrValid() || ld_inst->strictlyOrdered() || !request)
            continue;

        DPRINTF(LSQUnit, "-- inst [sn:%lli] to pktAddr:%#x\n",
                    ld_inst->seqNum, invalidate_addr);

        if (force_squash ||
            request->isCacheBlockHit(invalidate_addr, cacheBlockMask)) {
            if (local_capacity) {
                if (preserve_read_observation)
                    rememberCapacityRead(ld_inst->seqNum, invalidate_addr);
                continue;
            }
            // TSO preserves load order, so replay this load and the
            // younger loads after an invalidating snoop.
            force_squash = true;
            DPRINTF(LSQUnit, "Conflicting load at addr %#x [sn:%lli]\n",
                    pkt->getAddr(), ld_inst->seqNum);
            ld_inst->fault = std::make_shared<ReExec>();
            ld_inst->replayCause = RecoveryCause::Snoop;
            request->invalidate();
        }
    }
    return;
}

void
LSQUnit::rememberCapacityRead(InstSeqNum sequence, Addr line)
{
    if (!capacityReadLines[sequence].insert(line).second)
        return;
    if (capacityReadLineCounts[line]++ == 0)
        cpu->system->capacityReadObservations.subscribe(line, this);
    ++stats.capacityReadRegistrations;
}

void
LSQUnit::releaseCapacityRead(InstSeqNum sequence)
{
    auto found = capacityReadLines.find(sequence);
    if (found == capacityReadLines.end())
        return;
    for (const Addr line : found->second) {
        auto count = capacityReadLineCounts.find(line);
        assert(count != capacityReadLineCounts.end() && count->second);
        if (--count->second == 0) {
            cpu->system->capacityReadObservations.unsubscribe(line, this);
            capacityReadLineCounts.erase(count);
        }
    }
    capacityReadLines.erase(found);
}

void
LSQUnit::notifyCapacityReadWrite(Addr line, const RequestPtr &writer)
{
    // Own-thread buffered stores retain their LSQ byte-provenance checks.
    if (writer->hasContextId() &&
        writer->contextId() == cpu->tcBase(lsqID)->contextId())
        return;
    ++stats.capacityReadWrites;
    DPRINTF(LSQUnit, "Observed real write after capacity loss at %#x\n", line);
    auto request = std::make_shared<Request>(
        line, cpu->cacheLineSize(), 0, Request::funcRequestorId);
    Packet packet(request, MemCmd::InvalidateReq);
    checkSnoop(&packet);
}

void
LSQUnit::beginLoadObservation(const DynInstPtr &inst)
{
    if (!inst->isLoad() || inst->isDataPrefetch())
        return;
    auto &entry = loadQueue[inst->lqIdx];
    entry.observing = true;
    entry.physicalReady = entry.addressWaitObserved = false;
    entry.physicalLines.clear();
    entry.forwardingSource.reset();
    entry.partial.reset();
}

void
LSQUnit::refreshLoadCoverage(const DynInstPtr &inst)
{
    if (!inst->isLoad() || !inst->savedRequest)
        return;
    auto &entry = loadQueue[inst->lqIdx];
    if (entry.observing)
        entry.physicalReady = inst->savedRequest->physicalLineMasks(
            entry.physicalLines);
}

void
LSQUnit::translationComplete(const DynInstPtr &inst)
{
    if (inst->isStore() || inst->isAtomic())
        storePrepareChanged = true;
    if (inst->getFault() == NoFault && !inst->isDataPrefetch()) {
        if (inst->isLoad())
            ++stats.loadTranslationsReady;
        else if (inst->isStore() || inst->isAtomic())
            ++stats.storeTranslationsReady;
    }
    lsq->translationComplete(inst);
}

Fault
LSQUnit::checkStoreViolations(LoadQueue::iterator load_it,
                              const DynInstPtr &store)
{
    const auto &producer = storeQueue[store->sqIdx];
    if (!store->savedRequest || store->savedRequest->hasStaleTranslation() ||
        !producer.physicalReady)
        return NoFault;
    const auto &store_lines = producer.physicalLines;

    for (; load_it != loadQueue.end(); ++load_it) {
        const auto &load = load_it->instruction();
        if (!load->effAddrValid() || load->strictlyOrdered() ||
            !load_it->physicalReady)
            continue;

        const auto &source = load_it->forwardingSource;
        const auto &partial = load_it->partial;
        if (!partial && source && *source >= store->seqNum)
            continue;

        if (!PhysicalLineCoverage::intersects(load_it->physicalLines,
                                              store_lines))
            continue;
        auto *request = load_it->request();
        if (request && (request->hasStaleTranslation() ||
            request->mainReq()->isSecure() !=
                store->savedRequest->mainReq()->isSecure()))
            continue;

        const bool forwarded = source.has_value();
        const bool executed = load->isExecuted();
        const bool returned = request && request->hasReturnedData();
        const auto outstanding = request ? request->outstandingPackets() : 0;
        // A parked load has not consumed a stale value. A sampled fragment of
        // a split load remains subject to ordering before result delivery.
        if (!executed && !forwarded && !outstanding && !returned)
            continue;

        if (partial) {
            const auto &bytes = *partial;
            assert(source);
            bool shadowed = true;
            for (unsigned byte = 0; byte < bytes.mask.size(); ++byte) {
                const Addr addr = bytes.physicalStart + byte;
                const auto seq = bytes.highSource &&
                    byte >= bytes.mask.size() / 2 ? bytes.highSource : *source;
                if (PhysicalLineCoverage::containsByte(store_lines, addr) &&
                    (!bytes.mask[byte] || seq < store->seqNum)) {
                    shadowed = false;
                    break;
                }
            }
            if (shadowed)
                continue;
        }

        // Retain the oldest violation so IEW restarts at the correct load.
        if (memDepViolator && load->seqNum > memDepViolator->seqNum)
            break;

        DPRINTF(MemoryOrdering,
            "store-sn=%llu store-pc=%s store-va=%#llx store-size=%u "
            "load-sn=%llu load-pc=%s load-va=%#llx load-size=%u "
            "executed=%u outstanding=%u returned=%u "
            "full-forward=%u full-source=%llu partial-forward=%u\n",
            store->seqNum, store->pcState(), store->effAddr, store->effSize,
            load->seqNum, load->pcState(), load->effAddr, load->effSize,
            executed, outstanding, returned,
            source && !partial, !partial ? source.value_or(0) : 0,
            partial.has_value());
        memDepViolator = load;
        ++stats.memOrderViolation;
        if (executed)
            ++stats.storeOrderCandidateExecuted;
        else if (forwarded)
            ++stats.storeOrderCandidateForwarded;
        else if (returned)
            ++stats.storeOrderCandidateReturned;
        else if (outstanding)
            ++stats.storeOrderCandidateOutstanding;
        if (!executed && returned)
            ++stats.returnedLoadOrderViolations;

        return std::make_shared<GenericISA::M5PanicFault>(
            "Detected fault with inst [sn:%lli] and [sn:%lli] at address %#x\n",
            store->seqNum, load->seqNum, load->effAddr);
    }
    return NoFault;
}

void
LSQUnit::noteSplitTranslation(const std::vector<RequestPtr> &fragments)
{
    if (!cpu->collectSplitTranslationDiagnostic)
        return;
    for (size_t i = 1; i < fragments.size(); ++i) {
        const auto &previous = fragments[i - 1];
        const auto &next = fragments[i];
        if (next->getPaddr() != previous->getPaddr() +
            next->getVaddr() - previous->getVaddr()) {
            ++stats.noncontiguousTranslations;
            break;
        }
    }
}

Fault
LSQUnit::executeLoad(const DynInstPtr &inst)
{
    assert(!inst->isSquashed());
    Fault load_fault = NoFault;
    auto finished = [&] { return inst->isExecuted(); };
    auto issue = [&] {
        // Retained loads retry read() directly and remain in the same wait;
        // this path is an actual issue through the scheduler and AGU.
        if (inst->lqIdx >= 0 && !inst->translationStarted()) {
            auto &entry = loadQueue[inst->lqIdx];
            if (entry.storeWait) {
                // The replay survived actual IQ and address service admission.
                entry.storeWait->service.granted();
                if (entry.storeWait->reason == WaitFor::Publication)
                    ++cpu->loadBlockedStats.publicationReissues;
                entry.storeWait.reset();
            }
            entry.beginLoadIssue();
        }
        load_fault = inst->initiateAcc();
    };
    auto subscribed = [&] {
        return inst->lqIdx >= 0 && bool(loadQueue[inst->lqIdx].storeWait);
    };
    auto masked = [&] { return !load_fault && !inst->readMemAccPredicate(); };
    auto suppress = [&] {
        assert(inst->readPredicate());
        inst->setExecuted();
        inst->completeAcc(nullptr);
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
        if (inst->lqIdx >= 0) {
            LSQRequest *request = loadQueue[inst->lqIdx].request();
            if (request) {
                // No packet or translation response will arrive for this
                // short-circuited access.  Drop the LSQ's request pointer here
                // after the instruction has completed its execute-stage work,
                // so the request no longer keeps the DynInst alive.
                loadQueue[inst->lqIdx].setRequest(nullptr);
                request->discard();
                inst->clearRequest();
            }
        }
    };
    auto translating = [&] { return !load_fault && inst->isTranslationDelayed(); };
    auto prefix = [&] {
        return load_fault && inst->translationCompleted() &&
               inst->savedRequest && inst->savedRequest->isPartialFault() &&
               !inst->savedRequest->isComplete();
    };
    auto deferFault = [&] { load_fault = NoFault; };
    auto failed = [&] { return load_fault || !inst->readPredicate(); };
    auto toHead = [&] {
        // Send this instruction to commit, also make sure iew stage
        // realizes there is activity.  Mark it as executed unless it
        // is a strictly ordered load that needs to hit the head of
        // commit.
        if (!inst->readPredicate())
            inst->forwardOldRegs();
        DPRINTF(LSQUnit, "Load [sn:%lli] not executed from %s\n",
                inst->seqNum,
                (load_fault != NoFault ? "fault" : "predication"));
        if (!(inst->hasRequest() && inst->strictlyOrdered()) ||
            inst->isAtCommit()) {
            inst->setExecuted();
        }
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
    };
    // A successful translation prefix may still depend on an older store.
    // Only its final data response (or its real replay) may expose a fault.
    if (!finished()) {
        issue();
        if (subscribed())
            deferFault();
        else if (masked())
            suppress();
        else if (!translating()) {
            if (prefix())
                deferFault();
            else if (failed())
                toHead();
        }
    }
    return load_fault;
}

static bool
streamingInstruction(const DynInstPtr &inst)
{
    return inst->macroop && inst->macroop->nonTemporalStore();
}

Fault
LSQUnit::executeStore(const DynInstPtr &store_inst)
{
    assert(!storeQueue.empty() && !store_inst->isSquashed());
    const auto store_idx = store_inst->sqIdx;
    auto loadIt = store_inst->lqIt;
    Fault store_fault = NoFault;
    auto address = [&] {
        storePrepareChanged = true;
        store_fault = store_inst->initiateAcc();
    };
    auto translating = [&] { return !store_fault && store_inst->isTranslationDelayed(); };
    auto suppressed = [&] { return !store_inst->readPredicate(); };
    auto forward = [&] { store_inst->forwardOldRegs(); };
    auto empty = [&] { return storeQueue[store_idx].size() == 0; };
    auto atomic = [&] { return store_inst->isAtomic(); };
    auto toHead = [&] {
        if (!(store_inst->hasRequest() && store_inst->strictlyOrdered()) ||
            store_inst->isAtCommit())
            store_inst->setExecuted();
        iewStage->instToCommit(store_inst);
        iewStage->activityThisCycle();
    };
    auto markCode = [&] {
        assert(!store_fault);
        // Younger instructions can already have been decoded while this store's
        // address was unresolved. Mark same-line code for precise re-execution;
        // the store's own remaining fused members must stay intact.
        if (storeQueue[store_idx].hasRequest()) {
            for (const auto &request : storeQueue[store_idx].request()->_reqs) {
                if (!request || !request->hasPaddr() || !request->getSize())
                    continue;
                const Addr first = request->getPaddr() & cacheBlockMask;
                const Addr last = (request->getPaddr() + request->getSize() - 1) &
                                  cacheBlockMask;
                for (Addr block = first;; block += cacheLineSize()) {
                    cpu->noteCodeWrite(store_inst->threadNumber,
                                       store_inst->retirementEnd(), block);
                    if (block == last) break;
                }
            }
        }
    };
    auto authorized = [&] { return store_inst->isStoreConditional() || atomic(); };
    auto permit = [&] {
        storeQueue[store_idx].publication.permit();
        ++storesToWB;
    };
    auto resolve = [&] {
        wakeSelectiveBlockedLoads(store_inst->seqNum, WaitFor::Address, store_inst);

        store_fault = checkStoreViolations(loadIt, store_inst);
    };
    address();
    if (!translating()) {
        if (suppressed()) {
            forward();
        } else if (empty()) {
            // A masked store has no address to resolve. Release address
            // waiters now, without publishing a store or checking aliases.
            if (!store_fault && !store_inst->readMemAccPredicate())
                wakeSelectiveBlockedLoads(store_inst->seqNum, WaitFor::Address);
            if (atomic())
                toHead();
        } else {
            markCode();
            if (authorized())
                permit();
            resolve();
            // The address and data may already be used by younger
            // accesses. Delay only the final notification to Commit.
            if (storeCompletionCycles && !store_fault &&
                isOrdinaryStore(store_inst->sqIt) &&
                !streamingInstruction(store_inst)) {
                store_inst->completionNotBefore = std::max(
                    store_inst->completionNotBefore,
                    cpu->clockEdge(storeCompletionCycles));
            }
        }
    }
    return store_fault;
}

bool
LSQUnit::hasPendingCodeWrite(Addr physical_block)
{
    const Addr block = physical_block & cacheBlockMask;
    for (auto &entry : storeQueue) {
        if (!entry.valid() || entry.publication.completed() ||
            !entry.hasRequest())
            continue;
        for (const auto &request : entry.request()->_reqs) {
            if (!request || !request->hasPaddr() || !request->getSize())
                continue;
            const Addr first = request->getPaddr() & cacheBlockMask;
            const Addr last = (request->getPaddr() + request->getSize() - 1) &
                              cacheBlockMask;
            if (first <= block && block <= last)
                return true;
        }
    }
    for (const auto &entry : committedStoreBuffer) {
        if (!entry.progress.returned() && entry.line == block)
            return true;
    }
    return false;
}

void
LSQUnit::commitLoad()
{
    assert(loadQueue.front().valid());

    DynInstPtr inst = loadQueue.front().instruction();
    releaseCapacityRead(inst->seqNum);
    if (!inst->isSquashed() && (inst->memReqFlags & Request::REP_BULK)) {
        ++stats.repReadBatches;
        stats.repReadBytes += inst->effSize;
    }

    DPRINTF(LSQUnit, "Committing head load instruction, PC %s\n",
            inst->pcState());

    // Update histogram with memory latency from load
    // Only take latency from load demand that where issued and did not fault
    if (!inst->isInstPrefetch() && !inst->isDataPrefetch()
            && inst->firstIssue != -1
            && inst->lastWakeDependents != -1) {
        stats.loadToUse.sample(cpu->ticksToCycles(
                    inst->lastWakeDependents - inst->firstIssue));
    }

    loadQueue.front().clear();
    loadQueue.pop_front();

    stats.lqAvgOccupancy = queueOccupancy(loadQueue);
}

void
LSQUnit::commitLoads(InstSeqNum &youngest_inst)
{
    assert(loadQueue.size() == 0 || loadQueue.front().valid());

    while (loadQueue.size() != 0 && loadQueue.front().instruction()->seqNum
            <= youngest_inst) {
        commitLoad();
    }
}

void
LSQUnit::commitStores(InstSeqNum &youngest_inst)
{
    assert(storeQueue.size() == 0 || storeQueue.front().valid());

    // Entries before the send cursor have already received permission.
    for (auto it = storeWBIt; it != storeQueue.end(); ++it) {
        auto &x = *it;
        assert(x.valid());
        // Mark any stores that are now committed and have not yet
        // been marked as able to write back.
        if (!x.publication.authorized()) {
            InstSeqNum publication_seq = x.instruction()->seqNum;
            if (x.instruction()->isStoreAddress()) {
                if (!x.dataInstruction())
                    break;
                publication_seq = x.dataInstruction()->seqNum;
            }
            if (publication_seq > youngest_inst) {
                break;
            }
            panic_if(x.instruction()->isStoreAddress() && x.size() != 0 &&
                     !x.operandsReady(),
                     "Retired split store lacks address or data");
            DPRINTF(LSQUnit, "Marking store as able to write back, PC "
                    "%s [sn:%lli]\n",
                    x.instruction()->pcState(),
                    x.instruction()->seqNum);

            x.publication.permit();
            storePrepareChanged = true;

            if (x.instruction()->memReqFlags & Request::REP_BULK) {
                ++stats.repWriteBatches;
                stats.repWriteBytes += x.size();
            }

            ++storesToWB;
        }
    }
}

bool
LSQUnit::isOrdinaryStore(StoreQueue::iterator entry)
{
    if (!entry.dereferenceable() || !entry->valid() ||
        !entry->size() || !entry->hasRequest() || entry->isAllZeros())
        return false;
    const auto &inst = entry->instruction();
    auto *request = entry->request();
    if (!inst->isStore() || inst->isStoreConditional() || inst->isAtomic() ||
        inst->isDataPrefetch() || inst->inHtmTransactionalState() ||
        inst->isReadBarrier() || inst->isWriteBarrier() || request->isSplit())
        return false;
    const auto req = request->mainReq();
    // A locked x86 RMW store may not carry the DynInst atomic flag. Its
    // request flags still require Ruby's paired locked read/write protocol;
    // a synthetic masked line write cannot replace that original request.
    return req->hasPaddr() && req->hasVaddr() && !req->hasNoAddr() &&
        !req->isMasked() && !req->isLLSC() && !req->isAtomic() &&
        !req->isReadModifyWrite() &&
        !req->isSwap() && !req->isMemMgmt() && !req->isRelease() &&
        !req->isLocalAccess() &&
        !req->isUncacheable() && !req->isStrictlyOrdered() &&
        !req->isCacheMaintenance() && !(req->getFlags() & Request::STORE_NO_DATA);
}

bool
LSQUnit::isCoalescibleStore(StoreQueue::iterator entry)
{
    return entry.dereferenceable() && entry->publication.authorized() &&
        isOrdinaryStore(entry);
}

void
LSQUnit::sealNtLine(CommittedStoreEntry &entry, statistics::Scalar &reason)
{
    if (!entry.progress.combining())
        return;
    entry.progress.sealLine();
    ntBanks[ntBank(entry.line)].seal();
    ++readyStoreLines;
    ++reason;
    stats.ntCoveredBytes += entry.enabledBytes;
    stats.ntResidenceCycles += cpu->ticksToCycles(curTick() - entry.phaseStart);
    entry.phaseStart = curTick();
    cpu->activityThisCycle();
    cpu->refreshPipelineWake();
}

void
LSQUnit::sealAllNt(statistics::Scalar &reason)
{
    if (nextNtSeal == MaxTick)
        return;
    for (auto &entry : committedStoreBuffer)
        sealNtLine(entry, reason);
    nextNtSeal = MaxTick;
}

void
LSQUnit::expireNtLines()
{
    // Opening order is deadline order. Early seals can leave one harmless
    // early wakeup, but appending bytes can never extend a deadline.
    nextNtSeal = MaxTick;
    for (auto &entry : committedStoreBuffer) {
        if (!entry.progress.combining())
            continue;
        const Tick due = entry.phaseStart + cpu->cyclesToTicks(ntMaxResidence);
        if (due > curTick()) {
            nextNtSeal = due;
            break;
        }
        sealNtLine(entry, stats.ntSealTimeout);
    }
}

bool
LSQUnit::waitForStoreDrain(bool fence, bool allowBuffered)
{
    // offloadCommittedStores prevents mixing streaming and ordinary groups.
    // A retired store waiting for a transfer slot has the same ordering as
    // one already buffered. Exclude direct/in-flight and special requests.
    if (allowBuffered && (!fence || curTick() >= ntFenceReady) &&
        !cpu->checker &&
        (committedStoreBuffer.empty() || !committedStoreBuffer.front().streaming) &&
        storeWBIt == storeQueue.begin()) {
        int pending = storesToWB;
        for (auto it = storeWBIt; pending && it != storeQueue.end(); ++it) {
            if (!canTransferStore(it) || streamingInstruction(it->instruction()))
                break;
            --pending;
        }
        if (!pending)
            return false;
    }
    if (!committedStoreBuffer.empty() && committedStoreBuffer.front().streaming) {
        // Let older SQ entries contribute their bytes first.
        if (!storesToWB)
            sealAllNt(fence ? stats.ntSealFence : stats.ntSealConflict);
        if (fence)
            ++stats.ntFenceWaitCycles;
    }
    if (hasStoresToWB())
        return true;

    // Visibility is established by Ruby. The fence can overlap its local
    // service with publication and only pays the remaining interval once.
    if (fence && curTick() < ntFenceReady) {
        ++stats.ntFenceTailCycles;
        cpu->activityThisCycle();
        return true;
    }
    return false;
}

LSQUnit::CommittedStoreEntry *
LSQUnit::latestStoreGroup(Addr line, bool streaming)
{
    // Ordinary stores only merge at the tail. NT may revisit open lines,
    // but never through a newer sealed group of the same address.
    for (auto it = committedStoreBuffer.rbegin();
         it != committedStoreBuffer.rend(); ++it) {
        if (it->line == line)
            return &*it;
        if (!streaming)
            break;
    }
    return nullptr;
}

bool
LSQUnit::canTransferStore(StoreQueue::iterator entry)
{
    return isCoalescibleStore(entry) && entry->publication.eligible() &&
        !entry->request()->isAnyOutstandingRequest();
}

void
LSQUnit::relieveNtPressure(unsigned remaining)
{
    ++stats.ntCreditWaitCycles;
    // Count only the contiguous prefix that could transfer this cycle.
    // Do not advance the SQ cursor, allocate groups or expose any bytes.
    unsigned demand[2] = {};
    std::array<Addr, StoreTransferWidth> lines;
    auto cursor = storeWBIt;
    remaining = std::min(remaining, unsigned(storesToWB));
    for (unsigned i = 0; i < remaining; ++i, ++cursor) {
        if (i && (!canTransferStore(cursor) ||
                  !streamingInstruction(cursor->instruction()) ||
                  !ordinaryUserWriteBack(cursor->request())))
            break;
        const auto &req = cursor->request()->mainReq();
        const Addr line = req->getPaddr() & cacheBlockMask;
        if (std::find(lines.begin(), lines.begin() + i, line) !=
                lines.begin() + i)
            break;
        lines[i] = line;
        // A merge spends one transfer position, but no new WC slot.
        // Only the actual transfer may change the mask or seal a conflict.
        if (i) {
            auto *group = latestStoreGroup(line, true);
            if (group && group->progress.combining()) {
                if (!group->canMerge(req))
                    break;
                continue;
            }
        }
        ++demand[ntBank(line)];
    }
    unsigned deficit[2];
    for (unsigned b = 0; b < 2; ++b)
        deficit[b] = ntBanks[b].toSeal(ntBankSlots, demand[b]);

    for (auto &group : committedStoreBuffer) {
        if (!deficit[0] && !deficit[1])
            break;
        auto &needed = deficit[ntBank(group.line)];
        if (needed && group.progress.combining()) {
            sealNtLine(group, stats.ntSealPressure);
            --needed;
        }
    }
    assert(!deficit[0] && !deficit[1]);
}

bool
LSQUnit::offloadCommittedStores()
{
    unsigned offloaded = 0;
    bool sameClass = true, streaming = false;
    LSQRequest *request = nullptr;
    RequestPtr req;
    DynInstPtr inst;
    CommittedStoreEntry *target = nullptr;
    const unsigned line_size = cpu->cacheLineSize();
    unsigned size = 0, offset = 0, bank = 0;
    Addr line = 0;

    auto eligible = [&] {
        return offloaded < StoreTransferWidth && storesToWB > 0 &&
               storeWBIt == storeQueue.begin() && canTransferStore(storeWBIt);
    };
    auto identify = [&] {
        request = storeWBIt->request();
        req = request->mainReq();
        inst = storeWBIt->instruction();
        line = req->getPaddr() & cacheBlockMask;
        offset = req->getPaddr() - line;
        size = req->getSize();
        panic_if(offset + size > line_size || !req->hasContextId(),
                 "Invalid committed store buffer request");
        streaming = streamingInstruction(inst) && line_size == 64 &&
                    ordinaryUserWriteBack(request);
        target = latestStoreGroup(line, streaming);
        bank = ntBank(line);
    };
    auto switching = [&] {
        return !committedStoreBuffer.empty() &&
               committedStoreBuffer.back().streaming != streaming;
    };
    auto switchClass = [&] {
        sealAllNt(stats.ntSealSwitch);
        sameClass = false;
    };
    auto incompatible = [&] { return target && !target->canMerge(req); };
    auto seal = [&] {
        sealNtLine(*target, stats.ntSealConflict);
        target = nullptr;
    };
    auto existing = [&] { return target != nullptr; };
    auto full = [&] {
        return streaming ? ntBanks[bank].used() == ntBankSlots :
            committedStoreLineCapacity &&
            committedStoreBuffer.size() >= committedStoreLineCapacity;
    };
    auto pressure = [&] {
        ++stats.committedStoreLineFullAttempts;
        if (streaming)
            relieveNtPressure(StoreTransferWidth - offloaded);
    };
    auto merge = [&] {
        if (streaming)
            ++stats.ntMerged;
        ++target->logicalStores;
        ++stats.storeBufferMerged;
    };
    auto allocate = [&] {
        committedStoreBuffer.push_back({
            line, req->contextId(), req->requestorId(),
            req->getFlags(), req->hasPC() ? req->getPC() : 0,
            inst->seqNum,
            std::vector<uint8_t>(line_size, 0),
            std::vector<bool>(line_size, false),
            std::vector<Addr>(line_size, 0),
            std::vector<InstSeqNum>(line_size, 0),
            std::vector<uint8_t>(line_size, 0)});
        target = &committedStoreBuffer.back();
        target->streaming = streaming;
        if (streaming) {
            target->phaseStart = curTick();
            stats.accountNt();
            ntBanks[bank].allocate(ntBankSlots);
            ++stats.ntOpened;
            target->progress.openLine();
            nextNtSeal = std::min(nextNtSeal,
                curTick() + cpu->cyclesToTicks(ntMaxResidence));
        } else {
            target->progress.ordinary();
            ++readyStoreLines;
        }
    };
    auto copy = [&] {
        ++committedStores;
        // Translation-sync ownership follows the store when it leaves the SQ.
        target->staleTranslation |= request->hasStaleTranslation();
        for (unsigned byte = 0; byte < size; ++byte) {
            target->data[offset + byte] = storeWBIt->isAllZeros() ?
                0 : static_cast<uint8_t>(storeWBIt->data()[byte]);
            if (!target->mask[offset + byte]) {
                target->mask[offset + byte] = true;
                ++target->enabledBytes;
            }
            target->sourceStart[offset + byte] = req->getPaddr();
            target->sourceSequence[offset + byte] = inst->seqNum;
            target->sourceWidth[offset + byte] = size;
        }
    };
    auto completeLine = [&] { return streaming && target->fullLine(); };
    auto sealFull = [&] { sealNtLine(*target, stats.ntSealFull); };
    auto retireEntry = [&] {
        // The original retired store has been absorbed into the line request;
        // the synthetic packet has its own Ruby transaction identity.
        request->noteNativeTerminal(TaoTraceNativeTerminalReason::StoreBufferCombined);
        completeStore(storeWBIt++);
        ++stats.storeBufferOffloaded;
        ++offloaded;
    };
    while (eligible()) {
        identify();
        if (switching()) {
            switchClass();
            break;
        }
        if (incompatible())
            seal();
        if (existing()) {
            merge();
        } else {
            if (full()) {
                pressure();
                break;
            }
            allocate();
        }
        copy();
        if (completeLine())
            sealFull();
        retireEntry();
    }
    return sameClass;
}

unsigned
LSQUnit::committedStoreCount() const
{
    return committedStores;
}

bool
LSQUnit::waitingReadOnLine(const CommittedStoreEntry &entry) const
{
    // A single-line demand read has one unambiguous outstanding packet.
    // A split request can be waiting for a different line.
    for (const auto *read : demandLoads) {
        const auto &inst = read->_inst;
        if (!read->outstandingPackets() || read->isSplit() ||
            inst->isSquashed() || inst->isExecuted() || inst->fault != NoFault ||
            inst->savedRequest != read || read->hasStaleTranslation())
            continue;
        if (inst->lqIdx < 0) continue;
        const auto &merge = loadQueue[inst->lqIdx].partial;
        if (!merge || !merge->halfWidth) continue;
        const auto &req = read->_reqs.front();
        if (req->hasPaddr() && (req->getPaddr() & cacheBlockMask) == entry.line &&
            req->isSecure() == entry.flags.isSet(Request::SECURE))
            return true;
    }
    return false;
}

void
LSQUnit::drainCommittedStoreBuffer()
{
    if (!readyStoreLines)
        return;
    auto it = committedStoreBuffer.begin();
    RequestPtr req;
    PacketPtr pkt = nullptr;
    bool width = false, accepted = false;
    auto pending = [&] { return readyStoreLines && it != committedStoreBuffer.end(); };
    auto skip = [&] { ++it; };
    auto unavailable = [&] { return !it->progress.maySend(); };
    auto earlier = [&] {
        return std::any_of(committedStoreBuffer.begin(), it,
            [&](const auto &older) {
                return older.line == it->line && (it->streaming ||
                    older.flags.isSet(Request::SECURE) ==
                    it->flags.isSet(Request::SECURE));
            });
    };
    auto olderLine = [&] { return it->streaming && earlier(); };
    // A waiting WB tail can still combine stores. Unlike an NT group it
    // cannot be skipped: that would publish a younger TSO store first.
    auto orderedWait = [&] {
        return !it->streaming && earlier() && waitingReadOnLine(*it);
    };
    auto waitOrdered = [&] { ++stats.ordinarySameLineWaitCycles; };
    auto full = [&] { return it->streaming && ntInFlight >= ntOutstandingLimit; };
    auto blocked = [&] { return lsq->cacheBlocked(); };
    auto waitLine = [&] {
        if (readyStoreLines)
            ++stats.ntSameLineWaitCycles;
    };
    auto waitCredit = [&] { ++stats.ntOutstandingWaitCycles; };
    auto waitCache = [&] {
        if (it->streaming)
            ++stats.ntCacheWaitCycles;
        ++stats.storeDrainCacheBlocked;
    };
    auto measure = [&] { width = lsq->cachePortAvailable(false, it->enabledBytes); };
    auto available = [&] { return width; };
    auto waitWidth = [&] {
        if (it->streaming)
            ++stats.ntPortWaitCycles;
        ++stats.storeDrainPortBlocked;
    };
    auto submit = [&] {
        auto &entry = *it;
        req = std::make_shared<Request>(
            entry.line, entry.data.size(), entry.flags, entry.requestor);
        req->setContext(entry.context);
        req->setPC(entry.pc);
        req->setByteEnable(entry.mask);
        if (entry.streaming) {
            req->setExtension(std::make_shared<StreamingStore>());
        } else {
            auto ordered = std::make_shared<TSOOrderedStore>();
            ordered->logicalStores = entry.logicalStores;
            if (!entry.invalidated && !entry.staleTranslation)
                ordered->lastProducer = *std::max_element(
                    entry.sourceSequence.begin(), entry.sourceSequence.end());
            req->setExtension(ordered);
        }
        if (cpu->ferrerCoherenceStats.collect) {
            auto observation = std::make_shared<FerrerCoherenceObservation>();
            const ThreadID tid = lsqID;
            observation->bind([cpu = cpu, tid](unsigned kind, int delta) {
                cpu->ferrerCoherenceStats.change(tid, kind, delta);
            });
            req->setExtension(observation);
        }
        pkt = Packet::createWrite(req);
        auto *data = new uint8_t[entry.data.size()];
        std::memcpy(data, entry.data.data(), entry.data.size());
        pkt->dataDynamic(data);
        pkt->senderState = new LSQ::StoreBufferSenderState(lsqID, entry.firstSeq);
        accepted = dcachePort->sendTimingReq(pkt);
    };
    auto granted = [&] { return accepted; };
    auto reject = [&] {
        delete pkt->popSenderState();
        delete pkt;
        it->progress.reject();
        if (it->streaming) {
            ++stats.ntSendRetries;
            ++stats.ntCacheWaitCycles;
        }
        lsq->cacheBlocked(true);
        ++stats.blockedByCache;
    };
    auto charge = [&] {
        auto &entry = *it++;
        if (entry.streaming) {
            fatal_if(!req->getExtension<StreamingStore>()->acceptedBySequencer,
                     "Streaming stores require MESIF_Three_Level Ruby");
            stats.accountNt();
            ntBanks[ntBank(entry.line)].admit(entry.fullLine());
            ++ntInFlight;
            if (entry.fullLine()) {
                ++stats.ntFullLines;
                ntFenceReady = cpu->clockEdge(ntFullFenceLatency);
            }
            stats.ntSendWaitCycles +=
                cpu->ticksToCycles(curTick() - entry.phaseStart);
            entry.phaseStart = curTick();
        } else {
            fatal_if(!req->getExtension<TSOOrderedStore>()->acceptedBySequencer,
                     "Committed TSO store buffer requires ordered Ruby stores");
        }
        if (entry.streaming)
            ++stats.ntLineGroups;
        entry.progress.sent();
        --readyStoreLines;
        lsq->cachePortBusy(false, entry.enabledBytes);
        ++stats.storeBufferSent;
        stats.storeBufferLogicalSent += entry.logicalStores;
    };
    while (pending()) {
        if (unavailable() || olderLine()) {
            skip();
            continue;
        }
        if (orderedWait())
            return waitOrdered();
        if (full())
            return waitCredit();
        if (blocked())
            return waitCache();
        measure();
        if (!available())
            return waitWidth();
        submit();
        if (!granted())
            return reject();
        charge();
    }
    waitLine();
}

void
LSQUnit::completeStoreBufferWrite(uint64_t entry_id)
{
    const auto it = std::find_if(committedStoreBuffer.begin(),
        committedStoreBuffer.end(),
        [entry_id](const auto &e) { return e.firstSeq == entry_id; });
    panic_if(it == committedStoreBuffer.end() || !it->progress.issued(),
             "Invalid committed store buffer response");
    it->progress.received();
    assert(committedStores >= it->logicalStores);
    committedStores -= it->logicalStores;
    if (it->streaming) {
        panic_if(!ntInFlight, "NT publication without a live request");
        stats.accountNt();
        ntBanks[ntBank(it->line)].reply(it->fullLine());
        --ntInFlight;
        ++stats.ntCompleted;
        stats.ntResponseCycles += cpu->ticksToCycles(curTick() - it->phaseStart);
    }
    ++stats.storeBufferCompleted;
    stats.storeBufferLogicalCompleted += it->logicalStores;
    committedStoreBuffer.erase(it);
    if (committedStoreBuffer.empty())
        nextNtSeal = MaxTick;
    wakeSelectiveBlockedLoads(entry_id, WaitFor::Publication);
    iewStage->updateLSQNextCycle = true;
    cpu->wakeCPU();
    cpu->activityThisCycle();
}

void
LSQUnit::discardForReplay(LSQRequest *request)
{
    const auto &load = request->instruction();
    auto &entry = loadQueue[load->lqIdx];
    assert(entry.valid() && entry.instruction() == load &&
           entry.request() == request);
    iewStage->rescheduleMemInst(load);
    load->clearIssued();
    load->effAddrValid(false);
    ++stats.rescheduledLoads;
    entry.setRequest(nullptr);
    request->discard();
}

bool
LSQUnit::waitForStore(LSQRequest *request, InstSeqNum store, WaitFor reason,
                      bool physical_alias_candidate)
{
    const auto &load = request->instruction();
    auto &entry = loadQueue[load->lqIdx];
    const bool retain = canRetainLoadRequest(request);
    panic_if(entry.storeWait, "Duplicate store wait for load %llu",
             load->seqNum);
    if (reason == WaitFor::Publication)
        ++cpu->loadBlockedStats.publicationWaits;
    entry.storeWait.emplace(LQEntry::StoreWait{
        store, reason, retain ? request : nullptr, curTick(),
        physical_alias_candidate, {}});
    selectiveBlockedLoads.emplace(WaitKey{store, load->seqNum}, load);
    if (!retain)
        discardForReplay(request);
    return retain;
}

void
LSQUnit::wakeSelectiveBlockedLoads(InstSeqNum first, WaitFor reason,
                                   const DynInstPtr &resolved_store)
{
    if (selectiveBlockedLoads.empty())
        return;

    // Detach before resuming: read() can immediately subscribe the same
    // load again. Never include that new subscription in this notification.
    std::vector<DynInstPtr> ready;
    auto it = selectiveBlockedLoads.lower_bound({first, 0});
    while (it != selectiveBlockedLoads.end() && it->first.first == first) {
        const auto &load = it->second;
        const auto &entry = loadQueue[load->lqIdx];
        assert(entry.valid() && entry.instruction() == load &&
               entry.storeWait && entry.storeWait->store == it->first.first);
        if (reason != WaitFor::Publication &&
            entry.storeWait->reason != reason) {
            ++it;
            continue;
        }
        ready.push_back(std::move(it->second));
        it = selectiveBlockedLoads.erase(it);
    }
    for (const auto &load : ready)
        resumeSelectiveBlockedLoad(load, resolved_store);
}

void
LSQUnit::reissueBlockedLoad(const DynInstPtr &load)
{
    auto &wait = *loadQueue[load->lqIdx].storeWait;
    if (wait.retained) {
        discardForReplay(wait.retained);
        wait.retained = nullptr;
    }
    wait.service.mustIssue();
    // Offering work to the IQ is not a grant. The LQ retains this wait
    // until executeLoad sees the accepted address operation or squash.
    panic_if(!iewStage->replayOneMemInst(load),
             "Missing selective replay for load %llu", load->seqNum);
    if (wait.reason == WaitFor::Address)
        ++stats.storeAddressReplays;
}

bool
LSQUnit::canRetainLoadRequest(LSQRequest *request) const
{
    const auto req = request->mainReq();
    const auto &load = request->_inst;
    return !cpu->checker && !request->hasStaleTranslation() &&
        !request->isAnyOutstandingRequest() && !request->isPartialFault() &&
        !req->isLLSC() && !req->isReadModifyWrite() && !req->isAcquire() &&
        !req->isLocalAccess() && !req->isUncacheable() &&
        !req->isStrictlyOrdered() && !req->isCacheMaintenance() &&
        !req->isMemMgmt() && !(req->getFlags() & Request::NO_ACCESS) &&
        !load->isAtomic() && !load->isDataPrefetch() &&
        !load->isReadBarrier() && !load->isWriteBarrier() &&
        !load->inHtmTransactionalState();
}

bool
LSQUnit::ordinaryUserWriteBack(LSQRequest *request)
{
    if (request->_reqs.empty())
        return false;
    auto *tc = request->_inst->tcBase();
    const X86ISA::HandyM5Reg mode =
        tc->readMiscRegNoEffect(X86ISA::misc_reg::M5Reg);
    if (mode.mode != X86ISA::LongMode || mode.cpl != 3)
        return false;
    auto *mmu = dynamic_cast<X86ISA::MMU *>(tc->getMMUPtr());
    const auto access =
        request->_inst->isStore() ? BaseMMU::Write : BaseMMU::Read;
    for (const auto &req : request->_reqs) {
        const auto facts = req->getExtension<FunctionalTranslationExtension>();
        const unsigned segment = req->getFlags() & X86ISA::SegmentFlagMask;
        if (!req->hasVaddr() || !req->hasSize() || !req->getSize() ||
            (segment != X86ISA::segment_idx::Ds &&
             segment != X86ISA::segment_idx::Ss) ||
            req->isMasked() ||
            req->isLLSC() || req->isAtomic() || req->isReadModifyWrite() ||
            req->isSwap() || req->isAcquire() || req->isRelease() ||
            req->isCacheMaintenance() || req->isMemMgmt() ||
            (req->getFlags() & (Request::NO_ACCESS | Request::STORE_NO_DATA)))
            return false;
        if ((!facts || !facts->ordinaryWriteBack) &&
            (!mmu || !mmu->dataTlb()->knownWriteBackAccess(
                tc, req->getVaddr(), req->getSize(), access)))
            return false;
    }
    return true;
}

bool
LSQUnit::canReadBeforeStoreAddress(LSQRequest *request, const LQEntry &entry)
{
    // Require a successful translation with physical byte coverage. The
    // normal store-order check needs this even before the packet returns.
    const auto &load = request->_inst;
    const auto &src = request->mainReq();
    if (lsq->waitingForStaleTranslation || request->isSplit() ||
        !request->isTranslationComplete() || !request->isMemAccessRequired() ||
        !load->isLoad() || load->isSquashed() || load->fault != NoFault ||
        !entry.physicalReady || !load->effAddrValid() ||
        load->strictlyOrdered() || load->isNonSpeculative() ||
        (load->macroop && load->macroop->isArchitecturalLockedMemory()) ||
        entry.partial || entry.forwardingSource || !src->hasPaddr() ||
        src->hasNoAddr() || src->isPrefetch() || src->isLockedRMW() ||
        (src->getFlags() & Request::REP_BULK) ||
        !canRetainLoadRequest(request) || !ordinaryUserWriteBack(request))
        return false;

    // A normal store without a request yet is the question under test.
    // Do not use this path to cross an older lock, barrier or MOVNTI
    // operation. The IQ still controls when the load may execute.
    auto older = load->sqIt;
    while (older != storeWBIt) {
        --older;
        const auto &inst = older->instruction();
        const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(
            inst->macroop.get());
        if (!macro || macro->nonTemporalStore() ||
            macro->isArchitecturalLockedMemory() ||
            macro->isArchitecturalPortIO() || !inst->isStore() ||
            inst->isNonSpeculative() || inst->strictlyOrdered() ||
            inst->isAtomic() || inst->isStoreConditional() ||
            inst->isReadBarrier() || inst->isWriteBarrier() ||
            inst->isDataPrefetch() || inst->inHtmTransactionalState() ||
            inst->fault != NoFault)
            return false;
        if (older->hasRequest()) {
            auto *write = older->request();
            if (write->_reqs.empty() || write->hasStaleTranslation())
                return false;
            const auto &req = write->mainReq();
            if (!req || req->isLLSC() || req->isReadModifyWrite() ||
                req->isLockedRMW() || req->isSwap() || req->isAtomic() ||
                req->isRelease() || req->isLocalAccess() ||
                req->isUncacheable() || req->isStrictlyOrdered() ||
                req->isCacheMaintenance() || req->isMemMgmt() ||
                (req->getFlags() & (Request::REP_BULK | Request::NO_ACCESS |
                                    Request::STORE_NO_DATA)))
                return false;
        }
    }
    return true;
}

void
LSQUnit::tryAddressWaitRead(const RequestPtr &src)
{
    // The original request stays with waitForStore, even on a port miss.
    ++stats.addressReadAttempts;
    if (!lsq->addressReadCreditAvailable()) {
        ++stats.addressReadLocalRejects;
        ++stats.addressReadCreditRejects;
        return;
    }
    const unsigned bytes = src->getSize();
    const Addr address = src->getPaddr();
    const bool bank = bytes < 64 && !lsq->usesSpeculativeL1Lookup();
    if (lsq->cacheBlocked() || !lsq->cachePortAvailable(true, bytes) ||
        (bank && !lsq->loadBankAvailable(address))) {
        ++stats.addressReadLocalRejects;
        return;
    }

    // A normal data transaction, with no retired source, result callback
    // or pointer back into the instruction. A later load must obtain the
    // bytes through the usual forwarding or coherent cache path.
    Request::Flags flags;
    if (src->isSecure())
        flags.set(Request::SECURE);
    auto probe = std::make_shared<Request>(
        address, bytes, flags, src->requestorId());
    if (src->hasPC())
        probe->setPC(src->getPC());
    if (src->hasContextId())
        probe->setContext(src->contextId());
    const auto lookup = src->getExtension<L1IndexPreparation>();
    if (lookup)
        probe->setExtension(lookup);

    PacketPtr pkt = Packet::createRead(probe);
    pkt->allocate();
    pkt->senderState = new LSQ::AddressWaitSenderState(lsqID);
    if (!dcachePort->sendTimingReq(pkt)) {
        delete pkt->popSenderState();
        delete pkt;
        lsq->cacheBlocked(true);
        ++stats.blockedByCache;
        ++stats.addressReadCacheRejects;
        return;
    }

    // The probe and the eventual demand belong to the same load. Keep
    // its already issued VIPT read while the older store resolves. The
    // shared observation carries no bytes or permission. Ruby checks
    // the set/way generation, outstanding snoops and readable state
    // again before the real demand can consume it. A stale way requires
    // a new access. The legacy index-only preparation is single-use.
    if (lookup && !lookup->speculative)
        src->removeExtension<L1IndexPreparation>();
    lsq->cachePortBusy(true, bytes);
    if (bank)
        lsq->noteLoadBank(address);
    ++addressReadsInFlight;
    ++stats.addressReadAccepted;
}

void
LSQUnit::completeAddressWaitRead()
{
    panic_if(!addressReadsInFlight, "Unexpected address-wait read response");
    --addressReadsInFlight;
    ++stats.addressReadResponses;
}

void
LSQUnit::resumeSelectiveBlockedLoad(const DynInstPtr &load,
                                    const DynInstPtr &resolved_store)
{
    auto &entry = loadQueue[load->lqIdx];
    auto &wait = *entry.storeWait;
    assert(entry.valid() && entry.instruction() == load &&
           wait.service.waiting());
    auto *request = wait.retained;
    const bool address = wait.reason == WaitFor::Address;
    Fault fault = load->fault;
    auto canceled = [&] { return load->isSquashed(); };
    auto withdraw = [&] {
        wait.service.cancel();
        entry.storeWait.reset();
    };
    auto observe = [&] {
        panic_if(request && (entry.request() != request ||
                             load->savedRequest != request),
                 "Load %llu no longer owns the retained request", load->seqNum);

        if (wait.physicalAliasCandidate) {
            auto *resolved = resolved_store ? resolved_store->savedRequest : nullptr;
            auto physical = resolved && !resolved->isReleased() &&
                !resolved->isSplit() && resolved->isTranslationComplete()
                ? resolved->mainReq() : RequestPtr();
            auto &blocked = cpu->loadBlockedStats;
            if (!physical || !physical->hasPaddr()) {
                ++blocked.modelPhysicalUnknown;
            } else {
                const Addr store_start = physical->getPaddr();
                const Addr load_start = load->physEffAddr;
                const bool disjoint = load_start < store_start ?
                    store_start - load_start >= load->effSize :
                    load_start - store_start >= physical->getSize();
                if (!disjoint)
                    ++blocked.modelPhysicalTrueAlias;
                else if (((store_start ^ load_start) & 0xfffff) == 0)
                    ++blocked.modelPhysicalLow20Match;
                else
                    ++blocked.modelPhysicalDifferentLow20;
            }
        }
        if (wait.reason == WaitFor::Publication)
            cpu->loadBlockedStats.publicationWaitCycles +=
                uint64_t(cpu->ticksToCycles(curTick() - wait.started));
        if (wait.reason == WaitFor::Data && request) {
            const uint64_t elapsed = cpu->ticksToCycles(curTick() - wait.started);
            stats.retainedStoreDataWaitCycles += elapsed;
            if (elapsed >= 4)
                ++stats.retainedStoreDataWaitAtLeast4;
        }
    };
    auto stale = [&] {
        return !request || request->hasStaleTranslation() || !load->effAddrValid();
    };
    auto reissue = [&] {
        reissueBlockedLoad(load);
        if (!request)
            ++stats.selectivePartialWakeups;
    };
    auto detach = [&] {
        wait.service.resumed();
        entry.storeWait.reset();
        ++stats.selectivePartialWakeups;
    };
    auto failed = [&] { return fault != NoFault; };
    auto retry = [&] {
        ++stats.retainedStoreDataResumes;
        if (address)
            ++stats.retainedStoreAddressResumes;
        fault = read(request, load->lqIdx);
    };
    auto toHead = [&] {
        load->fault = fault;
        load->setExecuted();
        iewStage->instToCommit(load);
    };
    auto notify = [&] {
        cpu->wakeCPU();
        iewStage->activityThisCycle();
    };
    // A retained translation bypasses address admission. Detach the old
    // subscription before read() can subscribe to a different older store.
    if (canceled()) {
        withdraw();
    } else {
        observe();
        if (stale()) {
            reissue();
        } else {
            detach();
            if (!failed())
                retry();
            if (failed())
                toHead();
            notify();
        }
    }
}

bool
LSQUnit::canSendTSOStore(StoreQueue::iterator entry)
{
    if (!tsoStoresInFlight)
        return true;
    if (cpu->checker || !tsoInFlightSameLineEligible ||
        !isCoalescibleStore(entry) || !entry->publication.eligible())
        return false;
    const auto req = entry->request()->mainReq();
    if (req->isSecure() != tsoInFlightSecure)
        return false;
    // Port, cache admission and ordered visibility own the remaining limits.
    return true;
}

bool
LSQUnit::canElideOverwrittenStore(StoreQueue::iterator older,
                                  StoreQueue::iterator younger)
{
    if (cpu->checker || !isCoalescibleStore(older) ||
        !isCoalescibleStore(younger) || !older->publication.eligible() ||
        !younger->publication.eligible() ||
        older->request()->isAnyOutstandingRequest() ||
        younger->request()->isAnyOutstandingRequest())
        return false;
    const auto first = older->request()->mainReq();
    const auto second = younger->request()->mainReq();
    return first->getPaddr() == second->getPaddr() &&
           first->getVaddr() == second->getVaddr() &&
           first->getSize() == second->getSize() &&
           first->isSecure() == second->isSecure();
}

void
LSQUnit::writebackStores()
{
    if (sqEmpty())
        return;
    unsigned elisions = 0;
    bool sameClass = true, success = false;
    DynInstPtr inst;
    LSQRequest *request = nullptr;
    auto retry = [&] { return storeNeedsRetry(); };
    auto blocked = [&] { return lsq->cacheBlocked(); };
    auto resend = [&] { storeWBIt->request()->sendPacketToCache(); };
    auto accepted = [&] { return storeWBIt->request()->isSent(); };
    auto advance = [&] { storePostSend(); };
    auto direct = [&] { return cpu->checker != nullptr; };
    auto drainTSO = [&] { return tsoStoresInFlight != 0; };
    auto due = [&] { return nextNtSeal <= curTick(); };
    auto expire = [&] { expireNtLines(); };
    auto transfer = [&] { sameClass = offloadCommittedStores(); };
    auto seal = [&] {
        return cpu->isDraining() ||
            (storesToWB && storeWBIt.dereferenceable() &&
             storeWBIt->publication.eligible() && !isCoalescibleStore(storeWBIt));
    };
    auto sealLines = [&] { sealAllNt(stats.ntSealConflict); };
    auto publish = [&] { drainCommittedStoreBuffer(); };
    auto buffered = [&] { return !sameClass || !committedStoreBuffer.empty(); };
    auto canSend = [&] {
        return storesToWB > 0 && storeWBIt.dereferenceable() &&
               storeWBIt->valid() && storeWBIt->publication.eligible() &&
               canSendTSOStore(storeWBIt) && lsq->cachePortAvailable(false);
    };
    auto overwritten = [&] {
        auto younger = storeWBIt;
        ++younger;
        return elisions < 2 && canElideOverwrittenStore(storeWBIt, younger);
    };
    auto elide = [&] {
        storeWBIt->request()->noteNativeTerminal(
            TaoTraceNativeTerminalReason::StoreOverwriteElided);
        ++stats.storeOverwriteElisions;
        ++elisions;
        completeStore(storeWBIt++);
    };
    auto empty = [&] { return storeWBIt->size() == 0; };
    auto hint = [&] { return storeWBIt->instruction()->isDataPrefetch(); };
    auto skip = [&] {
        if (storeWBIt->hasRequest())
            storeWBIt->request()->noteNativeTerminal(empty() ?
                TaoTraceNativeTerminalReason::ZeroSize :
                TaoTraceNativeTerminalReason::PrefetchSkipped);
        completeStore(storeWBIt++);
    };
    auto bind = [&] {
        assert(storeWBIt->hasRequest());
        inst = storeWBIt->instruction();
        request = storeWBIt->request();
    };
    auto ordered = [&] {
        return (request->mainReq()->isLLSC() || request->mainReq()->isRelease()) &&
               storeWBIt.idx() != storeQueue.head();
    };
    auto prepare = [&] {
        if (!cpu->checker && isCoalescibleStore(storeWBIt)) {
            auto order = std::make_shared<TSOOrderedStore>();
            if (!streamingInstruction(inst) && !request->hasStaleTranslation())
                order->lastProducer = inst->seqNum;
            request->mainReq()->setExtension(order);
        }
        storeWBIt->publication.start();

        assert(!inst->memData);
        inst->memData = new uint8_t[request->_size];

        if (storeWBIt->isAllZeros())
            memset(inst->memData, 0, request->_size);
        else
            memcpy(inst->memData, storeWBIt->data(), request->_size);

        request->buildPackets();

        DPRINTF(LSQUnit, "D-Cache: Writing back store idx:%i PC:%s "
                "to Addr:%#x, data:%#x [sn:%lli]\n",
                storeWBIt.idx(), inst->pcState(),
                request->mainReq()->getPaddr(), (int)*(inst->memData),
                inst->seqNum);
    };
    auto conditional = [&] { return inst->isStoreConditional(); };
    auto tryLocked = [&] {
        inst->recordResult(false);
        success = inst->tcBase()->getIsaPtr()->handleLockedWrite(
            inst.get(), request->mainReq(), cacheBlockMask);
        inst->recordResult(cpu->checker != nullptr);
    };
    auto failed = [&] { return !success; };
    auto fail = [&] {
        request->noteNativeTerminal(TaoTraceNativeTerminalReason::FailedStoreConditional);
        request->completeLocalAccess();
        scheduleWriteback(inst, new Packet(*request->packet()), curTick() + 1);
        completeStore(storeWBIt++);
    };
    auto local = [&] { return request->mainReq()->isLocalAccess(); };
    auto writeLocal = [&] {
        request->noteNativeTerminal(
            TaoTraceNativeTerminalReason::LocalAccess);
        assert(!inst->isStoreConditional());
        assert(!inst->inHtmTransactionalState());
        gem5::ThreadContext *thread = cpu->tcBase(lsqID);
        PacketPtr main_pkt = new Packet(request->mainReq(),
                                        MemCmd::WriteReq);
        main_pkt->dataStatic(inst->memData);
        request->mainReq()->localAccessor(thread, main_pkt);
        request->completeLocalAccess();
        delete main_pkt;
        completeStore(storeWBIt++);
    };
    auto send = [&] { request->sendPacketToCache(); };
    auto ownership = [&] { issueStorePrepareRequests(); };

    // Only this cursor retries a direct store. No second transfer may
    // overtake its partially accepted prefix. Line requests have their
    // own identities and remain responsible for ordered publication.
    auto service = [&] {
        if (retry()) {
            if (blocked())
                return;
            resend();
            if (!accepted())
                return;
            advance();
        }
        if (!direct()) {
            if (drainTSO())
                return;
            if (due())
                expire();
            transfer();
            if (seal())
                sealLines();
            publish();
            if (buffered())
                return ownership();
        }
        while (canSend()) {
            if (overwritten()) {
                elide();
                continue;
            }
            if (empty() || hint()) {
                skip();
                continue;
            }
            bind();
            if (ordered())
                break;
            prepare();
            if (conditional()) {
                tryLocked();
                if (failed()) {
                    fail();
                    continue;
                }
            }
            if (local()) {
                writeLocal();
                continue;
            }
            send();
            if (!accepted())
                return;
            advance();
        }
        ownership();
    };
    service();
    panic_if(storesToWB < 0, "More stores released than authorized");
}

bool
LSQUnit::olderReadOnLine(InstSeqNum store, const Request &request) const
{
    // StoreOwnershipReq bypasses the sequencer's normal per-line request
    // queue. Do not let it become the miss leader in front of an older read
    // of the same line. Non-overlapping bytes still share a fill.
    const Addr line = request.getPaddr() & cacheBlockMask;
    for (const auto *read : demandLoads) {
        const auto &inst = read->_inst;
        if (inst->seqNum >= store || inst->isExecuted() || inst->isSquashed() ||
            inst->fault != NoFault || inst->savedRequest != read ||
            read->hasStaleTranslation())
            continue;
        for (const auto &part : read->_reqs) {
            if (part->hasPaddr()) {
                if ((part->getPaddr() & cacheBlockMask) == line &&
                    part->isSecure() == request.isSecure())
                    return true;
            } else if (part->hasVaddr() && request.hasVaddr() &&
                       ((part->getVaddr() ^ request.getVaddr()) &
                        cacheBlockMask) == 0) {
                // The same thread already generated this virtual address.
                // Only defer the hint. Never forward data using this test.
                return true;
            }
        }
    }
    return false;
}

bool
LSQUnit::sendOwnershipPrepare(const DynInstPtr &inst,
                              const RequestPtr &main_req, bool locked)
{
    Request::Flags flags = Request::STORE_PREPARE;
    if (locked)
        flags.set(Request::READ_MODIFY_WRITE);
    if (main_req->isSecure())
        flags.set(Request::SECURE);
    RequestPtr prepare_req = std::make_shared<Request>(
        main_req->getPaddr(), 0, flags, main_req->requestorId());
    std::shared_ptr<LockedPrepareObservation> locked_observation;
    if (locked && cpu->collectRetiredLoadSources) {
        locked_observation = std::make_shared<LockedPrepareObservation>(
            main_req->getPaddr());
        prepare_req->setExtension(locked_observation);
    }
    if (main_req->hasPC())
        prepare_req->setPC(main_req->getPC());
    if (main_req->hasContextId())
        prepare_req->setContext(main_req->contextId());
    if (cpu->ferrerCoherenceStats.collect) {
        auto observation = std::make_shared<FerrerCoherenceObservation>();
        const ThreadID tid = inst->threadNumber;
        observation->bind([cpu = cpu, tid](unsigned kind, int delta) {
            cpu->ferrerCoherenceStats.change(tid, kind, delta);
        });
        prepare_req->setExtension(observation);
    }

    // This command has no response. On acceptance the Sequencer owns
    // the drain obligation, even if the issuing instruction is squashed.
    auto *packet = new Packet(prepare_req, MemCmd::StoreOwnershipReq);
    assert(!packet->needsResponse());
    if (!dcachePort->sendTimingReq(packet)) {
        delete packet;
        lsq->cacheBlocked(true);
        ++stats.blockedByCache;
        ++stats.storePrepareBlocked;
        return false;
    }
    if (locked_observation)
        loadQueue[inst->lqIdx].lockedPrepare = std::move(locked_observation);
    ++stats.storePrepareIssued;
    return true;
}

void
LSQUnit::issueStorePrepareRequests()
{
    if (!storePrepareChanged || lsq->cacheBlocked())
        return;

    // Only the store port may accept a hint. An unknown ordinary address
    // does not hold up other addresses, but ordered operations stop the scan.
    const bool speculative = cpu->frontend && !cpu->checker;
    auto it = storeQueue.begin();
    unsigned distance = 0;
    DynInstPtr inst;
    LSQRequest *request = nullptr;
    RequestPtr main;
    bool accepted = false;
    auto open = [&] { storePrepareChanged = false; };
    auto more = [&] {
        return it != storeQueue.end() &&
            (!storePrepareLookahead || distance < storePrepareLookahead) &&
            it->valid() && (speculative || it->publication.authorized());
    };
    auto bind = [&] { inst = it->instruction(); };
    auto ordinary = [&] {
        return inst->isStore() && !inst->isStoreConditional() &&
            !inst->isAtomic() && !inst->inHtmTransactionalState() &&
            !inst->isDataPrefetch();
    };
    auto barrier = [&] {
        return speculative &&
            (!ordinary() || inst->isReadBarrier() || inst->isWriteBarrier());
    };
    auto skip = [&] {
        return !it->size() || !it->hasRequest() || inst->isSquashed();
    };
    auto fault = [&] { return inst->fault != NoFault; };
    auto address = [&] {
        request = it->request();
        main = request->mainReq();
    };
    auto untranslated = [&] {
        return !request->isTranslationComplete() || !main->hasPaddr() ||
               request->hasStaleTranslation();
    };
    auto ordered = [&] {
        return !ordinary() || main->isLLSC() || main->isRelease() ||
            main->isLocalAccess() || main->isUncacheable() ||
            main->isStrictlyOrdered() || main->isCacheMaintenance();
    };
    auto split = [&] { return request->isSplit(); };
    auto restricted = [&] {
        return speculative && (main->hasNoAddr() || main->isAtomic() ||
            main->isReadModifyWrite() || main->isSwap() || main->isMemMgmt() ||
            main->isMasked() || (main->getFlags() & Request::STORE_NO_DATA));
    };
    auto redundant = [&] {
        return streamingInstruction(inst) || it->publication.started() ||
               it->storePrepareIssued();
    };
    auto reader = [&] {
        return !it->publication.authorized() &&
               olderReadOnLine(inst->seqNum, *main);
    };
    auto conflict = [&] { ++stats.storePrepareReadConflicts; };
    auto offer = [&] { accepted = sendOwnershipPrepare(inst, main, false); };
    auto granted = [&] { return accepted; };
    auto record = [&] {
        it->storePrepareIssued() = true;
        if (!it->publication.authorized())
            ++stats.storePrepareSpeculativeIssued;
        if (inst->isStoreAddress() && !it->dataReady())
            ++stats.storePrepareBeforeData;
    };
    auto retry = [&] { storePrepareChanged = true; };
    auto next = [&] { ++it; ++distance; };
    for (open(); more(); next()) {
        bind();
        if (barrier())
            break;
        if (skip())
            continue;
        if (fault())
            break;
        address();
        if (untranslated())
            continue;
        if (ordered())
            break;
        if (split())
            continue;
        if (restricted())
            break;
        if (redundant())
            continue;
        if (reader()) {
            conflict();
            continue;
        }
        offer();
        if (!granted()) {
            retry();
            break;
        }
        record();
    }
}

void
LSQUnit::squash(const InstSeqNum &squashed_num)
{
    DPRINTF(LSQUnit, "Squashing until [sn:%lli]!"
            "(Loads:%i Stores:%i)\n", squashed_num, loadQueue.size(),
            storeQueue.size());

    while (loadQueue.size() != 0 &&
            loadQueue.back().instruction()->seqNum > squashed_num) {
        DPRINTF(LSQUnit,"Load Instruction PC %s squashed, "
                "[sn:%lli]\n",
                loadQueue.back().instruction()->pcState(),
                loadQueue.back().instruction()->seqNum);

        const auto &entry = loadQueue.back();
        if (entry.storeWait && entry.storeWait->service.waiting()) {
            selectiveBlockedLoads.erase({entry.storeWait->store,
                                         entry.instruction()->seqNum});
            ++stats.selectivePartialSquashedWaits;
        }

        // hardware transactional memory
        // Squashing instructions can alter the transaction nesting depth
        // and must be corrected before fetching resumes.
        if (loadQueue.back().instruction()->isHtmStart())
        {
            htmStarts = (--htmStarts < 0) ? 0 : htmStarts;
            DPRINTF(HtmCpu, ">> htmStarts-- (%d) : htmStops (%d)\n",
              htmStarts, htmStops);
        }
        if (loadQueue.back().instruction()->isHtmStop())
        {
            htmStops = (--htmStops < 0) ? 0 : htmStops;
            DPRINTF(HtmCpu, ">> htmStarts (%d) : htmStops-- (%d)\n",
              htmStarts, htmStops);
        }
        // Clear the smart pointer to make sure it is decremented.
        releaseCapacityRead(loadQueue.back().instruction()->seqNum);
        loadQueue.back().instruction()->setSquashed();
        loadQueue.back().clear();

        loadQueue.pop_back();
        ++stats.squashedLoads;
    }

    stats.lqAvgOccupancy = queueOccupancy(loadQueue);

    // hardware transactional memory
    // scan load queue (from oldest to youngest) for most recent valid htmUid
    auto scan_it = loadQueue.begin();
    uint64_t in_flight_uid = 0;
    while (scan_it != loadQueue.end()) {
        if (scan_it->instruction()->isHtmStart() &&
            !scan_it->instruction()->isSquashed()) {
            in_flight_uid = scan_it->instruction()->getHtmTransactionUid();
            DPRINTF(HtmCpu, "loadQueue[%d]: found valid HtmStart htmUid=%u\n",
                scan_it._idx, in_flight_uid);
        }
        scan_it++;
    }
    // If there's a HtmStart in the pipeline then use its htmUid,
    // otherwise use the most recently committed uid
    const auto& htm_cpt = cpu->tcBase(lsqID)->getHtmCheckpointPtr();
    if (htm_cpt) {
        const uint64_t old_local_htm_uid = htm_cpt->getHtmUid();
        uint64_t new_local_htm_uid;
        if (in_flight_uid > 0)
            new_local_htm_uid = in_flight_uid;
        else
            new_local_htm_uid = lastRetiredHtmUid;

        if (old_local_htm_uid != new_local_htm_uid) {
            DPRINTF(HtmCpu, "flush: lastRetiredHtmUid=%u\n",
                lastRetiredHtmUid);
            DPRINTF(HtmCpu, "flush: resetting localHtmUid=%u\n",
                new_local_htm_uid);

            htm_cpt->setHtmUid(new_local_htm_uid);
        }
    }

    if (memDepViolator && squashed_num < memDepViolator->seqNum) {
        memDepViolator = NULL;
    }

    while (storeQueue.size() != 0 &&
           (storeQueue.back().instruction()->seqNum > squashed_num ||
            (storeQueue.back().dataInstruction() &&
             storeQueue.back().dataInstruction()->seqNum > squashed_num))) {
        // Instructions marked as can WB are already committed.
        if (storeQueue.back().publication.authorized()) {
            break;
        }

        if (storeQueue.back().storePrepareIssued())
            ++stats.storePrepareSquashed;

        DPRINTF(LSQUnit,"Store Instruction PC %s squashed, "
                "idx:%i [sn:%lli] address-valid:%u address:%#llx\n",
                storeQueue.back().instruction()->pcState(),
                storeQueue.tail(), storeQueue.back().instruction()->seqNum,
                storeQueue.back().instruction()->effAddrValid(),
                storeQueue.back().instruction()->effAddr);

        // Clear the smart pointer to make sure it is decremented.
        storeQueue.back().instruction()->setSquashed();
        if (storeQueue.back().dataInstruction())
            storeQueue.back().dataInstruction()->setSquashed();

        // Must delete request now that it wasn't handed off to
        // memory.  This is quite ugly.  @todo: Figure out the proper
        // place to really handle request deletes.
        storeQueue.back().clear();

        storeQueue.pop_back();
        storePrepareChanged = true;
        ++stats.squashedStores;
    }
    stats.sqAvgOccupancy = queueOccupancy(storeQueue);
    cpu->mmu->squashTiming(cpu->tcBase(lsqID));
}

uint64_t
LSQUnit::getLatestHtmUid() const
{
    const auto& htm_cpt = cpu->tcBase(lsqID)->getHtmCheckpointPtr();
    return htm_cpt->getHtmUid();
}

void
LSQUnit::storePostSend()
{
    const auto sequence = storeWBIt->instruction()->seqNum;
    if (!storeWBIt->instruction()->isStoreConditional()) {
        // The store is basically completed at this time. This
        // only works so long as the checker doesn't try to
        // verify the value in memory for stores.
        storeWBIt->instruction()->setCompleted();

        if (cpu->checker) {
            cpu->checker->verify(storeWBIt->instruction());
        }
    }

    storeWBIt->publication.accept();
    if (tsoStoresInFlight) {
        assert(tsoInFlightSameLineEligible);
        const Addr line = storeWBIt->request()->mainReq()->getPaddr() &
            cacheBlockMask;
        if (line != tsoLastIssuedLine)
            ++stats.storeOrderedCrossLineIssued;
        else
            ++stats.storeSameLineConcurrentIssued;
    } else {
        tsoInFlightSameLineEligible = isCoalescibleStore(storeWBIt);
        if (tsoInFlightSameLineEligible)
            tsoInFlightSecure = storeWBIt->request()->mainReq()->isSecure();
    }
    if (!cpu->checker && tsoInFlightSameLineEligible)
        tsoLastIssuedLine = storeWBIt->request()->mainReq()->getPaddr() &
            cacheBlockMask;
    ++tsoStoresInFlight;
    storeWBIt++;
    wakeSelectiveBlockedLoads(sequence);
}

void
LSQUnit::writeback(const DynInstPtr &inst, PacketPtr pkt)
{
    iewStage->wakeCPU();

    // Squashed instructions do not need to complete their access.
    if (inst->isSquashed()) {
        assert (!inst->isStore() || inst->isStoreConditional());
        ++stats.ignoredResponses;
        return;
    }

    if (!inst->isExecuted()) {
        if (inst->isLoad() && !inst->isAtomic() &&
            loadQueue[inst->lqIdx].partial &&
            loadQueue[inst->lqIdx].partial->halfWidth &&
            pkt && pkt->hasData()) {
            const auto &bytes = *loadQueue[inst->lqIdx].partial;
            auto *data = pkt->getPtr<uint8_t>();
            for (unsigned byte = 0; byte < bytes.mask.size(); ++byte)
                if (bytes.mask[byte])
                    data[byte] = bytes.data[byte];
        }
        inst->setExecuted();

        if (inst->fault == NoFault) {
            // Complete access to copy data to proper place.
            inst->completeAcc(pkt);
        } else {
            // If the instruction has an outstanding fault, we cannot complete
            // the access as this discards the current fault.

            // If we have an outstanding fault, the fault should only be of
            // type ReExec or - in case of a SplitRequest - a partial
            // translation fault

            // Unless it's a hardware transactional memory fault
            auto htm_fault = std::dynamic_pointer_cast<
                GenericHtmFailureFault>(inst->fault);

            if (!htm_fault) {
                assert(dynamic_cast<ReExec*>(inst->fault.get()) != nullptr ||
                       inst->savedRequest->isPartialFault());

            } else if (!pkt->htmTransactionFailedInCache()) {
                // Situation in which the instruction has a hardware
                // transactional memory fault but not the packet itself. This
                // can occur with ldp_uop microops since access is spread over
                // multiple packets.
                DPRINTF(HtmCpu,
                        "%s writeback with HTM failure fault, "
                        "however, completing packet is not aware of "
                        "transaction failure. cause=%s htmUid=%u\n",
                        inst->staticInst->getName(),
                        htmFailureToStr(htm_fault->getHtmFailureFaultCause()),
                        htm_fault->getHtmUid());
            }

            DPRINTF(LSQUnit, "Not completing instruction [sn:%lli] access "
                    "due to pending fault.\n", inst->seqNum);
        }
    }

    // Need to insert instruction into queue to commit
    iewStage->instToCommit(inst);

    iewStage->activityThisCycle();

    // see if this load changed the PC
    iewStage->checkMisprediction(inst);
}

void
LSQUnit::completeStore(typename StoreQueue::iterator store_idx)
{
    assert(store_idx->valid());
    const bool tso_issued = store_idx->publication.finish();
    --storesToWB;
    // A bit conservative because a store completion may not free up entries,
    // but hopefully avoids two store completions in one cycle from making
    // the CPU tick twice.
    cpu->wakeCPU();
    cpu->activityThisCycle();

    /* We 'need' a copy here because we may clear the entry from the
     * store queue. */
    DynInstPtr store_inst = store_idx->instruction();
    if (store_idx == storeQueue.begin()) {
        do {
            storeQueue.front().clear();
            storeQueue.pop_front();
            storePrepareChanged = true;
        } while (!storeQueue.empty() &&
                 storeQueue.front().publication.completed());

        iewStage->updateLSQNextCycle = true;
    }

    stats.sqAvgOccupancy = queueOccupancy(storeQueue);

    DPRINTF(LSQUnit, "Completing store [sn:%lli], idx:%i, store head "
            "idx:%i\n",
            store_inst->seqNum, store_idx.idx() - 1, storeQueue.head() - 1);

    store_inst->storeTick = curTick() - store_inst->fetchTick;

    wakeSelectiveBlockedLoads(store_inst->seqNum);
    store_inst->setCompleted();

    if (tso_issued) {
        assert(tsoStoresInFlight > 0);
        --tsoStoresInFlight;
        if (!tsoStoresInFlight)
            tsoInFlightSameLineEligible = false;
    }

    // Tell the checker we've completed this instruction.  Some stores
    // may get reported twice to the checker, but the checker can
    // handle that case.
    // Store conditionals cannot be sent to the checker yet, they have
    // to update the misc registers first which should take place
    // when they commit
    if (cpu->checker &&  !store_inst->isStoreConditional()) {
        cpu->checker->verify(store_inst);
    }
}

bool
LSQUnit::disjointRead(LSQRequest *request)
{
    if ((!tsoStoresInFlight && committedStoreBuffer.empty()) ||
        request->isSplit() || !canRetainLoadRequest(request))
        return false;
    const auto &load = request->instruction();
    const auto &req = request->mainReq();
    if (!load->isLoad() || !req->hasPaddr() || req->isMasked() ||
        req->isSwap() || req->isAtomic() || req->isRelease() ||
        req->isPTWalk() || (req->getFlags() & Request::REP_BULK) ||
        load->lqIdx < 0)
        return false;
    const auto &entry = loadQueue[load->lqIdx];
    if (!entry.physicalReady || entry.forwardingSource ||
        entry.physicalLines.size() != 1)
        return false;
    const auto line = entry.physicalLines.front().line;
    const auto mask = entry.physicalLines.front().bytes;
    bool matched = tsoStoresInFlight != 0;
    for (const auto &write : committedStoreBuffer) {
        if (write.firstSeq >= load->seqNum || write.progress.returned() ||
            write.line != line || write.flags.isSet(Request::SECURE) !=
                                      req->isSecure())
            continue;
        if (write.streaming || write.invalidated || write.staleTranslation)
            return false;
        for (auto bytes = mask; bytes; bytes &= bytes - 1) {
            const auto i = findLsbSet(bytes);
            if (write.mask[i] && write.sourceSequence[i] < load->seqNum)
                return false;
        }
        matched |= write.progress.issued();
    }
    if (!matched)
        return false;
    // Recheck on each timing-port attempt. The SQ cursor may have moved
    // into the committed buffer while the packet was waiting for retry.
    for (auto store = load->sqIt; store != storeWBIt;) {
        --store;
        if (!store->instruction()->effAddrValid() || !store->hasRequest() ||
            !store->physicalReady || store->request()->hasStaleTranslation())
            return false;
        if (store->request()->mainReq()->isSecure() != req->isSecure())
            continue;
        for (const auto &part : store->physicalLines) {
            if (part.line == line && ((part.bytes & mask) ||
                !isOrdinaryStore(store) || streamingInstruction(store->instruction())))
                return false;
        }
    }
    return true;
}

bool
LSQUnit::trySendPacket(bool isLoad, PacketPtr data_pkt)
{
    LSQRequest *request = dynamic_cast<LSQRequest*>(data_pkt->senderState);
    // When the L1 owns actual lookup service, a missing or stale early
    // ticket is re-arbitrated by the controller rather than at packet send.
    const bool bank_access = isLoad && request->instruction()->isLoad() &&
        !request->instruction()->isDataPrefetch() &&
        request->instruction()->effSize < 64 &&
        !data_pkt->req->isUncacheable() && !data_pkt->req->isStrictlyOrdered() &&
        !lsq->usesSpeculativeL1Lookup();

    bool width = false, bank = false, accepted = false;
    auto blocked = [&] { return lsq->cacheBlocked(); };
    auto measure = [&] {
        width = lsq->cachePortAvailable(isLoad, data_pkt->getSize());
        bank = !width || !bank_access || lsq->loadBankAvailable(data_pkt->getAddr());
    };
    auto noWidth = [&] { return !width; };
    auto conflict = [&] { return !bank; };
    auto bankStall = [&] { ++stats.loadBankConflicts; };
    auto send = [&] {
        std::shared_ptr<DemandMissObservation> observation;
        if (cpu->ferrerCoherenceStats.collect && !data_pkt->req->isUncacheable()) {
            auto ferrer = data_pkt->req->getExtension<FerrerCoherenceObservation>();
            if (!ferrer) {
                ferrer = std::make_shared<FerrerCoherenceObservation>();
                data_pkt->req->setExtension(ferrer);
            }
            const ThreadID tid = request->instruction()->threadNumber;
            ferrer->bind([cpu = cpu, tid](unsigned kind, int delta) {
                cpu->ferrerCoherenceStats.change(tid, kind, delta);
            });
        }
        if (cpu->cycleActivityStats.collectDemandEvents && isLoad &&
            request->instruction()->isLoad() &&
            !request->instruction()->isDataPrefetch()) {
            observation = data_pkt->req->getExtension<DemandMissObservation>();
            if (!observation) {
                observation = std::make_shared<DemandMissObservation>();
                data_pkt->req->setExtension(observation);
            }
            const ThreadID tid = request->instruction()->threadNumber;
            observation->begin([cpu = cpu, tid](unsigned kind, int delta) {
                cpu->cycleActivityStats.demandChange(tid, kind, delta);
            }, !data_pkt->req->isUncacheable());
        }
        if (isLoad && lsq->usesSpeculativeL1Lookup()) {
            if (disjointRead(request))
                data_pkt->req->setExtension(std::make_shared<DisjointRead>(
                    request->instruction()->seqNum));
            else
                data_pkt->req->removeExtension<DisjointRead>();
        }
        accepted = dcachePort->sendTimingReq(data_pkt);
        if (observation) {
            if (accepted)
                ++cpu->cycleActivityStats.acceptedDemandPackets;
            else
                observation->finish();
        }
    };
    auto granted = [&] { return accepted; };
    auto charge = [&] {
        if (auto ordered = data_pkt->req->getExtension<TSOOrderedStore>()) {
            fatal_if(!ordered->acceptedBySequencer,
                     "ordered TSO stores require a directly connected "
                     "Ruby Sequencer with ordered-store support");
        }
        lsq->cachePortBusy(isLoad, data_pkt->getSize());
        if (bank_access)
            lsq->noteLoadBank(data_pkt->getAddr());
    };
    auto waitForRetry = [&] {
        lsq->cacheBlocked(true);
        ++stats.blockedByCache;
    };
    if (!blocked()) {
        measure();
        if (!noWidth()) {
            if (conflict()) {
                bankStall();
            } else {
                send();
                if (granted())
                    charge();
                else
                    waitForRetry();
            }
        }
    }
    assert(accepted || isLoad || request == storeWBIt->request());
    DPRINTF(LSQUnit, "Packet [sn:%llu] accepted=%d blocked=%d\n",
            request->instruction()->seqNum, accepted, lsq->cacheBlocked());
    return accepted;
}

void
LSQUnit::startStaleTranslationFlush()
{
    DPRINTF(LSQUnit, "Unit %p marking stale translations %d %d\n", this,
        storeQueue.size(), loadQueue.size());
    // Retained loads have no outstanding packet whose completion could clear
    // the stale translation. Return them to ordinary translation replay
    // before waiting for the translation flush to drain.
    for (auto& entry : storeQueue) {
        if (entry.valid() && entry.hasRequest())
            entry.request()->markAsStaleTranslation();
    }
    for (auto& entry : loadQueue) {
        if (entry.storeWait && entry.storeWait->retained &&
            !entry.instruction()->isSquashed()) {
            selectiveBlockedLoads.erase({entry.storeWait->store,
                                         entry.instruction()->seqNum});
            reissueBlockedLoad(entry.instruction());
        } else if (entry.valid() && entry.hasRequest()) {
            auto *request = entry.request();
            const auto &inst = entry.instruction();
            // An unsent offer has no response to retire a stale address.
            // Once a fragment has issued, preserve the whole transaction
            // through the flush, including its remaining response duties.
            if ((request->queuedForRead || request->waitingForSplitResource()) &&
                !inst->isSquashed() && request->isMemAccessRequired() &&
                !request->outstandingPackets() && !request->hasReturnedData()) {
                discardForReplay(request);
                panic_if(!iewStage->replayOneMemInst(inst),
                         "Missing translation replay for load %llu",
                         inst->seqNum);
                cpu->wakePipeline();
            } else {
                request->markAsStaleTranslation();
            }
        }
    }
    for (auto &entry : committedStoreBuffer)
        entry.staleTranslation = !entry.progress.returned();
    sealAllNt(stats.ntSealConflict);
}

bool
LSQUnit::checkStaleTranslations() const
{
    // New cache-only reads are suppressed during TLBI synchronization.
    if (addressReadsInFlight)
        return true;
    DPRINTF(LSQUnit, "Unit %p checking stale translations\n", this);
    for (auto& entry : storeQueue) {
        if (entry.valid() && entry.hasRequest()
            && entry.request()->hasStaleTranslation())
            return true;
    }
    for (auto& entry : loadQueue) {
        if (entry.valid() && entry.hasRequest()
            && entry.request()->hasStaleTranslation())
            return true;
    }
    for (const auto &entry : committedStoreBuffer) {
        if (entry.staleTranslation)
            return true;
    }
    DPRINTF(LSQUnit, "Unit %p found no stale translations\n", this);
    return false;
}

void
LSQUnit::recvRetry()
{
    // Retry reopens arbitration. Only the store service point may consume
    // the SQ cursor, shared cache width and the accepted packet prefix.
    storePrepareChanged = true;
}

void
LSQUnit::dumpInsts() const
{
    cprintf("Load store queue: Dumping instructions.\n");
    cprintf("Load queue size: %i\n", loadQueue.size());
    cprintf("Load queue: ");

    for (const auto& e: loadQueue) {
        const DynInstPtr &inst(e.instruction());
        cprintf("%s.[sn:%llu] ", inst->pcState(), inst->seqNum);
    }
    cprintf("\n");

    cprintf("Store queue size: %i\n", storeQueue.size());
    cprintf("Store queue: ");

    for (const auto& e: storeQueue) {
        const DynInstPtr &inst(e.instruction());
        cprintf("%s.[sn:%llu] ", inst->pcState(), inst->seqNum);
    }

    cprintf("\n");

    cprintf("Selective load waits:%u\n", selectiveBlockedLoads.size());
    for (const auto &[key, load] : selectiveBlockedLoads) {
        const auto &wait = *loadQueue[load->lqIdx].storeWait;
        cprintf("Load [sn:%llu] waits for store [sn:%llu] "
                "data:%d address:%d retained:%d\n",
                key.second, key.first, wait.reason == WaitFor::Data,
                wait.reason == WaitFor::Address, wait.retained != nullptr);
    }
    cprintf("Committed store lines:%u in_flight:%d cache_blocked:%d\n",
            committedStoreBuffer.size(), tsoStoresInFlight, lsq->cacheBlocked());
}

BaseMMU *LSQUnit::getMMUPtr() { return cpu->mmu; }

unsigned int
LSQUnit::cacheLineSize()
{
    return cpu->cacheLineSize();
}

LSQUnit::MergeResult
LSQUnit::collectSameStartForwarding(LSQRequest *request, ssize_t load_idx)
{
    auto &entry = loadQueue[load_idx];
    const auto &load = entry.instruction();
    if (load->sqIt == storeWBIt && committedStoreBuffer.empty())
        return MergeResult::None;
    const auto &req = request->mainReq();
    if (cpu->checker || request->isSplit() || !entry.physicalReady ||
        !req->hasPaddr() || request->hasStaleTranslation() ||
        !canRetainLoadRequest(request) || req->isMasked() || req->isSwap() ||
        req->isAtomic() || req->isRelease() || req->isPTWalk() ||
        (req->getFlags() & Request::REP_BULK) ||
        !lsq->usesLoadCompletion(load, req))
        return MergeResult::None;
    const unsigned size = req->getSize();
    const Addr address = req->getPaddr();
    const Addr line = address & cacheBlockMask;
    HalfStoreCoverage halves{address, size};
    if (!halves.valid() || address - line + size > cacheLineSize())
        return MergeResult::None;

    // A missing source operand stalls the load only after we know the
    // entire pattern is eligible. Recheck all producers on that wakeup.
    InstSeqNum wait = 0;
    std::array<uint8_t, 64> data;
    auto store = load->sqIt;
    while (store != storeWBIt) {
        --store;
        if (!store->instruction()->effAddrValid())
            return MergeResult::None;
        if (!store->size())
            continue;
        if (!store->hasRequest() || !store->physicalReady ||
            store->request()->hasStaleTranslation())
            return MergeResult::None;
        const auto &write = store->request()->mainReq();
        if (write->isSecure() != req->isSecure() ||
            !PhysicalLineCoverage::intersects(entry.physicalLines,
                                              store->physicalLines))
            continue;
        if (!isOrdinaryStore(store) || streamingInstruction(store->instruction()))
            return MergeResult::None;
        const Addr start = write->getPaddr();
        const auto sequence = store->instruction()->seqNum;
        const bool ready = !store->instruction()->isStoreAddress() ||
                           store->dataReady();
        for (unsigned i = 0; i < size; ++i) {
            const Addr addr = address + i;
            if (halves.has(i) || addr < start || addr - start >= store->size())
                continue;
            if (!halves.take(i, start, store->size(), sequence))
                return MergeResult::None;
            if (ready)
                data[i] = store->data()[addr - start];
            else
                wait = sequence;
        }
        if (halves.pair())
            break;
    }

    const bool from_sq = halves.covered;
    bool mixed = false;
    for (auto it = committedStoreBuffer.rbegin();
         it != committedStoreBuffer.rend() && !halves.pair(); ++it) {
        if (it->line != line || it->progress.returned() ||
            it->firstSeq >= load->seqNum ||
            it->flags.isSet(Request::SECURE) != req->isSecure())
            continue;
        for (unsigned i = 0; i < size; ++i) {
            const unsigned offset = address - line + i;
            if (halves.has(i) || !it->mask[offset])
                continue;
            if (from_sq && !mixed) {
                ++stats.sameStartMixedStoreProducers;
                mixed = true;
            }
            if (it->streaming || it->invalidated || it->staleTranslation ||
                it->sourceSequence[offset] >= load->seqNum ||
                !halves.take(i, it->sourceStart[offset], it->sourceWidth[offset],
                             it->sourceSequence[offset])) {
                if (mixed)
                    ++stats.sameStartMixedStoreRejected;
                return MergeResult::None;
            }
            data[i] = it->data[offset];
        }
    }
    if (!halves.pair() && !(size <= 16 && halves.lowOnly())) {
        if (mixed)
            ++stats.sameStartMixedStoreRejected;
        return MergeResult::None;
    }
    if (wait) {
        ++stats.splitStoreDataWaits;
        if (waitForStore(request, wait, WaitFor::Data))
            ++stats.retainedStoreDataWaits;
        return MergeResult::Handled;
    }

    entry.forwardingSource = halves.low;
    entry.partial.emplace();
    auto &bytes = *entry.partial;
    bytes.physicalStart = address;
    bytes.highSource = halves.high;
    bytes.mask.resize(size, true);
    ++stats.forwLoads;
    if (!halves.high) {
        bytes.data.assign(data.begin(), data.begin() + size / 2);
        std::fill(bytes.mask.begin() + size / 2, bytes.mask.end(), false);
        bytes.halfWidth = true;
        bytes.selected = curTick();
        ++stats.halfWidthLoads;
        ++stats.sameStartPartialLoads;
        return MergeResult::Cache;
    }

    // The two halves use one parallel read. The ordinary blocked-return
    // delay is inapplicable. scheduleWriteback arbitrates shared completion.
    if (!load->memData)
        load->memData = new uint8_t[size];
    std::memcpy(load->memData, data.data(), size);
    auto *packet = new Packet(req, MemCmd::ReadReq);
    packet->dataStatic(load->memData);
    request->noteNativeTerminal(TaoTraceNativeTerminalReason::StoreForward);
    request->completeLocalAccess();
    const Cycles delay = storeForwardingLatency + halfWidthPartialMergeLatency;
    scheduleWriteback(load, packet, cpu->clockEdge(delay));
    ++stats.dualHalfForwards;
    stats.dualHalfServiceCycles += uint64_t(delay);
    return MergeResult::Handled;
}

bool
LSQUnit::forwardFromStoreBuffer(LSQRequest *request, ssize_t load_idx)
{
    if (committedStoreBuffer.empty())
        return false;
    LQEntry &load_entry = loadQueue[load_idx];
    const DynInstPtr load = load_entry.instruction();
    const auto req = request->mainReq();
    const unsigned size = req->getSize();
    const bool ordinary = !request->isSplit() && !req->isLLSC() &&
        !req->isLockedRMW() && !req->isSwap() && !req->isAtomic() &&
        !req->isAcquire() && !req->isRelease() && !req->isMemMgmt() &&
        !req->isLocalAccess() && !req->isUncacheable() &&
        !req->isStrictlyOrdered() && !req->isCacheMaintenance() &&
        !req->isMasked() && !load->isAtomic() &&
        !load->isReadBarrier() && !load->isWriteBarrier() &&
        !load->inHtmTransactionalState();

    bool overlap = false;
    assert(!committedStoreBuffer.front().progress.returned());
    auto *waiting = &committedStoreBuffer.front();

    // A normal split load is not an ordering barrier. The main request's
    // physical address is only a placeholder for split operations, so use
    // the translated fragments; adjacent virtual pages need not be adjacent
    // in physical memory. Keep the conservative wait for special accesses.
    const bool ordinary_split = request->isSplit() && !req->isLLSC() &&
        !req->isReadModifyWrite() && !req->isAtomic() && !req->isAcquire() &&
        !req->isLocalAccess() && !req->isUncacheable() &&
        !req->isStrictlyOrdered() && !req->isCacheMaintenance() &&
        !req->isMemMgmt() && !(req->getFlags() & Request::NO_ACCESS) &&
        !req->isMasked() && !load->isAtomic() && !load->isReadBarrier() &&
        !load->isWriteBarrier() && !load->inHtmTransactionalState() &&
        !request->_reqs.empty() && std::none_of(
            request->_reqs.begin(), request->_reqs.end(),
            [](const auto &fragment) {
                return fragment->isLocalAccess() || fragment->isAcquire() ||
                    (fragment->getFlags() & Request::NO_ACCESS);
            });
    if (ordinary_split) {
        bool unknown_translation = false;
        for (auto entry = committedStoreBuffer.rbegin();
             entry != committedStoreBuffer.rend(); ++entry) {
            if (entry->progress.returned() || entry->firstSeq >= load->seqNum)
                continue;
            for (const auto &fragment : request->_reqs) {
                if (!fragment->hasPaddr()) {
                    unknown_translation = true;
                    continue;
                }
                if ((fragment->getPaddr() & cacheBlockMask) != entry->line ||
                    entry->flags.isSet(Request::SECURE) != fragment->isSecure())
                    continue;
                const auto &enabled = fragment->getByteEnable();
                for (unsigned byte = 0; byte < fragment->getSize(); ++byte) {
                    const Addr addr = fragment->getPaddr() + byte;
                    if (enabled[byte] && addr >= entry->line &&
                        addr - entry->line < entry->mask.size() &&
                        entry->mask[addr - entry->line]) {
                        overlap = true;
                        waiting = &*entry;
                        break;
                    }
                }
                if (overlap)
                    break;
            }
            if (overlap)
                break;
        }
        // An untranslated/faulting fragment cannot establish non-overlap.
        if (!overlap && !unknown_translation)
            return false;
    }
    if (ordinary) {
        const Addr address = req->getPaddr();
        const Addr line = address & cacheBlockMask;
        const unsigned offset = address - line;
        for (auto entry = committedStoreBuffer.rbegin();
             entry != committedStoreBuffer.rend(); ++entry) {
            if (entry->line != line || entry->progress.returned() ||
                entry->firstSeq >= load->seqNum ||
                entry->flags.isSet(Request::SECURE) != req->isSecure())
                continue;

            // Each architectural store belongs to exactly one line entry.
            // Missing bytes in the youngest overlapping entry cannot be
            // supplied by an older entry of that same producer.
            assert(offset + size <= entry->mask.size());
            const auto producer = entry->sourceSequence[offset];
            bool full = !entry->invalidated;
            for (unsigned byte = offset; byte < offset + size; ++byte) {
                overlap |= entry->mask[byte];
                full &= entry->mask[byte] &&
                    entry->sourceSequence[byte] == producer;
            }
            if (!overlap)
                continue;
            if (!full) {
                waiting = &*entry;
                break;
            }
            load_entry.forwardingSource = producer;
            DPRINTF(LSQUnit, "Store buffer forwards load [sn:%llu] "
                    "vaddr %#x paddr %#x producer [sn:%llu]\n",
                    load->seqNum, req->getVaddr(), address, producer);
            request->noteNativeTerminal(
                TaoTraceNativeTerminalReason::StoreForward);
            if (!load->memData)
                load->memData = new uint8_t[size];
            std::memcpy(load->memData, entry->data.data() + offset, size);
            PacketPtr pkt = new Packet(req, MemCmd::ReadReq);
            pkt->dataStatic(load->memData);
            request->completeLocalAccess();
            scheduleWriteback(load, pkt, storeForwardingLatency > Cycles(0) ?
                cpu->clockEdge(storeForwardingLatency) : curTick());
            ++stats.forwLoads;
            ++stats.storeBufferForwardedLoads;
            return true;
        }
        if (!overlap)
            return false;
    }

    if (ordinary || (ordinary_split && overlap)) {
        if (load_entry.noteForwardWait())
            ++cpu->loadBlockedStats.STORE_FORWARD;
        ++cpu->loadBlockedStats.bufferForwardChecksBlocked;
        if (load_entry.noteForwardBlock())
            ++stats.storeForwardBlockedLoads;
        if (load_entry.firstOverlapFailure())
            ++cpu->loadBlockedStats.distinctBlockedLoads;
    }
    sealNtLine(*waiting, stats.ntSealConflict);
    waitForStore(request, waiting->firstSeq, WaitFor::Publication);
    ++stats.storeBufferPartialWaits;
    return true;
}

DynInstPtr
LSQUnit::unresolvedStore(LSQRequest *request)
{
    const auto &load_inst = request->instruction();
    auto older = load_inst->sqIt;
    assert(older >= storeWBIt);
    while (older != storeWBIt) {
        --older;
        const auto &store = older->instruction();
        if (store->effAddrValid() || !store->readMemAccPredicate())
            continue;
        auto *pending_store = store->savedRequest;
        const auto load_req = request->mainReq();
        const auto store_req = pending_store && !pending_store->isReleased()
            ? pending_store->mainReq() : RequestPtr();
        const auto ordinary = [](const RequestPtr &req) {
            return req && req->hasVaddr() && req->hasPaddr() &&
                req->hasSize() && req->getSize() && !req->hasNoAddr() &&
                !req->isMasked() && !req->isLLSC() && !req->isAtomic() &&
                !req->isReadModifyWrite() && !req->isSwap() &&
                !req->isAcquire() && !req->isRelease() &&
                !req->isLocalAccess() && !req->isUncacheable() &&
                !req->isStrictlyOrdered() && !req->isCacheMaintenance() &&
                !req->isMemMgmt() &&
                !(req->getFlags() & (Request::NO_ACCESS |
                                    Request::STORE_NO_DATA));
        };
        if (pending_store && !pending_store->isReleased() &&
            pending_store->isTranslationComplete() &&
            pending_store->isMemAccessRequired() &&
            !pending_store->hasStaleTranslation() &&
            store->fault == NoFault && store->isStore() &&
            !store->isStoreConditional() && !store->isAtomic() &&
            !store->isReadBarrier() && !store->isWriteBarrier() &&
            !store->inHtmTransactionalState() &&
            older->size() == 0 &&
            !pending_store->isSplit() && !request->isSplit() &&
            canRetainLoadRequest(request) && ordinary(store_req) &&
            ordinary(load_req)) {
            const Addr store_offset = store_req->getVaddr() & 4095;
            const Addr load_offset = load_req->getVaddr() & 4095;
            const unsigned store_size = store_req->getSize();
            const unsigned load_size = load_req->getSize();
            if (store_size <= 4096 - store_offset &&
                load_size <= 4096 - load_offset &&
                (store_offset + store_size <= load_offset ||
                 load_offset + load_size <= store_offset)) {
                continue;
            }
        }
        return store;
    }
    return nullptr;
}

LSQUnit::AddrRangeCoverage
LSQUnit::storeCoverage(LSQRequest *request, const LQEntry &load_entry,
                       SQIterator store_it, bool &forward_overlap)
{
    using Coverage = AddrRangeCoverage;
    forward_overlap = false;
    const unsigned store_size = store_it->size();
    if (!store_size || store_it->instruction()->strictlyOrdered())
        return Coverage::NoAddrRangeCoverage;

    auto *store_request = store_it->request();
    const auto &readBytes = load_entry.physicalLines;
    const auto &writeBytes = store_it->physicalLines;
    const bool complete = load_entry.physicalReady &&
        store_it->physicalReady && !request->hasStaleTranslation() &&
        !store_request->hasStaleTranslation();
    if (complete && !PhysicalLineCoverage::intersects(readBytes, writeBytes))
        return Coverage::NoAddrRangeCoverage;

    const auto &store_req = store_request->mainReq();
    if (store_req && store_req->isCacheMaintenance())
        return Coverage::NoAddrRangeCoverage;
    assert(store_it->instruction()->effAddrValid());
    // A faulting prefix cannot rule out an alias. Wait for older writes.
    if (!complete)
        return Coverage::PartialAddrRangeCoverage;
    const auto &load_req = request->mainReq();
    if (store_req->isSecure() != load_req->isSecure())
        return Coverage::NoAddrRangeCoverage;

    forward_overlap = true;
    // A locked read must reach Ruby to create the paired write transaction.
    if (!request->isSplit() && !store_request->isSplit()) {
        const bool covered =
            !store_it->instruction()->isAtomic() &&
            !load_req->isLLSC() && !load_req->isLockedRMW() &&
            !load_req->isSwap() && !load_req->isAtomic() &&
            !load_req->isUncacheable() && !load_req->isStrictlyOrdered() &&
            !load_req->isAcquire() && !load_req->isMemMgmt() &&
            load_req->getPaddr() >= store_req->getPaddr() &&
            load_req->getPaddr() - store_req->getPaddr() +
                load_req->getSize() <= store_size &&
            PhysicalLineCoverage::contains(writeBytes, readBytes);
        return covered ? Coverage::FullAddrRangeCoverage :
                         Coverage::PartialAddrRangeCoverage;
    }

    const auto &load_inst = request->instruction();
    // A split request has a dummy paddr. Forward only fully translated
    // identical, ordinary accesses within one page, before any fragment
    // is sampled. The search already ruled out younger producers.
    auto ordinary = [](const RequestPtr &r) {
        return !r->isMasked() && !r->isLLSC() &&
            !r->isAtomic() && !r->isReadModifyWrite() &&
            !r->isAcquire() && !r->isRelease() &&
            !r->isSwap() &&
            !r->isLocalAccess() && !r->isUncacheable() &&
            !r->isStrictlyOrdered() &&
            !r->isCacheMaintenance() && !r->isMemMgmt() &&
            !(r->getFlags() & (Request::NO_ACCESS |
                              Request::STORE_NO_DATA));
    };
    const auto load_size = load_req->getSize();
    const bool split_candidate = request->isSplit() &&
        store_request->isSplit() && load_size &&
        load_req->hasVaddr() && store_req->hasVaddr() &&
        load_req->getVaddr() == store_req->getVaddr() &&
        load_size == store_req->getSize() &&
        (load_req->getVaddr() & 4095) + load_size <= 4096 &&
        PhysicalLineCoverage::byteCount(readBytes) == load_size &&
        PhysicalLineCoverage::byteCount(writeBytes) == load_size &&
        readBytes == writeBytes &&
        ordinary(load_req) && ordinary(store_req) &&
        !cpu->checker &&
        !load_inst->isAtomic() &&
        !store_it->instruction()->isAtomic() &&
        !store_it->instruction()->isStoreConditional() &&
        !load_inst->inHtmTransactionalState() &&
        !store_it->instruction()->inHtmTransactionalState() &&
        !request->hasBuiltPackets() &&
        !request->isAnyOutstandingRequest() &&
        !request->hasReturnedData();
    if (split_candidate)
        ++stats.samePageSplitCandidates;
    return split_candidate ? Coverage::FullAddrRangeCoverage :
                             Coverage::PartialAddrRangeCoverage;
}

void
LSQUnit::forwardStore(LSQRequest *request, LQEntry &load_entry, SQIterator store_it)
{
    const auto &load_inst = load_entry.instruction();
    if (request->isSplit())
        ++stats.samePageSplitForwarded;
    load_entry.forwardingSource = store_it->instruction()->seqNum;
    request->noteNativeTerminal(
        TaoTraceNativeTerminalReason::StoreForward);
    // Get shift amount for offset into the store's data.
    const unsigned shift_amt = request->isSplit() ? 0 :
        request->mainReq()->getPaddr() -
            store_it->request()->mainReq()->getPaddr();

    // Allocate memory if this is the first time a load is issued.
    if (!load_inst->memData) {
        load_inst->memData =
            new uint8_t[request->mainReq()->getSize()];
    }
    if (store_it->isAllZeros())
        memset(load_inst->memData, 0,
                request->mainReq()->getSize());
    else
        memcpy(load_inst->memData,
            store_it->data() + shift_amt,
            request->mainReq()->getSize());

    DPRINTF(LSQUnit, "Forwarding from store idx %i to load to "
            "addr %#x\n", store_it._idx,
            request->mainReq()->getVaddr());

    PacketPtr data_pkt = new Packet(request->mainReq(),
            MemCmd::ReadReq);
    data_pkt->dataStatic(load_inst->memData);

    // hardware transactional memory
    // Store to load forwarding within a transaction
    // This should be okay because the store will be sent to
    // the memory subsystem and subsequently get added to the
    // write set of the transaction. The write set has a stronger
    // property than the read set, so the load doesn't necessarily
    // have to be there.
    assert(!request->mainReq()->isHTMCmd());
    if (load_inst->inHtmTransactionalState()) {
        assert(!storeQueue[store_it._idx].publication.completed());
        assert (
            storeQueue[store_it._idx].instruction()->
              inHtmTransactionalState());
        assert (
            load_inst->getHtmTransactionUid() ==
            storeQueue[store_it._idx].instruction()->
              getHtmTransactionUid());
        data_pkt->setHtmTransactional(
            load_inst->getHtmTransactionUid());
        DPRINTF(HtmCpu, "HTM LD (ST2LDF) "
          "pc=0x%lx - vaddr=0x%lx - "
          "paddr=0x%lx - htmUid=%u\n",
          load_inst->pcState().instAddr(),
          data_pkt->req->hasVaddr() ?
            data_pkt->req->getVaddr() : 0lu,
          data_pkt->getAddr(),
          load_inst->getHtmTransactionUid());
    }

    const bool address_timing_eligible =
        storeAddressForwardLatency > Cycles(0) &&
        !request->isSplit() && canRetainLoadRequest(request) &&
        !request->mainReq()->isMasked() &&
        isOrdinaryStore(store_it) &&
        store_it->addressReadyTick() != MaxTick;
    request->completeLocalAccess();

    Tick ready = storeForwardingLatency > Cycles(0) ?
        cpu->clockEdge(storeForwardingLatency) : curTick();
    if (address_timing_eligible) {
        const Tick address_ready = store_it->addressReadyTick() +
            cpu->cyclesToTicks(storeAddressForwardLatency);
        if (address_ready > ready) {
            ready = address_ready;
            ++stats.storeAddressForwardDelayed;
        }
    }
    scheduleWriteback(load_inst, data_pkt, ready);

    // Don't need to do anything special for split loads.
    ++stats.forwLoads;
}

Fault
LSQUnit::read(LSQRequest *request, ssize_t load_idx)
{
    auto &load_entry = loadQueue[load_idx];
    const auto &load_inst = load_entry.instruction();
    assert(load_inst && !load_inst->isExecuted());
    load_entry.setRequest(request);
    Fault fault = NoFault;
    DynInstPtr store;
    auto store_it = load_inst->sqIt;
    auto coverage = AddrRangeCoverage::NoAddrRangeCoverage;
    bool forward_overlap = false;

    auto locked = [&] { return load_inst->lockedAddressProbe && !load_inst->isAtCommit(); };
    auto probe = [&] {
        // This issue has only established the address. It must not take
        // Ruby's line lock, read bytes, forward data or complete a load.
        // Revalidate translation on the ordered issue. A rejected hint
        // need not be retried: the real read still obtains permission.
        const auto req = request->mainReq();
        if (!lsq->cacheBlocked() && !request->isSplit() &&
            !request->hasStaleTranslation() && req->hasPaddr() &&
            req->isLockedRMW() && !req->isLocalAccess() &&
            !req->isStrictlyOrdered() && !req->isUncacheable() &&
            !req->isMasked() && !olderReadOnLine(load_inst->seqNum, *req) &&
            sendOwnershipPrepare(load_inst, req, true)) {
            ++stats.lockedPrepareIssued;
        }
        ++stats.lockedOrderReplays;
        discardForReplay(request);
    };
    auto retry = [&] { return request->retrying(); };
    auto reoffer = [&] { lsq->offerLoad(request); };
    auto restore = [&] {
        if (load_entry.lockedPrepare && !request->isSplit()) {
            const auto &req = request->mainReq();
            if (req->isLockedRMW() && req->hasPaddr() &&
                req->getPaddr() == load_entry.lockedPrepare->physical)
                req->setExtension(load_entry.lockedPrepare);
        }
    };
    auto ordered = [&] {
        return request->mainReq()->isStrictlyOrdered() &&
               (load_idx != loadQueue.head() || !load_inst->isAtCommit());
    };
    auto replay = [&] {
        discardForReplay(request);
        fault = std::make_shared<GenericISA::M5PanicFault>(
            "Strictly ordered load [sn:%llx] PC %s\n",
            load_inst->seqNum, load_inst->pcState());
    };
    auto prefetch = [&] { return load_inst->isDataPrefetch(); };
    auto disambiguate = [&] { store = unresolvedStore(request); };
    auto unresolved = [&] { return bool(store); };
    auto waitAddress = [&] {
        auto *pending_store = store->savedRequest;
        const auto load_req = request->mainReq();
        const auto store_req = pending_store && !pending_store->isReleased()
            ? pending_store->mainReq() : RequestPtr();
        // This is an actual wait in the conservative model, not a new
        // comparator or a claim that the hardware uses this rule. Until
        // translation finishes, equal page offsets on different virtual
        // pages do not establish whether the physical bytes alias.
        auto &blocked = cpu->loadBlockedStats;
        ++blocked.modelUnresolvedStoreWaits;
        bool physical_candidate = false;
        if (cpu->collectMemoryAliasDiagnostics) {
            if (!pending_store || pending_store->isReleased() ||
                pending_store->isTranslationComplete() || !store_req ||
                !store_req->hasVaddr() || !load_req ||
                !load_req->hasVaddr()) {
                ++blocked.modelUnknownStoreAddress;
            } else if ((store_req->getVaddr() & 4095) !=
                       (load_req->getVaddr() & 4095)) {
                ++blocked.modelDifferentPageOffset;
            } else if ((store_req->getVaddr() >> 12) ==
                       (load_req->getVaddr() >> 12)) {
                ++blocked.modelSameVirtualPage;
            } else {
                physical_candidate = !request->isSplit() &&
                    !pending_store->isSplit() && load_req->hasPaddr();
            }
        }
        auto &entry = loadQueue[load_inst->lqIdx];
        // With the older address already ready or in the issue pipe, the
        // ordinary retry will reach the cache before a speculative fill
        // could help. Issuing a separate packet now also turns a demand
        // miss into an artificial follow-on hit in the fill buffer.
        if (cpu->frontend && !entry.addressReadAttempted &&
            !pending_store && !store->isIssued() && !store->readyToIssue() &&
            canReadBeforeStoreAddress(request, entry)) {
            entry.addressReadAttempted = true;
            tryAddressWaitRead(load_req);
        }
        if (entry.observing && !entry.addressWaitObserved) {
            entry.addressWaitObserved = true;
            iewStage->instQueue.memoryDependence(lsqID).noteAddressWait();
        }
        waitForStore(request, store->seqNum, WaitFor::Address,
                     physical_candidate);
    };
    auto llsc = [&] { return request->mainReq()->isLLSC(); };
    auto acquire = [&] {
        // Disable recording the result temporarily.  Writing to misc
        // regs normally updates the result, but this is not the
        // desired behavior when handling store conditionals.
        load_inst->recordResult(false);
        load_inst->tcBase()->getIsaPtr()->handleLockedRead(load_inst.get(),
                request->mainReq());
        load_inst->recordResult(cpu->checker != nullptr);
    };
    auto local = [&] { return request->mainReq()->isLocalAccess(); };
    auto readLocal = [&] {
        request->noteNativeTerminal(
            TaoTraceNativeTerminalReason::LocalAccess);
        assert(!load_inst->memData);
        load_inst->memData = new uint8_t[MaxDataBytes];

        gem5::ThreadContext *thread = cpu->tcBase(lsqID);
        PacketPtr main_pkt = new Packet(request->mainReq(), MemCmd::ReadReq);

        main_pkt->dataStatic(load_inst->memData);

        Cycles delay = request->mainReq()->localAccessor(thread, main_pkt);
        request->completeLocalAccess();

        scheduleWriteback(load_inst, main_pkt, cpu->clockEdge(delay));
    };
    auto older = [&] { return store_it != storeWBIt; };
    auto compare = [&] {
        assert(store_it > storeWBIt);
        --store_it;
        assert(store_it->valid() && store_it->instruction()->seqNum < load_inst->seqNum);
        coverage = storeCoverage(request, load_entry, store_it, forward_overlap);
    };
    auto disjoint = [&] { return coverage == AddrRangeCoverage::NoAddrRangeCoverage; };
    auto needData = [&] {
        return store_it->instruction()->isStoreAddress() &&
               !store_it->dataReady() && !request->mainReq()->isLLSC();
    };
    auto waitData = [&] {
        ++stats.splitStoreDataWaits;
        if (waitForStore(request, store_it->instruction()->seqNum,
                         WaitFor::Data))
            ++stats.retainedStoreDataWaits;
    };
    auto covers = [&] { return coverage == AddrRangeCoverage::FullAddrRangeCoverage; };
    auto forward = [&] { forwardStore(request, load_entry, store_it); };
    auto waitPublication = [&] {
        panic_if(store_it->publication.completed(), "Forward from completed store");
        if (forward_overlap) {
            if (load_entry.noteForwardWait())
                ++cpu->loadBlockedStats.STORE_FORWARD;
            ++cpu->loadBlockedStats.sqForwardChecksBlocked;
        }
        if (forward_overlap && load_entry.firstOverlapFailure())
            ++cpu->loadBlockedStats.distinctBlockedLoads;
        if (waitForStore(request, store_it->instruction()->seqNum,
                         WaitFor::Publication)) {
            if (load_entry.noteForwardBlock())
                ++stats.storeForwardBlockedLoads;
            ++stats.selectivePartialWaits;
        }
    };
    auto send = [&] {
        // If there's no forwarding case, then go access memory
        DPRINTF(LSQUnit, "Doing memory access for inst [sn:%lli] PC %s "
                "vaddr %#x paddr %#x size %u\n",
                load_inst->seqNum, load_inst->pcState(),
                request->mainReq()->hasVaddr() ?
                    request->mainReq()->getVaddr() : 0,
                request->mainReq()->hasPaddr() ?
                    request->mainReq()->getPaddr() : 0,
                request->mainReq()->getSize());

        // Allocate memory if this is the first time a load is issued.
        if (!load_inst->memData) {
            load_inst->memData = new uint8_t[request->mainReq()->getSize()];
        }

        // hardware transactional memory
        if (request->mainReq()->isHTMCmd()) {
            // this is a simple sanity check
            // the Ruby cache controller will set
            // memData to 0x0ul if successful.
            *load_inst->memData = (uint64_t) 0x1ull;
        }

        // Execution-port admission models AGU issue; packet admission below
        // models the separate L1 data service, charged only on successful send.

        request->buildPackets();
        lsq->offerLoad(request);
    };
    // A retry owns an immutable packet prefix. Only a fresh or retained
    // translated load competes for byte forwarding, youngest store first.
    if (locked()) {
        probe();
        return NoFault;
    }
    if (retry()) {
        reoffer();
        return NoFault;
    }
    restore();
    if (ordered()) {
        replay();
        return fault;
    }
    if (!prefetch()) {
        disambiguate();
        if (unresolved()) {
            waitAddress();
            return NoFault;
        }
    }
    if (llsc())
        acquire();
    if (local()) {
        readLocal();
        return NoFault;
    }
    if (!prefetch()) {
        switch (collectSameStartForwarding(request, load_idx)) {
          case MergeResult::Handled:
            return NoFault;
          case MergeResult::Cache:
            send();
            return NoFault;
          case MergeResult::None:
            break;
        }
        while (older()) {
            compare();
            if (disjoint())
                continue;
            if (needData())
                waitData();
            else if (covers())
                forward();
            else
                waitPublication();
            return NoFault;
        }
        if (forwardFromStoreBuffer(request, load_idx))
            return NoFault;
    }
    send();
    return NoFault;
}

Fault
LSQUnit::write(LSQRequest *request, uint8_t *data, ssize_t store_idx)
{
    assert(storeQueue[store_idx].valid());

    DPRINTF(LSQUnit, "Doing write to store idx %i, addr %#x | storeHead:%i "
            "[sn:%llu]\n",
            store_idx - 1, request->req()->getPaddr(), storeQueue.head() - 1,
            storeQueue[store_idx].instruction()->seqNum);

    storeQueue[store_idx].setRequest(request);
    storeQueue[store_idx].physicalReady =
        request->physicalLineMasks(storeQueue[store_idx].physicalLines);
    unsigned size = request->_size;
    storeQueue[store_idx].size() = size;
    if (storeAddressForwardLatency > Cycles(0))
        storeQueue[store_idx].addressReadyTick() = curTick();
    if (storeQueue[store_idx].instruction()->isStoreAddress()) {
        if (!storeQueue[store_idx].addressReady() &&
            !storeQueue[store_idx].dataReady())
            ++stats.splitStoreAddressFirst;
        storeQueue[store_idx].acceptAddress();
        panic_if(storeQueue[store_idx].dataReady() &&
                 storeQueue[store_idx].dataBytes() != size,
                 "Store address and data sizes disagree");
        return NoFault;
    }
    bool store_no_data =
        request->mainReq()->getFlags() & Request::STORE_NO_DATA;
    storeQueue[store_idx].isAllZeros() = store_no_data;
    assert(size <= SQEntry::DataSize || store_no_data);

    // copy data into the storeQueue only if the store request has valid data
    if (!(request->req()->getFlags() & Request::CACHE_BLOCK_ZERO) &&
        !request->req()->isCacheMaintenance() &&
        !request->req()->isAtomic())
        memcpy(storeQueue[store_idx].data(), data, size);

    // This function only writes the data to the store queue, so no fault
    // can happen here.
    return NoFault;
}

InstSeqNum
LSQUnit::getLoadHeadSeqNum()
{
    if (loadQueue.front().valid())
        return loadQueue.front().instruction()->seqNum;
    else
        return 0;
}

InstSeqNum
LSQUnit::getStoreHeadSeqNum()
{
    if (storeQueue.front().valid())
        return storeQueue.front().instruction()->seqNum;
    else
        return 0;
}

LSQUnit::LSQUnit(const LSQUnit &l) : stats(*this)
{ panic("LSQUnit is not copy-able"); }

} // namespace o3
} // namespace gem5
