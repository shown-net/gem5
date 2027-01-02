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
#include "arch/x86/page_size.hh"
#include "mem/functional_translation.hh"
#include "base/str.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/execution_context.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/store_address_check.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/o3/physical_byte_coverage.hh"
#include "debug/Activity.hh"
#include "debug/HtmCpu.hh"
#include "debug/LSQUnit.hh"
#include "mem/htm.hh"
#include "debug/MemoryOrdering.hh"
#include "mem/cache_eviction.hh"
#include "mem/ferrer_coherence_observation.hh"
#include "mem/l1_data_access.hh"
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
    if (_valid)
        clear();
}

void
LSQEntry::clear()
{
    if (_inst) {
        assert(_inst->memorySlot == this);
        _inst->memorySlot = nullptr;
    }
    if (_request)
        _request->freeLSQEntry();
    setRequest(nullptr);
    _inst = nullptr;
    virtualAddress = physicalAddress = 0;
    accessBytes = 0;
    accessFlags = 0;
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
    assert(!_inst->memorySlot);
    _inst->memorySlot = this;
    _valid = true;
    _size = 0;
    _overlapFailed = false;
    _forwardBlockObserved = false;
    _forwardWaitActive = false;
}

void
SQEntry::bindStore(const DynInstPtr &inst)
{
    set(inst);
    if (!inst->isStore() || inst->isStoreConditional() || inst->isAtomic() ||
        inst->inHtmTransactionalState() || inst->isDataPrefetch())
        _operation = Operation::Special;
    else if (inst->isReadBarrier() || inst->isWriteBarrier())
        _operation = Operation::BarrierStore;
    else
        _operation = Operation::Ordinary;
    _streaming = inst->macroop && inst->macroop->nonTemporalStore();
}

void
SQEntry::clear()
{
    LSQEntry::clear();
    publication = {};
    refill.reset();
    delayedTranslation = false;
    countedOffsetBypass = false;
    pageRelease = 0;
    probe = Probe::None;
    _isAllZeros = false;
    _access = Access::Ordered;
    _dataInstruction = nullptr;
    operands = {};
    _data.clear();
    _addressReadyTick = MaxTick;
}

void
LSQUnit::scheduleWriteback(const DynInstPtr &inst, PacketPtr pkt, Tick due)
{
    auto *request = inst->memoryRequest();
    assert(request);
    request->writebackScheduled();
    writebacks.append(due, {pkt, request},
        [](const Writeback &item) { return item.request->sequence; });
    cpu->refreshPipelineWake();
}

void
LSQUnit::Writeback::process()
{
    auto *lsqPtr = &request->_port;
    assert(!lsqPtr->cpu->switchedOut());

    if (!request->consumerLive()) {
        ++lsqPtr->stats.ignoredResponses;
        request->writebackDone();
        delete pkt;
        return;
    }
    const auto inst = request->instruction();
    if (lsqPtr->lsq->usesLoadCompletion(inst, request->mainReq())) {
        lsqPtr->lsq->enqueueLoadCompletion(request, std::unique_ptr<Packet>(pkt));
        return;
    }
    lsqPtr->writeback(inst, pkt);
    request->writebackDone();
    delete pkt;
    if (inst->isStoreConditional())
        lsqPtr->completeStore(lsqPtr->storeQueue.getIterator(inst->sqIdx));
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
    if (inst->isSquashed() || inst->memoryRequest() != request)
        return;

    if (request->needWBToRegister()) {
        assert(inst->isLoad() || inst->isStoreConditional() || inst->isAtomic());
        if (pkt->htmTransactionFailedInCache())
            request->mainPacket()->setHtmTransactionFailedInCache(
                pkt->getHtmTransactionFailedInCacheRC());

        if (lsq->usesLoadCompletion(inst, request->mainReq())) {
            queueLoadResult(inst, request);
            return;
        }

        if (lsq->usesSplitLoadResources())
            lsq->releaseSplitLoadResource(request);
        cpu->recordCompletedLoad(inst);
        writeback(inst, request->mainPacket());
        if (inst->isStore() || inst->isAtomic()) {
            request->writebackDone();
            completeStore(storeQueue.getIterator(inst->sqIdx));
        }
    } else if (inst->isStore()) {
        completeStore(storeQueue.getIterator(inst->sqIdx));
    } else if ((inst->isDataPrefetch() || inst->isInstPrefetch()) &&
               !inst->isExecuted()) {
        // A fault-free non-HTM prefetch already completed on acceptance.
        iewStage->wakeCPU();
        inst->setExecuted();
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
    }
}

void
LSQUnit::queueLoadResult(const DynInstPtr &inst, LSQRequest *request)
{
    const auto &entry = loadQueue[inst->lqIdx];
    const auto &partial = entry.partial;
    const bool merge = partial && partial->halfWidth;
    if (merge) {
        ++stats.partialResponses;
        stats.partialResponseCycles +=
            cpu->ticksToCycles(curTick() - partial->selected);
    }
    request->writebackScheduled();
    Cycles merge_delay(0);
    if (merge) {
        assert(!request->isSplit());
        merge_delay = halfWidthPartialMergeLatency;
    }
    const Cycles blocked_delay = !merge && entry.forwardBlockObserved() ?
        blockedLoadReturnExtraLatency : Cycles(0);
    const Cycles split_delay = request->isSplit() ?
        splitLoadExtraLatency : Cycles(0);
    if (split_delay > Cycles(0))
        ++cpu->loadBlockedStats.modelSplitCompletionDelayed;
    if (request->isSplit() && lsq->usesSplitLoadAssembly()) {
        lsq->enqueueSplitLoadAssembly(request, blocked_delay + split_delay);
    } else {
        lsq->enqueueLoadCompletion(request, nullptr, true,
            blocked_delay + split_delay + merge_delay);
    }
}

void
LSQUnit::finishLoadResult(LSQRequest *request, PacketPtr forwarded)
{
    if (!forwarded && lsq->usesSplitLoadResources())
        lsq->releaseSplitLoadResource(request);
    const auto inst = request->instruction();
    if (!request->consumerLive()) {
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
        [this]() { return outstandingAddressReads(); });
    stats.ntWcSlotsLive.functor([this]() { return ntSlots(); });
    stats.ntInFlightLive.functor([this]() { return ntInFlight; });

    DPRINTF(LSQUnit, "Creating LSQUnit%i object.\n",lsqID);

    const auto &lsq_params = params.lsq->params();
    addressBankCredits = lsq_params.addressBankCredits;
    storeAddressVisibilityCycles = lsq_params.storeAddressVisibilityCycles;
    storeAliasCompareCycles = lsq_params.storeAliasCompareCycles;
    fatal_if(!addressBankCredits,
             "Store-address reads require positive per-bank capacity");
    committedStoreLineCapacity = lsq_params.committedStoreLineCapacity;
    splitStorePageLatency = lsq_params.splitStorePageLatency;
    ntMaxResidence = lsq_params.ntMaxResidence;
    fatal_if(!lsq_params.ntCombineSlots || (lsq_params.ntCombineSlots & 1),
             "ntCombineSlots must divide evenly between two WC banks");
    ntBankSlots = lsq_params.ntCombineSlots / 2;
    ntOutstandingLimit = lsq_params.ntOutstandingLimit;
    ntReturnCycles = lsq_params.ntReturnCycles;
    fatal_if(!ntMaxResidence || !ntOutstandingLimit,
             "NT residence and in-flight capacity must be positive");
    // The checker validates original SQ requests, so it cannot use
    // line writes synthesized by the committed store buffer.
    fatal_if(params.checker && committedStoreLineCapacity,
             "Independent committed store credits require the TSO buffer");
    storePrepareLookahead = lsq_params.storePrepareLookahead;
    storePrepareLineLimit = lsq_params.storePrepareLineLimit;
    storePrepareSetLimit = lsq_params.storePrepareSetLimit;
    fatal_if(storePrepareSetLimit && cpu->cacheLineSize() != 64,
             "The per-set store data limit assumes 64-byte lines");
    prepareWhileReadPending = lsq_params.prepareWhileReadPending;
    storePrepareCycles = lsq_params.storePrepareCycles;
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
    dependence.fill(0);
    claimedLoads = claimedStores = 0;
    prepareSince = 0;
    firstUnreadyLoad = loadQueue.head();
    firstUnauthorizedStore = storeQueue.head();
    while (!capacityReadLines.empty())
        releaseCapacityRead(capacityReadLines.begin()->first);
    panic_if(!committedStoreBuffer.empty(),
             "Cannot reset a nonempty committed store buffer");
    assert(committedStores == 0 && bufferedStoreCredits == 0);
    assert(readyStoreLines == 0);
    assert(!ntInFlight && !ntSlots());
    assert(nextNtSeal == MaxTick);
    ntDrain = std::make_shared<StreamingDrain>();
    storesToWB = 0;
    tsoStoresInFlight = 0;
    tsoInFlightSameLineEligible = false;
    selectiveBlockedLoads.clear();
    deferredAddressReads.clear();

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
      ADD_STAT(forwLoads, statistics::units::Count::get(),
               "Number of loads that had data forwarded from stores"),
      ADD_STAT(halfWidthLoads, statistics::units::Count::get(),
               "Accepted half-width load merges"),
      ADD_STAT(partialResponses, statistics::units::Count::get(),
               "Cache returns for selected half-width reads"),
      ADD_STAT(partialResponseCycles, statistics::units::Cycle::get(),
               "Half-width selection to cache return, including retries"),
      ADD_STAT(dualHalfForwards, statistics::units::Count::get(),
               "Loads fully supplied by older high and newer low halves"),
      ADD_STAT(sameStartMixedStoreProducers, statistics::units::Count::get(),
               "Same-start forwarding attempts with both SQ and committed-buffer producers"),
      ADD_STAT(sameStartMixedStoreRejected, statistics::units::Count::get(),
               "Mixed SQ and committed-buffer forwarding attempts rejected by the multi-store policy"),
      ADD_STAT(samePageSplitCandidates, statistics::units::Count::get(),
               "Validated complete same-start split-line SQ forwarding attempts"),
      ADD_STAT(samePageSplitForwarded, statistics::units::Count::get(),
               "Validated complete same-start split-line SQ forwards"),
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
               "LQ line watches for private replacements or early reads"),
      ADD_STAT(capacityReadWrites, statistics::units::Count::get(),
               "Remote writes to lines with live read watches"),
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
      ADD_STAT(retainedStoreAddressWaitCycles, statistics::units::Cycle::get(),
               "Sum of elapsed cycles of retained address waits at wakeup"),
      ADD_STAT(addressWaitNearCallCycles, statistics::units::Cycle::get(),
               "Retained address wait cycles resolved by a near call"),
      ADD_STAT(addressWaitSeparateCycles, statistics::units::Cycle::get(),
               "Retained waits for separate store address actions, excl. calls"),
      ADD_STAT(addressWaitDisjointCycles, statistics::units::Cycle::get(),
               "Retained address wait cycles resolved to disjoint bytes"),
      ADD_STAT(storeAddressReplays, statistics::units::Count::get(),
               "Loads queued for reissue after an older store address wait"),
      ADD_STAT(storesBypassedDuringTranslation, statistics::units::Count::get(),
               "Store misses admitting a disjoint load before WB confirmation"),
      ADD_STAT(storeTranslationViolations, statistics::units::Count::get(),
               "Store translations requiring a bypassed load to recover"),
      ADD_STAT(predictedIndependent, statistics::units::Count::get(),
               "Loads predicted independent of unresolved stores"),
      ADD_STAT(predictedDependent, statistics::units::Count::get(),
               "Loads predicted to wait for unresolved stores"),
      ADD_STAT(storeBypassReplays, statistics::units::Count::get(),
               "Unpublished speculative reads replayed locally on alias"),
      ADD_STAT(loadBankConflicts, statistics::units::Count::get(),
               "Load packet attempts delayed by the same-bank limit"),
      ADD_STAT(storeBufferOffloaded, statistics::units::Count::get(),
               "Retired stores transferred to the committed store buffer"),
      ADD_STAT(storeBufferSplitStores, statistics::units::Count::get(),
               "Same-page stores transferred as two ordered line writes"),
      ADD_STAT(splitPageStoreServices, statistics::units::Count::get(),
               "Cross-page WB stores starting direct publication service"),
      ADD_STAT(storeBufferMerged, statistics::units::Count::get(),
               "Retired stores merged into an unsent line entry"),
      ADD_STAT(storeBufferSent, statistics::units::Count::get(),
               "Masked line writes sent by the committed store buffer"),
      ADD_STAT(storeBufferLogicalSent, statistics::units::Count::get(),
               "Logical committed stores represented by accepted line requests"),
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
               "Cache-only read attempts, including resource retries"),
      ADD_STAT(lockedReadValues, statistics::units::Count::get(),
               "Early ordinary loads admitted with a line write watch"),
      ADD_STAT(lockedReadMissingCoverage, statistics::units::Count::get(),
               "Early read checks without a complete physical byte mask"),
      ADD_STAT(lockedReadPendingStore, statistics::units::Count::get(),
               "Early reads denied for an unresolved ordinary store"),
      ADD_STAT(lockedReadAddressWaits, statistics::units::Count::get(),
               "Watched read subscriptions to older store address resolution"),
      ADD_STAT(lockedReadPendingRmw, statistics::units::Count::get(),
               "Early reads denied for incomplete locked store coverage"),
      ADD_STAT(lockedReadOverlap, statistics::units::Count::get(),
               "Early reads denied for SQ bytes or a buffered line"),
      ADD_STAT(lockedReadInvalidations, statistics::units::Count::get(),
               "Watched loads invalidated by a local or remote write"),
      ADD_STAT(lockedReadLocalInvalidations, statistics::units::Count::get(),
               "Watched loads invalidated by a write from the same thread"),
      ADD_STAT(lockedReadRemoteAfterValue, statistics::units::Count::get(),
               "First invalidations by other contexts after load completion"),
      ADD_STAT(lockedReadDisjointWrites, statistics::units::Count::get(),
               "Same-thread writes proven disjoint from a watched load"),
      ADD_STAT(lockedReadAliasDeferrals, statistics::units::Count::get(),
               "Watched read admissions deferred for a known older RMW range"),
      ADD_STAT(lockedReadReplays, statistics::units::Count::get(),
               "Ordinary loads parked for reissue behind a locked barrier"),
      ADD_STAT(lockedReadAttempts, statistics::units::Count::get(),
               "Cache-only read attempts behind internal locked barriers"),
      ADD_STAT(lockedReadConflicts, statistics::units::Count::get(),
               "Cache-only reads skipped on a line held by a locked RMW"),
      ADD_STAT(lockedReadAccepted, statistics::units::Count::get(),
               "Accepted cache-only reads behind internal locked barriers"),
      ADD_STAT(addressReadLocalRejects, statistics::units::Count::get(),
               "Cache-only reads skipped for credit, port, bank or backpressure"),
      ADD_STAT(addressReadCreditRejects, statistics::units::Count::get(),
               "Cache-only read attempts rejected for lack of an outstanding-read credit"),
      ADD_STAT(addressReadCacheRejects, statistics::units::Count::get(),
               "Cache-only reads rejected at the memory port"),
      ADD_STAT(addressReadAccepted, statistics::units::Count::get(),
               "Accepted cache-only reads during ordering waits"),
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
    assert(demandLoads.empty());
    for (int i = 0; i < loadQueue.capacity(); ++i)
        assert(!loadQueue[i].valid());

    assert(storesToWB == 0);
    assert(tsoStoresInFlight == 0);
    assert(committedStoreBuffer.empty());
    assert(committedStores == 0 && bufferedStoreCredits == 0);
    assert(readyStoreLines == 0);
    assert(!ntInFlight && !ntSlots());
    assert(nextNtSeal == MaxTick);
    assert(selectiveBlockedLoads.empty());
    assert(deferredAddressReads.empty());
    assert(addressReadLines.empty());
    assert(capacityReadLines.empty());
    assert(capacityReadLineCounts.empty());
}

void
LSQUnit::takeOverFrom()
{
    resetState();
}

SQIterator
LSQUnit::storeBoundary(const DynInstPtr &load)
{
    return storeQueue.getIterator(loadQueue[load->lqIdx].olderStoresEnd);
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
    ++claimedLoads;

    loadQueue.back().olderStoresEnd = storeQueue.end().idx();

    assert(!loadQueue.back().valid());
    loadQueue.back().set(load_inst);
    load_inst->lqIdx = loadQueue.tail();
    assert(load_inst->lqIdx > 0);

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
    prepareSince = 0;
    // Make sure it is not full before inserting an instruction.
    assert(!storeQueue.full());
    assert(storeQueue.size() < storeQueue.capacity());
    ++stats.addedLoadsAndStores;

    DPRINTF(LSQUnit, "Inserting store PC %s, idx:%i [sn:%lli]\n",
            store_inst->pcState(), storeQueue.tail(), store_inst->seqNum);
    storeQueue.advance_tail();
    ++claimedStores;

    store_inst->sqIdx = storeQueue.tail();

    store_inst->lqIdx = loadQueue.tail() + 1;
    assert(store_inst->lqIdx > 0);

    storeQueue.back().bindStore(store_inst);

    stats.sqAvgOccupancy = queueOccupancy(storeQueue);
}

void
LSQUnit::insertStoreData(const DynInstPtr &inst)
{
    // Allocation is in program order. A split store has exactly one SQ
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
}

Fault
LSQUnit::writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size)
{
    auto &entry = storeQueue[inst->sqIdx];
    panic_if(!entry.valid() || entry.dataInstruction() != inst ||
             !entry.instruction()->isStoreAddress(),
             "Store data writes a stale SQ entry");
    panic_if(entry.addressReady() && entry.size() != size,
             "Store address and data sizes disagree");
    entry.setData(data, size);
    if (!entry.dataReady() && !entry.addressReady())
        ++stats.splitStoreDataFirst;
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

std::pair<unsigned, unsigned>
LSQUnit::takeReturns()
{
    const unsigned loads = loadQueue.size();
    const unsigned stores = usedStoreAdmissionEntries();
    assert(loads <= claimedLoads && stores <= claimedStores);
    const auto freed = std::pair{claimedLoads - loads, claimedStores - stores};
    claimedLoads = loads;
    claimedStores = stores;
    return freed;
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
    return storeQueue.size() + bufferedStoreCredits;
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

LSQUnit::StoreOccupancy
LSQUnit::storeOccupancy() const
{
    // A reply can retire a committed line before it wakes the CPU. Use
    // the counts at the start of the wait for all intervening edges.
    const auto used = usedStoreAdmissionEntries();
    assert(used <= storeQueue.capacity());
    const auto lines = committedStoreBuffer.size();
    return {storeQueue.size(), committedStores, lines,
            used == storeQueue.capacity(),
            committedStoreLineCapacity && lines == committedStoreLineCapacity &&
                !committedStoreBuffer.front().streaming};
}

void
LSQUnit::accountStores(const StoreOccupancy &s, uint64_t cycles)
{
    stats.storeBufferEntryCycles += s.committed * cycles;
    stats.storeAdmissionLogicalEntryCycles += (s.queued + s.committed) * cycles;
    stats.storeBufferLineEntryCycles += s.lines * cycles;
    stats.sharedStoreEntryCycles += (s.queued + s.lines) * cycles;
    if (s.sharedFull)
        stats.sharedStoreFullCycles += cycles;
    if (s.linesFull)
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
LSQUnit::retryPrepareAfterRead(LSQRequest *request)
{
    // A match defers only a hint. Reconsider the actual SQ on the next
    // store service, including any intervening squash or retranslation.
    if (request && std::exchange(request->blocksStorePrepare, false))
        prepareSince = 0;
}

void
LSQUnit::forgetDemandLoad(LSQRequest *request)
{
    if (!request->demandPosition)
        return;

    retryPrepareAfterRead(request);
    const auto i = *request->demandPosition;
    assert(i < demandLoads.size() && demandLoads[i] == request);
    demandLoads[i] = demandLoads.back();
    demandLoads[i]->demandPosition = i;
    demandLoads.pop_back();
    request->demandPosition.reset();
}

unsigned
LSQUnit::demandLoadStages() const
{
    unsigned stages = 0;
    for (const auto *request : demandLoads) {
        const auto &inst = request->_inst;
        assert(!request->isReleased());
        if (inst->isSquashed() || inst->isExecuted() ||
            inst->fault != NoFault || inst->memoryRequest() != request)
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
LSQUnit::hasDemandLoadOperandWait()
{
    // A source version can become ready only once. Skip a contiguous
    // prefix of ready operands, never a transient exclusion such as a
    // store wait or a replay. New instructions still enter in order.
    firstUnreadyLoad = std::max(firstUnreadyLoad, loadQueue.head());
    for (size_t i = firstUnreadyLoad; i <= loadQueue.tail(); ++i) {
        const auto &entry = loadQueue[i];
        if (!entry.valid())
            continue;
        const auto &inst = entry.instruction();
        size_t source = 0;
        while (source < inst->numSrcs() && inst->readySrcIdx(source))
            ++source;
        if (source == inst->numSrcs()) {
            if (i == firstUnreadyLoad)
                ++firstUnreadyLoad;
            continue;
        }
        if (!entry.storeWait && !inst->isIssued() && !inst->isExecuted() &&
            !inst->isSquashed() && !inst->isDataPrefetch() &&
            !inst->isNonSpeculative() && !inst->isAtomic() &&
            !inst->translationStarted() && inst->fault == NoFault &&
            !inst->memoryRequest())
            return true;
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
        && ld_inst->accessFlags() & Request::LLSC) {
        ExecutionContext context(*ld_inst);
        ld_inst->tcBase()->getIsaPtr()->handleLockedSnoopHit(&context);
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
            // A real write can be reported after its coherence snoop
            // has already replaced a completed load's result with ReExec.
            if (iter->lockedReadLine == invalidate_addr &&
                ld_inst->isExecuted() && !ld_inst->getFault()) {
                iter->lockedReadValueSnooped = true;
            }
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
    const bool local = writer->hasContextId() &&
        writer->contextId() == cpu->tcBase(lsqID)->contextId();
    // Include the head load and writes from this thread. A load could
    // be the first in the LQ while an older locked store still drains.
    // Keep the marker separate from faults produced by the normal load.
    for (auto &entry : loadQueue) {
        if (entry.lockedReadLine == line &&
            !entry.instruction()->isCommitted() &&
            !entry.instruction()->lockedReadInvalid) {
            if (local) {
                if (entry.physicalReady && cpu->cacheLineSize() == 64 &&
                    writer->hasPaddr() && writer->hasSize() &&
                    PhysicalLineCoverage::disjointWrite(
                        entry.physicalLines, line, writer->getPaddr(),
                        writer->getSize(), writer->getByteEnable())) {
                    ++stats.lockedReadDisjointWrites;
                    continue;
                }
                ++stats.lockedReadLocalInvalidations;
            } else if (writer->hasContextId() &&
                       entry.instruction()->isExecuted() &&
                       !entry.instruction()->isSquashed() &&
                       (!entry.instruction()->getFault() ||
                        entry.lockedReadValueSnooped)) {
                // Registration can precede both SQ resolution and data.
                ++stats.lockedReadRemoteAfterValue;
            }
            entry.instruction()->lockedReadInvalid = true;
            ++stats.lockedReadInvalidations;
        }
    }
    // Own-thread buffered stores retain their LSQ byte-provenance checks.
    if (local)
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
    if (!inst->isLoad() || !inst->memoryRequest())
        return;
    auto &entry = loadQueue[inst->lqIdx];
    if (entry.observing)
        entry.physicalReady = inst->memoryRequest()->physicalLineMasks(
            entry.physicalLines);
}

void
LSQUnit::translationComplete(const DynInstPtr &inst)
{
    if (inst->isStore() || inst->isAtomic())
        prepareSince = 0;
    else if (inst->isLoad())
        retryPrepareAfterRead(inst->memoryRequest());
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
    if (!store->memoryRequest() || store->memoryRequest()->hasStaleTranslation())
        return NoFault;
    std::optional<bool> ordinary;
    const auto &store_lines = producer.physicalLines;

    for (; load_it != loadQueue.end(); ++load_it) {
        const auto &load = load_it->instruction();
        const auto check = load_it->storeChecks.lookup(store->seqNum);
        // Both offset proofs and speculative reads rely on an ordinary
        // memory type. Recover when the actual mapping contradicts it.
        if (check.bypassed && !ordinary.has_value()) {
            ordinary = producer.physicalReady &&
                producer.access() == SQEntry::Access::Plain &&
                ordinaryUserWriteBack(store->memoryRequest());
        }
        if (check.bypassed && !*ordinary) {
            ++stats.storeTranslationViolations;
            if (!memDepViolator || load->seqNum < memDepViolator->seqNum) {
                memDepViolator = load;
                ++stats.memOrderViolation;
            }
            return std::make_shared<GenericISA::M5PanicFault>(
                "Recheck loads after store translation [sn:%llu]\n",
                store->seqNum);
        }
        if (!producer.physicalReady)
            continue;
        if (!load->effAddrValid() || load->strictlyOrdered() ||
            !load_it->physicalReady)
            continue;

        const auto &source = load_it->forwardingSource;
        const bool tracked = check.predicted;
        const auto &partial = load_it->partial;
        if (!partial && source && *source > store->seqNum)
            continue;
        if (!PhysicalLineCoverage::intersects(load_it->physicalLines,
                                              store_lines))
            continue;
        auto *request = load_it->request();
        if (request && (request->hasStaleTranslation() ||
            request->mainReq()->isSecure() !=
                store->memoryRequest()->mainReq()->isSecure()))
            continue;

        // A forwarded byte depends on this store only if a younger
        // producer did not replace it. Equal sources are already correct.
        bool consumesStore = source && *source == store->seqNum;
        if (partial) {
            const auto &bytes = *partial;
            assert(source);
            bool shadowed = true;
            consumesStore = false;
            for (unsigned byte = 0; byte < bytes.mask.size(); ++byte) {
                const Addr addr = bytes.physicalStart + byte;
                const auto seq = bytes.highSource &&
                    byte >= bytes.mask.size() / 2 ? bytes.highSource : *source;
                if (!PhysicalLineCoverage::containsByte(store_lines, addr))
                    continue;
                if (bytes.mask[byte] && seq == store->seqNum)
                    consumesStore = true;
                if (!bytes.mask[byte] || seq < store->seqNum) {
                    shadowed = false;
                    break;
                }
            }
            if (shadowed) {
                if (tracked && consumesStore)
                    load_it->observedDependence = true;
                continue;
            }
        } else if (consumesStore) {
            if (tracked)
                load_it->observedDependence = true;
            continue;
        }
        if (tracked)
            load_it->observedDependence = true;

        // A parked load trains the dependence predictor, but has not
        // consumed stale data and needs no recovery.
        const bool forwarded = source.has_value();
        const bool executed = load->isExecuted();
        const bool returned = request && request->hasReturnedData();
        const auto outstanding = request ? request->outstandingPackets() : 0;
        const bool offered = request && request->queuedForRead;
        if (!executed && !forwarded && !outstanding && !returned && !offered)
            continue;

        if (check.bypassed && tracked &&
            load_it->predictedIndependent.value_or(false)) {
            trainDependence(*load_it);
            if (!executed && request && !load_it->storeWait &&
                !load->wereResultsWoken()) {
                // The reply has no architectural consumer yet. Revoke only
                // this attempt, including any queued completion or port retry.
                load_it->forwardingSource.reset();
                load_it->partial.reset();
                load_it->physicalReady = false;
                discardForReplay(request);
                ++stats.storeBypassReplays;
                panic_if(!iewStage->replayOneMemInst(load),
                         "Missing speculative replay for load %llu",
                         load->seqNum);
                continue;
            }
        }

        // Retain the oldest violation so IEW restarts at the correct load.
        if (memDepViolator && load->seqNum > memDepViolator->seqNum)
            break;

        DPRINTF(MemoryOrdering,
            "store-sn=%llu store-pc=%s store-va=%#llx store-size=%u "
            "load-sn=%llu load-pc=%s load-va=%#llx load-size=%u "
            "executed=%u outstanding=%u returned=%u "
            "full-forward=%u full-source=%llu partial-forward=%u\n",
            store->seqNum, store->pcState(), store->virtualAddress(), store->accessBytes(),
            load->seqNum, load->pcState(), load->virtualAddress(), load->accessBytes(),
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
            store->seqNum, load->seqNum, load->virtualAddress());
    }
    return NoFault;
}

Fault
LSQUnit::executeLoad(const DynInstPtr &inst)
{
    assert(!inst->isSquashed());
    if (inst->isExecuted())
        return NoFault;

    // Only an actual IQ and address service grant consumes the replay.
    // A load retaining its request retries read() directly.
    if (inst->lqIdx >= 0 && !inst->translationStarted()) {
        auto &entry = loadQueue[inst->lqIdx];
        if (entry.storeWait) {
            entry.storeWait->service.granted();
            if (entry.storeWait->reason == WaitFor::Publication)
                ++cpu->loadBlockedStats.publicationReissues;
            entry.storeWait.reset();
        }
        entry.beginLoadIssue();
    }

    Fault fault = inst->initiateAcc();
    if (inst->lqIdx >= 0 && loadQueue[inst->lqIdx].storeWait)
        return NoFault;
    if (!fault && !inst->readMemAccPredicate()) {
        assert(inst->readPredicate());
        inst->setExecuted();
        inst->completeAcc(nullptr);
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
        // No response will arrive for this masked access. Detach after
        // completeAcc has consumed the request.
        if (inst->lqIdx >= 0) {
            auto &entry = loadQueue[inst->lqIdx];
            if (auto *request = entry.request()) {
                entry.setRequest(nullptr);
                request->discard();
                inst->clearRequest();
            }
        }
        return NoFault;
    }
    if (!fault && inst->isTranslationDelayed())
        return NoFault;

    // A successful translation prefix may still depend on an older store.
    // Only its final data response (or its real replay) may expose a fault.
    if (fault && inst->translationCompleted() && inst->memoryRequest() &&
        inst->memoryRequest()->isPartialFault() &&
        !inst->memoryRequest()->isComplete())
        return NoFault;

    if (fault || !inst->readPredicate()) {
        if (!inst->readPredicate())
            inst->forwardOldRegs();
        DPRINTF(LSQUnit, "Load [sn:%lli] not executed from %s\n",
                inst->seqNum, fault != NoFault ? "fault" : "predication");
        // A strictly ordered load must still reach the head of commit.
        if (!(inst->hasRequest() && inst->strictlyOrdered()) ||
            inst->isAtCommit())
            inst->setExecuted();
        iewStage->instToCommit(inst);
        iewStage->activityThisCycle();
    }
    return fault;
}

void
LSQUnit::markCodeWrites(const DynInstPtr &store, LSQRequest *request)
{
    // Younger code may have been decoded before this address was known.
    // Preserve the remaining members of the store's own retirement group.
    for (const auto &part : request->fragments()) {
        if (!part || !part->hasPaddr() || !part->getSize())
            continue;
        const Addr first = part->getPaddr() & cacheBlockMask;
        const Addr last = (part->getPaddr() + part->getSize() - 1) &
                          cacheBlockMask;
        for (Addr block = first;; block += cacheLineSize()) {
            cpu->noteCodeWrite(store->threadNumber, store->retirementEnd(),
                               block);
            if (block == last)
                break;
        }
    }
}

Fault
LSQUnit::executeStore(const DynInstPtr &store)
{
    assert(!storeQueue.empty() && !store->isSquashed());
    const auto store_idx = store->sqIdx;
    auto loadIt = loadQueue.getIterator(store->lqIdx);
    prepareSince = 0;
    Fault fault = store->initiateAcc();
    if (!fault && store->isTranslationDelayed()) {
        storeQueue[store_idx].delayedTranslation = true;
        wakeSelectiveBlockedLoads(store->seqNum, WaitFor::Address,
                                  store, true);
        return NoFault;
    }
    if (!store->readPredicate()) {
        store->forwardOldRegs();
        return fault;
    }

    auto &entry = storeQueue[store_idx];
    if (!entry.size()) {
        // A masked store has no address to resolve. Release waiters
        // without publishing a store or checking aliases.
        if (!fault && !store->readMemAccPredicate())
            wakeSelectiveBlockedLoads(store->seqNum, WaitFor::Address);
        if (store->isAtomic()) {
            if (!(store->hasRequest() && store->strictlyOrdered()) ||
                store->isAtCommit())
                store->setExecuted();
            iewStage->instToCommit(store);
            iewStage->activityThisCycle();
        }
        return fault;
    }

    assert(!fault);
    if (auto *request = entry.request())
        markCodeWrites(store, request);
    if (store->isStoreConditional() || store->isAtomic()) {
        entry.publication.permit();
        ++storesToWB;
    }
    wakeSelectiveBlockedLoads(store->seqNum, WaitFor::Address, store);
    fault = checkStoreViolations(loadIt, store);

    // Younger accesses can already use the address and data. Delay
    // only the final notification to Commit.
    const auto slot = storeQueue.getIterator(store_idx);
    if (storeCompletionCycles && !fault && isOrdinaryStore(slot) &&
        !slot->streaming()) {
        store->completionNotBefore = std::max(
            store->completionNotBefore, cpu->clockEdge(storeCompletionCycles));
    }
    return fault;
}

bool
LSQUnit::hasPendingCodeWrite(Addr physical_block)
{
    const Addr block = physical_block & cacheBlockMask;
    for (auto &entry : storeQueue) {
        if (!entry.valid() || entry.publication.completed() ||
            !entry.hasRequest())
            continue;
        // A translated plain store occupies one line. Keep inspecting
        // fragments for split or still translating stores.
        if (entry.physicalReady && entry.access() == SQEntry::Access::Plain) {
            if ((entry.physicalAddress & cacheBlockMask) == block)
                return true;
            continue;
        }
        for (const auto &request : entry.request()->fragments()) {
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

uint8_t &
LSQUnit::dependenceState(const DynInstPtr &load)
{
    return dependence[load->pcState().instAddr() & (dependence.size() - 1)];
}

void
LSQUnit::trainDependence(LQEntry &entry)
{
    if (!entry.predictedIndependent.has_value() || entry.trained)
        return;
    auto &state = dependenceState(entry.instruction());
    if (entry.observedDependence)
        state = std::min<unsigned>(15, state +
            (*entry.predictedIndependent ? 15 : 14));
    else if (!*entry.predictedIndependent && state)
        --state;
    entry.trained = true;
}

void
LSQUnit::commitLoad()
{
    assert(loadQueue.front().valid());

    DynInstPtr inst = loadQueue.front().instruction();
    if (!inst->isSquashed() && inst->getFault() == NoFault)
        trainDependence(loadQueue.front());
    releaseCapacityRead(inst->seqNum);
    if (!inst->isSquashed() && (inst->accessFlags() & Request::REP_BULK)) {
        ++stats.repReadBatches;
        stats.repReadBytes += inst->accessBytes();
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

    // Retirement grants permission in order, independently of the send
    // cursor. An authorized prefix cannot be revoked by a squash.
    firstUnauthorizedStore = std::max(firstUnauthorizedStore, storeWBIt.idx());
    for (; firstUnauthorizedStore <= storeQueue.tail(); ++firstUnauthorizedStore) {
        auto &x = storeQueue[firstUnauthorizedStore];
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
            if (x.refill)
                x.refill->authorize(curTick());
            prepareSince = 0;

            if (x.instruction()->accessFlags() & Request::REP_BULK) {
                ++stats.repWriteBatches;
                stats.repWriteBytes += x.size();
            }

            ++storesToWB;
        }
    }
}

void
SQEntry::recordWrite(LSQRequest *request, unsigned bytes)
{
    setRequest(request);
    size() = bytes;
    physicalReady = request->physicalLineMasks(physicalLines);
    const auto &req = request->mainReq();
    if (req->isLLSC() || req->isRelease() || req->isLocalAccess() ||
        req->isUncacheable() || req->isStrictlyOrdered() ||
        req->isCacheMaintenance()) {
        _access = Access::Ordered;
    } else if (request->isSplit()) {
        _access = Access::Split;
    } else if (req->hasNoAddr() || req->isAtomic() || req->isReadModifyWrite() ||
               req->isSwap() || req->isMemMgmt() || req->isMasked() ||
               (req->getFlags() & Request::STORE_NO_DATA)) {
        // Even without a DynInst atomic flag, locked x86 writes require
        // Ruby's paired read/write protocol and the original request.
        _access = Access::Restricted;
    } else {
        _access = Access::Plain;
    }
}

bool
LSQUnit::isOrdinaryStore(StoreQueue::iterator entry)
{
    if (!entry.dereferenceable() || !entry->valid() ||
        !entry->size() || !entry->hasRequest() || entry->isAllZeros() ||
        entry->operation() != SQEntry::Operation::Ordinary ||
        entry->access() != SQEntry::Access::Plain)
        return false;
    const auto &req = entry->request()->mainReq();
    return req->hasPaddr() && req->hasVaddr();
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
    if (allowBuffered && (!fence || !ntDrain->waiting(curTick())) &&
        !cpu->checker &&
        (committedStoreBuffer.empty() || !committedStoreBuffer.front().streaming) &&
        storeWBIt == storeQueue.begin()) {
        int pending = storesToWB;
        for (auto it = storeWBIt; pending && it != storeQueue.end(); ++it) {
            if (!canTransferStore(it) || it->streaming())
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

    // A posting reply can precede the memory acknowledgement. All older
    // groups have left the LSQ at this point, including partial lines.
    if (fence && ntDrain->waiting(curTick())) {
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
                  !cursor->streaming() ||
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
LSQUnit::ordinarySplitStore(StoreQueue::iterator entry)
{
    // The split parent has a placeholder physical address. Only accept two
    // fully translated, unmasked fragments of one ordinary user WB store.
    if (!entry.dereferenceable() || !entry->valid() || !entry->hasRequest() ||
        entry->operation() != SQEntry::Operation::Ordinary ||
        entry->access() != SQEntry::Access::Split || entry->streaming() ||
        !entry->publication.authorized() || !entry->publication.eligible() ||
        !entry->physicalReady || entry->physicalLines.size() != 2 ||
        entry->isAllZeros() || entry->instruction()->fault != NoFault)
        return false;

    auto *request = entry->request();
    const auto &main = request->mainReq();
    const auto parts = request->fragments();
    if (parts.size() != 2 || !request->isTranslationComplete() ||
        !request->isMemAccessRequired() || request->hasStaleTranslation() ||
        request->isAnyOutstandingRequest() || main->isMasked() ||
        main->isLockedRMW() || (main->getFlags() & Request::REP_BULK) ||
        !ordinaryUserWriteBack(request))
        return false;

    return parts.front()->getSize() + parts.back()->getSize() == entry->size();
}

bool
LSQUnit::canBufferSplitStore(StoreQueue::iterator entry)
{
    if (committedStoreLineCapacity < 2 || !ordinarySplitStore(entry))
        return false;

    const auto parts = entry->request()->fragments();
    const auto &low = parts.front();
    const auto &high = parts.back();
    return (low->getVaddr() >> X86ISA::PageShift) ==
               (high->getVaddr() >> X86ISA::PageShift) &&
        low->getPaddr() + low->getSize() == high->getPaddr();
}

bool
LSQUnit::waitForPageStore(StoreQueue::iterator entry)
{
    if (entry->pageRelease)
        return curTick() < entry->pageRelease;
    if (!ordinarySplitStore(entry))
        return false;
    const auto parts = entry->request()->fragments();
    if ((parts.front()->getVaddr() >> X86ISA::PageShift) ==
        (parts.back()->getVaddr() >> X86ISA::PageShift))
        return false;

    // The direct cursor cannot pass this store. Retain the deadline on
    // its SQ entry, including across port contention and packet retries.
    entry->pageRelease = cpu->clockEdge(splitStorePageLatency);
    ++stats.splitPageStoreServices;
    cpu->refreshPipelineWake();
    return true;
}

void
LSQUnit::appendStoreFragment(StoreQueue::iterator entry, const RequestPtr &req,
                             unsigned data_offset, bool streaming,
                             CommittedStoreEntry *target)
{
    const unsigned line_size = cpu->cacheLineSize();
    const Addr line = req->getPaddr() & cacheBlockMask;
    const unsigned offset = req->getPaddr() - line;
    const unsigned size = req->getSize();
    const auto sequence = entry->instruction()->seqNum;
    panic_if(offset + size > line_size || !req->hasContextId() ||
             data_offset + size > entry->dataBytes(),
             "Invalid committed store buffer request");

    if (target) {
        if (streaming)
            ++stats.ntMerged;
        ++stats.storeBufferMerged;
    } else {
        committedStoreBuffer.push_back({
            line, req->contextId(), req->requestorId(),
            req->getFlags(), req->hasPC() ? req->getPC() : 0,
            sequence, std::vector<uint8_t>(line_size, 0),
            std::vector<bool>(line_size, false)});
        target = &committedStoreBuffer.back();
        target->streaming = streaming;
        target->split = entry->request()->isSplit();
        if (!target->split && !streaming)
            target->refill = observeRefill(*entry);
        if (streaming) {
            target->phaseStart = curTick();
            stats.accountNt();
            ntBanks[ntBank(line)].allocate(ntBankSlots);
            ++stats.ntOpened;
            target->progress.openLine();
            nextNtSeal = std::min(nextNtSeal,
                curTick() + cpu->cyclesToTicks(ntMaxResidence));
        } else {
            target->progress.ordinary();
            ++readyStoreLines;
        }
    }

    if (entry->refill)
        entry->refill->publish(curTick());
    // Only the last fragment carries the logical SQ credit. Both fragments
    // retain the producer age, byte mask and translation-sync ownership.
    if (!target->split || data_offset)
        ++target->logicalStores;
    target->staleTranslation |= entry->request()->hasStaleTranslation();
    target->sources.record(line_size, offset, size, sequence);
    for (unsigned byte = 0; byte < size; ++byte) {
        target->data[offset + byte] = entry->data()[data_offset + byte];
        if (!target->mask[offset + byte]) {
            target->mask[offset + byte] = true;
            ++target->enabledBytes;
        }
    }
    if (streaming && target->fullLine())
        sealNtLine(*target, stats.ntSealFull);
}

bool
LSQUnit::offloadCommittedStores()
{
    unsigned remaining = StoreTransferWidth;
    while (remaining && storesToWB > 0 && storeWBIt == storeQueue.begin()) {
        if (!canTransferStore(storeWBIt) && !canBufferSplitStore(storeWBIt))
            break;
        auto *request = storeWBIt->request();
        const auto &req = request->req();
        const Addr line = req->getPaddr() & cacheBlockMask;
        const bool streaming = storeWBIt->streaming() &&
            cpu->cacheLineSize() == 64 && ordinaryUserWriteBack(request);

        // WB and streaming groups never coexist. Even the last seal
        // cannot fund a class change until the previous class drains.
        if (!committedStoreBuffer.empty() &&
            committedStoreBuffer.back().streaming != streaming) {
            sealAllNt(stats.ntSealSwitch);
            return false;
        }
        const auto parts = request->fragments();
        if (remaining < parts.size())
            break;
        auto *target = request->isSplit() ? nullptr :
            latestStoreGroup(line, streaming);
        // Only the unsent tail may absorb an ordinary store. Once the
        // line is issued its mask, source ages and payload are immutable.
        if (target && !target->canMerge(req)) {
            sealNtLine(*target, stats.ntSealConflict);
            target = nullptr;
        }

        // Reserve both line slots before transferring either half. No
        // fragment can merge with an adjacent store or bypass its sibling.
        if (!target) {
            const bool full = streaming ?
                ntBanks[ntBank(line)].used() == ntBankSlots :
                committedStoreLineCapacity &&
                committedStoreBuffer.size() + parts.size() >
                    committedStoreLineCapacity;
            if (full) {
                ++stats.committedStoreLineFullAttempts;
                if (streaming)
                    relieveNtPressure(remaining);
                break;
            }
        }

        unsigned data_offset = 0;
        for (const auto &part : parts) {
            appendStoreFragment(storeWBIt, part, data_offset, streaming, target);
            data_offset += part->getSize();
        }
        remaining -= parts.size();
        ++committedStores;
        ++bufferedStoreCredits;
        if (request->isSplit())
            ++stats.storeBufferSplitStores;

        // The synthetic packet has its own Ruby transaction identity.
        request->noteNativeTerminal(
            TaoTraceNativeTerminalReason::StoreBufferCombined);
        completeStore(storeWBIt++);
        ++stats.storeBufferOffloaded;
    }
    return true;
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
            inst->memoryRequest() != read || read->hasStaleTranslation())
            continue;
        if (inst->lqIdx < 0) continue;
        const auto &merge = loadQueue[inst->lqIdx].partial;
        if (!merge || !merge->halfWidth) continue;
        const auto &req = read->mainReq();
        if (req->hasPaddr() && (req->getPaddr() & cacheBlockMask) == entry.line &&
            req->isSecure() == entry.flags.isSet(Request::SECURE))
            return true;
    }
    return false;
}

void
LSQUnit::drainCommittedStoreBuffer()
{
    for (auto it = committedStoreBuffer.begin();
         readyStoreLines && it != committedStoreBuffer.end(); ++it) {
        auto &entry = *it;
        if (!entry.progress.maySend())
            continue;
        // If the transfer beat split a run, its next retired fragment
        // can use the same line slot on the following edge. Do not wait
        // for unretired stores or extend a run past two transfer beats.
        if (!entry.streaming && &entry == &committedStoreBuffer.back() &&
            entry.logicalStores <= StoreTransferWidth && storesToWB &&
            storeWBIt == storeQueue.begin() && canTransferStore(storeWBIt) &&
            !storeWBIt->streaming()) {
            const auto &next = storeWBIt->request()->req();
            if ((next->getPaddr() & cacheBlockMask) == entry.line &&
                entry.canMerge(next))
                return;
        }
        // A younger NT group can pass a different line. A WB tail
        // waiting for a read can still merge but must preserve TSO order.
        bool earlier = false;
        for (auto older = committedStoreBuffer.begin(); older != it; ++older) {
            if (older->line == entry.line && (entry.streaming ||
                older->flags.isSet(Request::SECURE) ==
                entry.flags.isSet(Request::SECURE))) {
                earlier = true;
                break;
            }
        }
        if (earlier && entry.streaming)
            continue;
        if (earlier && waitingReadOnLine(entry)) {
            ++stats.ordinarySameLineWaitCycles;
            return;
        }
        if (entry.streaming && ntInFlight >= ntOutstandingLimit) {
            ++stats.ntOutstandingWaitCycles;
            return;
        }
        if (lsq->cacheBlocked()) {
            if (entry.streaming)
                ++stats.ntCacheWaitCycles;
            ++stats.storeDrainCacheBlocked;
            return;
        }
        // A single ordinary group, including a lone half of a split,
        // reserves both 32-byte write units. Its packet and byte enables
        // still describe only the data actually written. Keep NT separate.
        const unsigned service_bytes = entry.streaming ? entry.enabledBytes : 64;
        if (!lsq->cachePortAvailable(false, service_bytes)) {
            if (entry.streaming)
                ++stats.ntPortWaitCycles;
            ++stats.storeDrainPortBlocked;
            return;
        }

        auto req = std::make_shared<Request>(
            entry.line, entry.data.size(), entry.flags, entry.requestor);
        req->setContext(entry.context);
        req->setPC(entry.pc);
        req->setByteEnable(entry.mask);
        if (entry.streaming) {
            req->setExtension(std::make_shared<StreamingStore>(
                ntDrain, cpu->cyclesToTicks(ntReturnCycles)));
        } else {
            auto ordered = std::make_shared<TSOOrderedStore>();
            ordered->logicalStores = entry.logicalStores;
            if (!entry.invalidated && !entry.staleTranslation)
                ordered->lastProducer = entry.sources.youngest();
            req->setExtension(ordered);
            if (entry.refill)
                req->setExtension(entry.refill);
        }
        if (cpu->ferrerCoherenceStats.collect) {
            auto observation = std::make_shared<FerrerCoherenceObservation>();
            const ThreadID tid = lsqID;
            observation->bind([cpu = cpu, tid](unsigned kind, int delta) {
                cpu->ferrerCoherenceStats.change(tid, kind, delta);
            });
            req->setExtension(observation);
        }
        auto *pkt = Packet::createWrite(req);
        auto *data = new uint8_t[entry.data.size()];
        std::memcpy(data, entry.data.data(), entry.data.size());
        pkt->dataDynamic(data);
        pkt->senderState = new LSQ::StoreBufferSenderState(lsqID, entry.firstSeq);
        if (!dcachePort->sendTimingReq(pkt)) {
            delete pkt->popSenderState();
            delete pkt;
            entry.progress.reject();
            if (entry.streaming) {
                ++stats.ntSendRetries;
                ++stats.ntCacheWaitCycles;
            }
            lsq->cacheBlocked(true);
            ++stats.blockedByCache;
            return;
        }

        if (entry.streaming) {
            fatal_if(!req->getExtension<StreamingStore>()->acceptedBySequencer,
                     "Streaming stores require MESIF_Three_Level Ruby");
            stats.accountNt();
            ntBanks[ntBank(entry.line)].admit(entry.fullLine());
            ++ntInFlight;
            ntDrain->admit();
            if (entry.fullLine())
                ++stats.ntFullLines;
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
        assert(bufferedStoreCredits >= entry.logicalStores);
        bufferedStoreCredits -= entry.logicalStores;
        iewStage->updateLSQNextCycle = true;
        --readyStoreLines;
        lsq->cachePortBusy(false, service_bytes);
        ++stats.storeBufferSent;
        stats.storeBufferLogicalSent += entry.logicalStores;
    }
    if (readyStoreLines)
        ++stats.ntSameLineWaitCycles;
}

void
LSQUnit::completeStoreBufferWrite(InstSeqNum first, Addr line)
{
    const auto it = std::find_if(committedStoreBuffer.begin(),
        committedStoreBuffer.end(),
        [first, line](const auto &e) {
            return e.firstSeq == first && e.line == line;
        });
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
    // An ordinary draining line competes with younger SQ entries for
    // private refill capacity. Its reply can promote a permission-only
    // probe even if no SQ address or publication state changed.
    if (!it->streaming && (storePrepareSetLimit || storePrepareLineLimit))
        prepareSince = 0;
    committedStoreBuffer.erase(it);
    if (committedStoreBuffer.empty())
        nextNtSeal = MaxTick;
    // A resumed load rechecks all remaining bytes, including the other
    // line of the same store, before it can leave the LSQ.
    wakeSelectiveBlockedLoads(first, WaitFor::Publication);
    iewStage->updateLSQNextCycle = true;
    cpu->wakeCPU();
    cpu->activityThisCycle();
}

void
LSQUnit::discardForReplay(LSQRequest *request)
{
    const auto &load = request->instruction();
    auto &entry = loadQueue[load->lqIdx];
    entry.storeChecks.cancelAttempt();
    assert(entry.valid() && entry.instruction() == load &&
           entry.request() == request);
    if (entry.lockedReadLine) {
        // An unissued offer may be discarded on a translation flush.
        // Its next translation can identify a different physical line.
        // A port retry keeps the request and never takes this path.
        assert(!request->outstandingPackets() && !request->hasReturnedData());
        releaseCapacityRead(load->seqNum);
        entry.lockedReadLine.reset();
        entry.lockedReadValueSnooped = false;
        entry.physicalReady = false;
    }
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
    // The resumed read scans the SQ again before taking any data.
    entry.storeChecks.cancelAttempt();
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
LSQUnit::probeForwarding(unsigned &available, bool &indirect, Tick delay)
{
    // The LSQ already owns cancellation, release and replay. Do not
    // copy a speculative waiter into a second lifetime or wake its tag.
    for (const auto &[key, load] : selectiveBlockedLoads) {
        if (!available)
            break;
        auto &wait = loadQueue[load->lqIdx].storeWait;
        if (wait->addressProbe) {
            wait->addressProbe = false;
            if (wait->retained == load->memoryRequest() &&
                !wait->retained->isReleased() && wait->service.waiting()) {
                --available;
                lsq->predictLoadData(load, wait->retained->mainReq());
            }
            continue;
        }
        if (wait->reason != WaitFor::Data || !wait->retained ||
            wait->started + delay > curTick() || !wait->service.waiting())
            continue;
        --available;
        iewStage->instQueue.probeConsumers(load, indirect,
            InstructionQueue::BypassSource::StoreForward);
    }
}

bool
LSQUnit::pendingForwarding() const
{
    return std::ranges::any_of(selectiveBlockedLoads, [this](const auto &item) {
        const auto &wait = loadQueue[item.second->lqIdx].storeWait;
        return wait->addressProbe ||
               (wait->reason == WaitFor::Data && wait->retained);
    });
}

void
LSQUnit::wakeSelectiveBlockedLoads(InstSeqNum first, WaitFor reason,
                                   const DynInstPtr &resolved_store,
                                   bool offsets_only)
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
        if ((reason != WaitFor::Publication &&
             entry.storeWait->reason != reason) ||
            (offsets_only &&
             !disjointWhileTranslating(entry.storeWait->retained,
                                       resolved_store))) {
            ++it;
            continue;
        }
        deferredAddressReads.erase(load->seqNum);
        ready.push_back(std::move(it->second));
        it = selectiveBlockedLoads.erase(it);
    }
    // A newly resolved older address reopens the prediction opportunity
    // for younger reads still held by a different store. Coalesce releases
    // until the load port can select that read. Only the exact dependency
    // above may resume its real request.
    if (reason == WaitFor::Address && resolved_store && !offsets_only &&
        iewStage->instQueue.predictsLoadWakeup()) {
        for (; it != selectiveBlockedLoads.end(); ++it) {
            auto &entry = loadQueue[it->second->lqIdx];
            auto &wait = *entry.storeWait;
            if (wait.reason == WaitFor::Address && wait.retained &&
                entry.addressReadAttempted)
                wait.addressProbe = true;
        }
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
    const auto &req = request->mainReq();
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

static bool
ordinaryDataAccess(Request &req)
{
    const unsigned segment = req.getFlags() & X86ISA::SegmentFlagMask;
    return req.hasVaddr() && req.hasSize() && req.getSize() &&
        (segment == X86ISA::segment_idx::Ds ||
         segment == X86ISA::segment_idx::Ss) &&
        !req.isMasked() && !req.isLLSC() && !req.isAtomic() &&
        !req.isReadModifyWrite() && !req.isSwap() && !req.isAcquire() &&
        !req.isRelease() && !req.isCacheMaintenance() && !req.isMemMgmt() &&
        !(req.getFlags() & (Request::NO_ACCESS | Request::STORE_NO_DATA));
}

bool
LSQUnit::ordinaryUserWriteBack(LSQRequest *request)
{
    if (request->fragments().empty())
        return false;
    auto *tc = request->_inst->tcBase();
    const X86ISA::HandyM5Reg mode =
        tc->readMiscRegNoEffect(X86ISA::misc_reg::M5Reg);
    if (mode.mode != X86ISA::LongMode || mode.cpl != 3)
        return false;
    auto *mmu = dynamic_cast<X86ISA::MMU *>(tc->getMMUPtr());
    const auto access =
        request->_inst->isStore() ? BaseMMU::Write : BaseMMU::Read;
    for (const auto &req : request->fragments()) {
        if (!ordinaryDataAccess(*req))
            return false;
        if (!req->translatedWriteBack() &&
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
    auto older = storeBoundary(load);
    while (older != storeWBIt) {
        --older;
        const auto &inst = older->instruction();
        const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(
            inst->macroop.get());
        if (!macro || older->streaming() ||
            macro->isArchitecturalLockedMemory() ||
            macro->isArchitecturalPortIO() ||
            older->operation() != SQEntry::Operation::Ordinary ||
            inst->isNonSpeculative() || inst->strictlyOrdered() ||
            inst->fault != NoFault)
            return false;
        if (older->hasRequest()) {
            auto *write = older->request();
            if (write->fragments().empty() || write->hasStaleTranslation())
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

bool
LSQUnit::addressBankAvailable(Addr address) const
{
    return std::ranges::count_if(addressReadLines, [&](const auto &other) {
        return !((address ^ other.first) & cpu->cacheLineSize());
    }) < addressBankCredits;
}

bool
LSQUnit::tryAddressWaitRead(const RequestPtr &src, ProbeReason reason)
{
    // The caller retains or discards its own request. No response will
    // access that request or wake the original load.
    const bool locked = reason == ProbeReason::Lock;
    const auto line = std::pair{
        src->getPaddr() & cacheBlockMask, src->isSecure()};
    if (!locked && std::ranges::find(addressReadLines, line) !=
                       addressReadLines.end())
        return true;
    ++stats.addressReadAttempts;
    if (!lsq->addressReadCreditAvailable() ||
        (!locked && !addressBankAvailable(line.first))) {
        ++stats.addressReadLocalRejects;
        ++stats.addressReadCreditRejects;
        return false;
    }
    const unsigned bytes = src->getSize();
    const Addr address = src->getPaddr();
    const bool bank = bytes < 64 && !lsq->usesSpeculativeL1Lookup();
    if (lsq->cacheBlocked() || !lsq->cachePortAvailable(true, bytes) ||
        (bank && !lsq->loadBankAvailable(address))) {
        ++stats.addressReadLocalRejects;
        return false;
    }

    // A normal data transaction, with no retired source, result callback
    // or pointer back into the instruction. A later load must obtain the
    // bytes through the usual forwarding or coherent cache path.
    Request::Flags flags;
    if (src->isSecure())
        flags.set(Request::SECURE);
    auto probe = std::make_shared<Request>(
        address, bytes, flags, src->requestorId());
    probe->setExtension(std::make_shared<DetachedLineRead>());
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
        return false;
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
    addressReadLines.push_back(line);
    ++stats.addressReadAccepted;
    return true;
}

void
LSQUnit::offerQualifyingRead(LSQRequest *request)
{
    const auto &inst = request->instruction();
    auto &entry = loadQueue[inst->lqIdx];
    assert(entry.valid() && entry.instruction() == inst);
    if (entry.addressReadAttempted)
        return;
    entry.addressReadAttempted = true;
    if (canReadBeforeStoreAddress(request, entry) &&
        tryAddressWaitRead(request->mainReq(), ProbeReason::Address))
        lsq->predictLoadData(inst, request->mainReq());
}

bool
LSQUnit::deferredReadReady() const
{
    if (deferredAddressReads.empty())
        return false;
    // A response or release of this waiter will revisit the frontier.
    // Do not wake every edge while just its parity group is full.
    const auto &load = deferredAddressReads.begin()->second;
    const auto &entry = loadQueue[load->lqIdx];
    const auto *request = entry.storeWait->retained;
    return !request || request != load->memoryRequest() ||
        request->isReleased() ||
        addressBankAvailable(request->mainReq()->getPaddr());
}

void
LSQUnit::serviceDeferredAddressReads()
{
    while (deferredReadReady() && !lsq->cacheBlocked() &&
           lsq->addressReadCreditAvailable()) {
        auto next = deferredAddressReads.begin();
        const auto &load = next->second;
        const auto &entry = loadQueue[load->lqIdx];
        assert(entry.valid() && entry.instruction() == load && entry.storeWait &&
               entry.storeWait->reason == WaitFor::Address &&
               entry.storeWait->service.waiting());
        auto *request = entry.storeWait->retained;
        if (request && request == load->memoryRequest() && !request->isReleased() &&
            canReadBeforeStoreAddress(request, entry)) {
            const auto &req = request->mainReq();
            // An L1 index observation has a short lifetime. The translated
            // load can still request the line after that observation expires.
            // Recheck ordinary WB access and compete behind real demands.
            if (!lsq->cachePortAvailable(true, req->getSize()) ||
                !tryAddressWaitRead(req, ProbeReason::Address))
                break;
        }
        deferredAddressReads.erase(next);
    }
}

void
LSQUnit::completeAddressWaitRead(const RequestPtr &req)
{
    const auto line = std::pair{
        req->getPaddr() & cacheBlockMask, req->isSecure()};
    const auto it = std::ranges::find(addressReadLines, line);
    panic_if(it == addressReadLines.end(), "Detached line not in flight");
    addressReadLines.erase(it);
    ++stats.addressReadResponses;
}

void
LSQUnit::observeStoreWait(const LQEntry::StoreWait &wait,
                          const DynInstPtr &load,
                          const DynInstPtr &resolved_store)
{
    if (wait.physicalAliasCandidate) {
        auto *resolved = resolved_store ? resolved_store->memoryRequest() : nullptr;
        auto physical = resolved && !resolved->isReleased() &&
            !resolved->isSplit() && resolved->isTranslationComplete()
            ? resolved->mainReq() : RequestPtr();
        auto &blocked = cpu->loadBlockedStats;
        if (!physical || !physical->hasPaddr()) {
            ++blocked.modelPhysicalUnknown;
        } else {
            const Addr store_start = physical->getPaddr();
            const Addr load_start = load->physicalAddress();
            const bool disjoint = load_start < store_start ?
                store_start - load_start >= load->accessBytes() :
                load_start - store_start >= physical->getSize();
            if (disjoint)
                ++blocked.ADDRESS_ALIAS;
        }
    }
    if (wait.reason == WaitFor::Publication)
        cpu->loadBlockedStats.publicationWaitCycles +=
            uint64_t(cpu->ticksToCycles(curTick() - wait.started));
    if (wait.reason == WaitFor::Address && wait.retained) {
        // Count waiting loads separately. A later finding of disjoint
        // addresses must not change an earlier scheduling decision.
        const uint64_t elapsed = cpu->ticksToCycles(curTick() - wait.started);
        stats.retainedStoreAddressWaitCycles += elapsed;
        if (resolved_store) {
            const auto &macro = resolved_store->macroop;
            const auto kind = macro ? macro->nearStackControl() :
                NearStackControl::None;
            if (kind == NearStackControl::DirectCall ||
                kind == NearStackControl::RegisterCall ||
                kind == NearStackControl::MemoryCall)
                stats.addressWaitNearCallCycles += elapsed;
            else if (resolved_store->isStoreAddress())
                stats.addressWaitSeparateCycles += elapsed;

            const auto &read = loadQueue[load->lqIdx];
            auto &write = storeQueue[resolved_store->sqIdx];
            if (read.physicalReady && write.physicalReady &&
                !wait.retained->hasStaleTranslation() && write.hasRequest() &&
                !write.request()->hasStaleTranslation() &&
                !PhysicalLineCoverage::intersects(
                    read.physicalLines, write.physicalLines))
                stats.addressWaitDisjointCycles += elapsed;
        }
    }
    if (wait.reason == WaitFor::Data && wait.retained) {
        const uint64_t elapsed = cpu->ticksToCycles(curTick() - wait.started);
        stats.retainedStoreDataWaitCycles += elapsed;
        if (elapsed >= 4)
            ++stats.retainedStoreDataWaitAtLeast4;
    }
}

// Translation preserves these bits even on a large page. A negative
// comparison is sufficient only for single, non-wrapping byte ranges.
static bool
disjointPageOffsets(const Request &read, const Request &write)
{
    constexpr Addr page = X86ISA::PageBytes;
    const Addr r = read.getVaddr() & (page - 1);
    const Addr w = write.getVaddr() & (page - 1);
    return read.getSize() <= page - r && write.getSize() <= page - w &&
        (r + read.getSize() <= w || w + write.getSize() <= r);
}

void
LSQUnit::prepareAddressRetry(LSQRequest *request, const LQEntry &entry,
                             const DynInstPtr &store)
{
    if (!storeAddressForwardLatency || request->isSplit())
        return;
    const auto &read = request->mainReq();
    // Keep a completed array lookup across address disambiguation.
    // After the SQ recheck, Ruby validates the physical tag, way
    // generation, permissions and pending snoops on the demand access.
    if (!store || !entry.physicalReady ||
        !read->hasVaddr() || !isOrdinaryStore(storeQueue.getIterator(store->sqIdx)))
        return;
    auto it = storeQueue.getIterator(store->sqIdx);
    if (!it->physicalReady || it->streaming() ||
        it->addressReadyTick() == MaxTick || it->request()->isSplit() ||
        it->request()->hasStaleTranslation() ||
        PhysicalLineCoverage::intersects(entry.physicalLines,
                                          it->physicalLines) ||
        !ordinaryUserWriteBack(request) || !ordinaryUserWriteBack(it->request()))
        return;

    // With a late address, even a warm translation must pass the SQ
    // check and return the held result. A delayed translation already
    // overlaps that path. Only a matching offset then needs the longer
    // physical comparison. Both deadlines overlap the data response.
    if (it->delayedTranslation &&
        disjointPageOffsets(*read, *it->request()->mainReq()))
        return;
    const Cycles latency = it->delayedTranslation ?
        storeAddressForwardLatency :
        (storeForwardingLatency + blockedLoadReturnExtraLatency);
    request->addressMatchReady = std::max(request->addressMatchReady,
        it->addressReadyTick() + cpu->cyclesToTicks(latency));
}

void
LSQUnit::resumeSelectiveBlockedLoad(const DynInstPtr &load,
                                    const DynInstPtr &resolved_store)
{
    auto &entry = loadQueue[load->lqIdx];
    auto &wait = *entry.storeWait;
    assert(entry.valid() && entry.instruction() == load &&
           wait.service.waiting());
    if (load->isSquashed()) {
        wait.service.cancel();
        entry.storeWait.reset();
        return;
    }

    auto *request = wait.retained;
    panic_if(request && (entry.request() != request ||
                         load->memoryRequest() != request),
             "Load %llu no longer owns the retained request", load->seqNum);
    observeStoreWait(wait, load, resolved_store);
    if (!request || request->hasStaleTranslation() || !load->effAddrValid()) {
        reissueBlockedLoad(load);
        if (!request)
            ++stats.selectivePartialWakeups;
        return;
    }

    // A retained translation bypasses address admission. Detach the old
    // subscription before read() can subscribe to a different older store.
    const bool address = wait.reason == WaitFor::Address;
    wait.service.resumed();
    entry.storeWait.reset();
    ++stats.selectivePartialWakeups;

    Fault fault = load->fault;
    if (fault == NoFault) {
        ++stats.retainedStoreDataResumes;
        if (address) {
            ++stats.retainedStoreAddressResumes;
            prepareAddressRetry(request, entry, resolved_store);
        }
        fault = read(request, load->lqIdx);
    }
    if (fault != NoFault) {
        load->fault = fault;
        load->setExecuted();
        iewStage->instToCommit(load);
    }
    cpu->wakeCPU();
    iewStage->activityThisCycle();
}

bool
LSQUnit::canSendTSOStore(StoreQueue::iterator entry)
{
    if (!tsoStoresInFlight)
        return true;
    if (cpu->checker || !tsoInFlightSameLineEligible ||
        !isCoalescibleStore(entry) || !entry->publication.eligible())
        return false;
    const auto &req = entry->request()->mainReq();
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
    const auto &first = older->request()->mainReq();
    const auto &second = younger->request()->mainReq();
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
    serviceStoreHead();
    panic_if(storesToWB < 0, "More stores released than authorized");
}

void
LSQUnit::serviceStoreHead()
{
    // Only this cursor retries a direct store. No transfer may overtake
    // its partially accepted prefix, including a new committed group.
    if (storeNeedsRetry()) {
        if (lsq->cacheBlocked())
            return;
        storeWBIt->request()->sendPacketToCache();
        if (!storeWBIt->request()->isSent())
            return;
        storePostSend();
    }

    if (!cpu->checker) {
        if (tsoStoresInFlight)
            return;
        if (nextNtSeal <= curTick())
            expireNtLines();
        const bool same_class = offloadCommittedStores();
        if (cpu->isDraining() ||
            (storesToWB && storeWBIt.dereferenceable() &&
             storeWBIt->publication.eligible() &&
             !isCoalescibleStore(storeWBIt)))
            sealAllNt(stats.ntSealConflict);

        drainCommittedStoreBuffer();
        if (!same_class || !committedStoreBuffer.empty()) {
            issueStorePrepareRequests();
            return;
        }
    }

    unsigned elisions = 0;
    while (storesToWB > 0 && storeWBIt.dereferenceable() &&
           storeWBIt->valid() && storeWBIt->publication.eligible() &&
           canSendTSOStore(storeWBIt) && lsq->cachePortAvailable(false)) {
        auto younger = storeWBIt;
        ++younger;
        if (elisions < 2 && canElideOverwrittenStore(storeWBIt, younger)) {
            storeWBIt->request()->noteNativeTerminal(
                TaoTraceNativeTerminalReason::StoreOverwriteElided);
            ++stats.storeOverwriteElisions;
            ++elisions;
            completeStore(storeWBIt++);
            continue;
        }
        if (!storeWBIt->size() ||
            storeWBIt->instruction()->isDataPrefetch()) {
            if (storeWBIt->hasRequest())
                storeWBIt->request()->noteNativeTerminal(
                    !storeWBIt->size() ?
                        TaoTraceNativeTerminalReason::ZeroSize :
                        TaoTraceNativeTerminalReason::PrefetchSkipped);
            completeStore(storeWBIt++);
            continue;
        }

        assert(storeWBIt->hasRequest());
        const auto inst = storeWBIt->instruction();
        auto *request = storeWBIt->request();
        if ((request->mainReq()->isLLSC() ||
             request->mainReq()->isRelease()) &&
            storeWBIt.idx() != storeQueue.head())
            break;
        if (splitStorePageLatency != Cycles(0) && !cpu->checker &&
            storeWBIt->access() == SQEntry::Access::Split &&
            waitForPageStore(storeWBIt))
            break;
        prepareDirectStore(inst, request);
        if (inst->isStoreConditional()) {
            inst->recordResult(false);
            ExecutionContext context(*inst);
            const bool success =
                inst->tcBase()->getIsaPtr()->handleLockedWrite(
                    &context, request->mainReq(), cacheBlockMask);
            inst->recordResult(cpu->checker != nullptr);
            if (!success) {
                request->noteNativeTerminal(
                    TaoTraceNativeTerminalReason::FailedStoreConditional);
                request->completeLocalAccess();
                // The local failure still has to write its status. Keep
                // its SQ binding until that delivery has consumed the packet.
                scheduleWriteback(inst, new Packet(*request->packet()),
                                  curTick() + 1);
                ++storeWBIt;
                continue;
            }
        }
        if (request->mainReq()->isLocalAccess()) {
            request->noteNativeTerminal(
                TaoTraceNativeTerminalReason::LocalAccess);
            assert(!inst->isStoreConditional());
            assert(!inst->inHtmTransactionalState());
            gem5::ThreadContext *thread = cpu->tcBase(lsqID);
            PacketPtr main_pkt = new Packet(request->mainReq(),
                                            MemCmd::WriteReq);
            main_pkt->dataStatic(request->payload());
            request->mainReq()->localAccessor(thread, main_pkt);
            request->completeLocalAccess();
            delete main_pkt;
            completeStore(storeWBIt++);
            continue;
        }
        request->sendPacketToCache();
        if (!request->isSent())
            return;
        storePostSend();
    }
    issueStorePrepareRequests();
}

void
LSQUnit::prepareDirectStore(const DynInstPtr &inst, LSQRequest *request)
{
    if (!cpu->checker && isCoalescibleStore(storeWBIt)) {
        auto order = std::make_shared<TSOOrderedStore>();
        if (!storeWBIt->streaming() && !request->hasStaleTranslation())
            order->lastProducer = inst->seqNum;
        request->mainReq()->setExtension(order);
    }
    storeWBIt->publication.start();


    // Maintenance and zeroing requests have no payload. An AMO carries
    // its operation in the request and receives old bytes at completion.
    if (storeWBIt->isAllZeros() || request->req()->isAtomic()) {
        memset(request->payload(), 0, request->_size);
    } else {
        panic_if(storeWBIt->dataBytes() != request->_size,
                 "Publishing a store without its payload");
        memcpy(request->payload(), storeWBIt->data(), request->_size);
    }

    request->buildPackets();

    DPRINTF(LSQUnit, "D-Cache: Writing back store idx:%i PC:%s "
            "to Addr:%#x, data:%#x [sn:%lli]\n",
            storeWBIt.idx(), inst->pcState(),
            request->mainReq()->getPaddr(), (int)*(request->payload()),
            inst->seqNum);
}

LSQRequest *
LSQUnit::olderReadOnLine(InstSeqNum store, const Request &request,
                         LSQRequest *prepare, bool fetch_data) const
{
    // Respect list order: the selected read controls the next retry.
    const Addr line = request.getPaddr() & cacheBlockMask;
    for (auto *read : demandLoads) {
        const auto &inst = read->_inst;
        if (inst->seqNum >= store || inst->isExecuted() || inst->isSquashed() ||
            inst->fault != NoFault || inst->memoryRequest() != read ||
            read->hasStaleTranslation())
            continue;
        for (const auto &part : read->fragments()) {
            // A translated store address can request ownership while the
            // corresponding read is still waiting to issue. This is only
            // a permission hint: neither the load's data/order checks nor
            // store publication may complete on its behalf. A successful
            // send only admits the read to the transport. A recycled read
            // may still be waiting for a banked fill credit at L1. Let a matching hint contend there. A read which
            // already acquired a TBE keeps it under the protocol's IS
            // rules. Aliases, splits and locks retain the existing guard.
            // Before issue the older demand retains priority over a
            // permission-only hint. A hint carrying data can itself
            // supply this load after the fill completes.
            const bool unsent = fetch_data && !read->isSent() &&
                !read->outstandingPackets();
            const bool outstanding = read->isSent() && read->outstandingPackets() == 1 &&
                part->hasPaddr();
            if (prepare && !read->isSplit() && part->hasVaddr() &&
                request.hasVaddr() && part->getVaddr() == request.getVaddr() &&
                part->hasSize() && request.hasSize() &&
                part->getSize() == request.getSize() && !read->isComplete() &&
                (unsent || outstanding) &&
                !part->isLockedRMW() && !part->isReadModifyWrite() &&
                !part->isStrictlyOrdered() && !part->isUncacheable() &&
                !inst->isAtomic() && !inst->isNonSpeculative() &&
                !(inst->macroop &&
                  inst->macroop->isArchitecturalLockedMemory()) &&
                (!part->hasPaddr() ||
                 (part->getPaddr() == request.getPaddr() &&
                  part->isSecure() == request.isSecure())) &&
                ordinaryUserWriteBack(prepare))
                continue;
            if (part->hasPaddr()) {
                if ((part->getPaddr() & cacheBlockMask) == line &&
                    part->isSecure() == request.isSecure())
                    return read;
            } else if (part->hasVaddr() && request.hasVaddr() &&
                       ((part->getVaddr() ^ request.getVaddr()) &
                        cacheBlockMask) == 0) {
                // Same thread, still translating. Defer only the hint.
                return read;
            }
        }
    }
    return nullptr;
}

std::shared_ptr<StoreRefill>
LSQUnit::observeRefill(SQEntry &entry, bool data)
{
    if (entry.operation() != SQEntry::Operation::Ordinary ||
        entry.access() != SQEntry::Access::Plain || entry.streaming())
        return {};
    if (!entry.refill) {
        entry.refill = std::make_shared<StoreRefill>(
            true,
            [owner = cpu](StoreRefill::Phase release) {
                auto &s = owner->storeRetiredStats;
                if (release == StoreRefill::Phase::Ready) {
                    ++s.readyBeforeRelease;
                    return;
                }
                ++s.L2_HIT;
                if (release == StoreRefill::Phase::InFlight)
                    ++s.inFlightAtRelease;
                else
                    ++s.afterRelease;
            });
    }
    if (entry.publication.authorized())
        entry.refill->authorize(curTick());
    return data ? entry.refill :
        std::make_shared<StoreRefill>(false, *entry.refill);
}

bool
LSQUnit::sendOwnershipPrepare(const DynInstPtr &inst,
                              const RequestPtr &main_req, bool locked,
                              std::shared_ptr<StoreRefill> refill)
{
    Request::Flags flags = Request::STORE_PREPARE;
    if (locked)
        flags.set(Request::READ_MODIFY_WRITE);
    if (main_req->isSecure())
        flags.set(Request::SECURE);
    RequestPtr prepare_req = std::make_shared<Request>(
        main_req->getPaddr(), 0, flags, main_req->requestorId());
    if (refill)
        prepare_req->setExtension(std::move(refill));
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

Tick
LSQUnit::nextPrepare() const
{
    if (storeQueue.empty() || prepareSince == MaxTick)
        return MaxTick;
    // A clock change reopens the pipeline. Recompute the wait at the active
    // clock, as in the final admission test below.
    return prepareSince ?
        prepareSince + cpu->cyclesToTicks(storePrepareCycles) : curTick();
}

void
LSQUnit::issueStorePrepareRequests()
{
    if (nextPrepare() > curTick() || lsq->cacheBlocked())
        return;
    prepareSince = MaxTick;
    const auto delay = cpu->cyclesToTicks(storePrepareCycles);

    // Unknown addresses can be skipped. Ordering barriers end this scan.
    const bool speculative = !cpu->checker;
    unsigned distance = 0;
    unsigned groups = 0;
    std::array<unsigned, X86ISA::PageBytes / 64> inSet{};
    std::optional<Addr> previous;
    for (auto it = storeQueue.begin(); it != storeQueue.end() &&
         (!storePrepareLookahead || distance < storePrepareLookahead) &&
         it->valid() && (speculative || it->publication.authorized());
         ++it, ++distance) {
        if (speculative && it->operation() != SQEntry::Operation::Ordinary)
            break;
        const auto &inst = it->instruction();
        if (!it->size() || !it->hasRequest() || inst->isSquashed())
            continue;
        if (inst->fault != NoFault)
            break;
        auto *request = it->request();
        const bool plain = it->physicalReady &&
                           it->access() == SQEntry::Access::Plain;
        if (!request->isTranslationComplete() || request->hasStaleTranslation() ||
            (!plain && !request->mainReq()->hasPaddr()))
            continue;
        if (it->operation() == SQEntry::Operation::Special ||
            it->access() == SQEntry::Access::Ordered)
            break;
        if (it->access() == SQEntry::Access::Split)
            continue;
        if (speculative && it->access() == SQEntry::Access::Restricted)
            break;
        if (it->streaming() || it->publication.started())
            continue;
        // The SQ can initiate a long ownership transaction before the
        // store is close enough to consume a private refill. Count runs
        // of consecutive writes as one position in the data window.
        const Addr address = plain ? it->physicalAddress :
                                     request->mainReq()->getPaddr();
        const auto line = address & cacheBlockMask;
        const unsigned set = (line & (X86ISA::PageBytes - 1)) / 64;
        const bool first = previous != line;
        if (first) {
            ++groups;
            ++inSet[set];
            previous = line;
        }
        // A data probe still occupies its position but cannot contend
        // for another grant. No need to inspect the committed lines.
        if (it->probe == SQEntry::Probe::Data)
            continue;
        // Draining stores no longer occupy SQ entries but their lines
        // still compete for the same VIPT set. Limit the data window,
        // not the permission lookahead, until those writes have left.
        auto eligible = [&](unsigned draining) {
            return (!storePrepareLineLimit ||
                    groups + draining <= storePrepareLineLimit) &&
                   (!storePrepareSetLimit ||
                    inSet[set] + draining <= storePrepareSetLimit);
        };
        bool data = eligible(0);
        if (data && !eligible(committedStoreBuffer.size())) {
            unsigned draining = 0;
            for (const auto &older : committedStoreBuffer) {
                if (older.streaming || older.line == line ||
                    ((older.line ^ line) & (X86ISA::PageBytes - 1)))
                    continue;
                if (!eligible(++draining)) {
                    data = false;
                    break;
                }
            }
        }
        if (!data && (it->probe == SQEntry::Probe::Permission || !first))
            continue;
        const auto &main = request->mainReq();
        if (!it->publication.authorized()) {
            // A speculative hint traverses the store address path in
            // parallel with translation. A demand already at the cache
            // retains precedence. Never hold up a committed write.
            if (delay && curTick() - main->time() < delay) {
                prepareSince = std::min(prepareSince, main->time());
                continue;
            }
            // Eligibility to contend for ownership is independent of
            // eligibility to fetch data on a private hit. Physical address,
            // length, memory type and lock checks still apply to every pair.
            const bool compete = prepareWhileReadPending &&
                it->access() == SQEntry::Access::Plain;
            if (auto *blocker = olderReadOnLine(
                    inst->seqNum, *main, compete ? request : nullptr, data)) {
                blocker->blocksStorePrepare = true;
                ++stats.storePrepareReadConflicts;
                continue;
            }
        }

        if (!sendOwnershipPrepare(inst, main, false, observeRefill(*it, data))) {
            prepareSince = 0;
            break;
        }
        it->probe = data ? SQEntry::Probe::Data : SQEntry::Probe::Permission;
        if (!it->publication.authorized())
            ++stats.storePrepareSpeculativeIssued;
        if (inst->isStoreAddress() && !it->dataReady())
            ++stats.storePrepareBeforeData;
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
            deferredAddressReads.erase(entry.instruction()->seqNum);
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
    firstUnreadyLoad = std::min(firstUnreadyLoad, loadQueue.tail() + 1);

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

        if (storeQueue.back().probe != SQEntry::Probe::None)
            ++stats.storePrepareSquashed;

        DPRINTF(LSQUnit,"Store Instruction PC %s squashed, "
                "idx:%i [sn:%lli] address-valid:%u address:%#llx\n",
                storeQueue.back().instruction()->pcState(),
                storeQueue.tail(), storeQueue.back().instruction()->seqNum,
                storeQueue.back().instruction()->effAddrValid(),
                storeQueue.back().instruction()->virtualAddress());

        // Clear the smart pointer to make sure it is decremented.
        storeQueue.back().instruction()->setSquashed();
        if (storeQueue.back().dataInstruction())
            storeQueue.back().dataInstruction()->setSquashed();

        // Must delete request now that it wasn't handed off to
        // memory.  This is quite ugly.  @todo: Figure out the proper
        // place to really handle request deletes.
        storeQueue.back().clear();

        storeQueue.pop_back();
        prepareSince = 0;
        ++stats.squashedStores;
    }
    firstUnauthorizedStore = std::min(firstUnauthorizedStore, storeQueue.tail() + 1);
    stats.sqAvgOccupancy = queueOccupancy(storeQueue);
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

        // End demand membership at the architectural producer's completion.
        // Statistics may be disabled and must never perform this wake.
        if (inst->isLoad() && inst->memoryRequest())
            forgetDemandLoad(inst->memoryRequest());

        if (inst->fault == NoFault) {
            // Complete access to copy data to proper place.
            inst->completeAcc(pkt);
            // Forwarding uses ReadReq with dataStatic, not ReadResp.
            // hasData() describes the command on the wire, not whether
            // completeAcc consumed the forwarded value.
            if (inst->isLoad() && pkt && pkt->isRead())
                inst->loadValueWritten = true;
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
                       inst->memoryRequest()->isPartialFault());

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
            prepareSince = 0;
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
            if (write.mask[i] && write.sources[i].sequence < load->seqNum)
                return false;
        }
        matched |= write.progress.issued();
    }
    if (!matched)
        return false;
    // Recheck on each timing-port attempt. The SQ cursor may have moved
    // into the committed buffer while the packet was waiting for retry.
    for (auto store = storeBoundary(load); store != storeWBIt;) {
        --store;
        if (!store->instruction()->effAddrValid() || !store->hasRequest() ||
            !store->physicalReady || store->request()->hasStaleTranslation())
            return false;
        if (store->request()->mainReq()->isSecure() != req->isSecure())
            continue;
        for (const auto &part : store->physicalLines) {
            if (part.line == line && ((part.bytes & mask) ||
                !isOrdinaryStore(store) || store->streaming()))
                return false;
        }
    }
    return true;
}

bool
LSQUnit::sendTimingPacket(bool isLoad, LSQRequest *request, PacketPtr data_pkt)
{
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
        observation->begin([cpu = cpu, tid](unsigned kind, int delta,
                                           Tick notice) {
            cpu->cycleActivityStats.demandChange(tid, kind, delta, notice);
        }, !data_pkt->req->isUncacheable());
    }
    if (isLoad && lsq->usesSpeculativeL1Lookup()) {
        if (disjointRead(request))
            data_pkt->req->setExtension(std::make_shared<DisjointRead>(
                request->instruction()->seqNum));
        else
            data_pkt->req->removeExtension<DisjointRead>();
    }
    const bool accepted = dcachePort->sendTimingReq(data_pkt);
    if (observation) {
        if (accepted)
            ++cpu->cycleActivityStats.acceptedDemandPackets;
        else
            observation->finish();
    }
    return accepted;
}

bool
LSQUnit::trySendPacket(bool isLoad, PacketPtr data_pkt)
{
    auto *request = dynamic_cast<LSQRequest *>(data_pkt->senderState);
    bool accepted = false;
    if (!lsq->cacheBlocked() &&
        lsq->cachePortAvailable(isLoad, data_pkt->getSize())) {
        if (isLoad && request->instruction()->lqIdx >= 0 &&
            loadQueue[request->instruction()->lqIdx].lockedReadLine) {
            // The paired locked read could take the line between AGU
            // admission and this offer. Retry locally, keeping the port
            // available for the store which will release that lock.
            const auto *peer = dynamic_cast<const L1DataAccessPort *>(
                &dcachePort->getPeer());
            if (peer && peer->isBlockedLine(data_pkt->getAddr()))
                return false;
        }
        // When the L1 owns lookup service, its controller arbitrates
        // a missing or stale early ticket.
        const bool bank_access = isLoad && request->instruction()->isLoad() &&
            !request->instruction()->isDataPrefetch() &&
            request->instruction()->accessBytes() < 64 &&
            !data_pkt->req->isUncacheable() &&
            !data_pkt->req->isStrictlyOrdered() &&
            !lsq->usesSpeculativeL1Lookup();

        if (bank_access && !lsq->loadBankAvailable(data_pkt->getAddr())) {
            ++stats.loadBankConflicts;
        } else if (sendTimingPacket(isLoad, request, data_pkt)) {
            accepted = true;
            if (auto ordered = data_pkt->req->getExtension<TSOOrderedStore>()) {
                fatal_if(!ordered->acceptedBySequencer,
                         "ordered TSO stores require a directly connected "
                         "Ruby Sequencer with ordered-store support");
            }
            lsq->cachePortBusy(isLoad, data_pkt->getSize());
            if (isLoad && prepareWhileReadPending && !request->isSplit())
                retryPrepareAfterRead(request);
            if (bank_access)
                lsq->noteLoadBank(data_pkt->getAddr());
        } else {
            // Only a real rejection at the port needs recvReqRetry.
            lsq->cacheBlocked(true);
            ++stats.blockedByCache;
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
            deferredAddressReads.erase(entry.instruction()->seqNum);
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
                if (request->hasStaleTranslation())
                    retryPrepareAfterRead(request);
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
    if (!addressReadLines.empty())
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
    prepareSince = 0;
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
    if (storeBoundary(load) == storeWBIt && committedStoreBuffer.empty())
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
    auto store = storeBoundary(load);
    while (store != storeWBIt) {
        --store;
        if (!store->instruction()->effAddrValid())
            return MergeResult::None;
        if (!store->size())
            continue;
        if (!store->hasRequest() || !store->physicalReady ||
            store->request()->hasStaleTranslation())
            return MergeResult::None;
        if (store->accessFlags.isSet(Request::SECURE) != req->isSecure() ||
            !PhysicalLineCoverage::intersects(entry.physicalLines,
                                              store->physicalLines))
            continue;
        // Only a plain, translated single request can contribute a
        // complete half. The committed buffer below can mix owners per byte.
        if (!isOrdinaryStore(store) || store->streaming())
            return MergeResult::None;
        const Addr start = store->physicalAddress;
        assert(store->request()->mainReq()->getPaddr() == start);
        const Addr common = std::max(start, address);
        const unsigned first = common - address;
        const unsigned bytes = std::min<Addr>(
            size - first, store->size() - (common - start));
        const auto live = (mask(bytes) << first) & ~halves.covered;
        if (!live)
            continue;
        const auto sequence = store->instruction()->seqNum;
        const auto offset = findLsbSet(live);
        if (!halves.take(offset, start, store->size(), sequence))
            return MergeResult::None;
        // An SQ contribution starts at the half boundary, has the
        // original half width, and has no disabled bytes.
        assert(live == (mask(size / 2) << offset));
        halves.covered |= live;
        if (store->instruction()->isStoreAddress() && !store->dataReady())
            wait = sequence;
        else
            std::memcpy(data.data() + offset, store->data(), size / 2);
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
            const auto source = it->sources[offset];
            if (it->streaming || it->split || it->invalidated ||
                it->staleTranslation ||
                source.sequence >= load->seqNum ||
                !halves.take(i, line + source.offset, source.width,
                             source.sequence)) {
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
        return MergeResult::Cache;
    }

    // The two halves use one parallel read. The ordinary blocked-return
    // delay is inapplicable. scheduleWriteback arbitrates shared completion.
    std::memcpy(request->payload(), data.data(), size);
    auto *packet = new Packet(req, MemCmd::ReadReq);
    packet->dataStatic(request->payload());
    request->noteNativeTerminal(TaoTraceNativeTerminalReason::StoreForward);
    request->completeLocalAccess();
    const Cycles delay = storeForwardingLatency + halfWidthPartialMergeLatency;
    scheduleWriteback(load, packet, cpu->clockEdge(delay));
    ++stats.dualHalfForwards;
    return MergeResult::Handled;
}

bool
LSQUnit::forwardFromStoreBuffer(LSQRequest *request, ssize_t load_idx)
{
    if (committedStoreBuffer.empty())
        return false;
    LQEntry &load_entry = loadQueue[load_idx];
    const DynInstPtr load = load_entry.instruction();
    const auto &req = request->mainReq();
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
        !request->fragments().empty() &&
        std::ranges::none_of(request->fragments(),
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
            for (const auto &fragment : request->fragments()) {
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

            // A producer has at most one entry for this line. Its other
            // fragment cannot supply missing bytes of a single-line load.
            assert(offset + size <= entry->mask.size());
            const auto producer = entry->sources[offset].sequence;
            bool full = !entry->invalidated;
            for (unsigned byte = offset; byte < offset + size; ++byte) {
                overlap |= entry->mask[byte];
                full &= entry->mask[byte] &&
                    entry->sources[byte].sequence == producer;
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
            std::memcpy(request->payload(), entry->data.data() + offset, size);
            PacketPtr pkt = new Packet(req, MemCmd::ReadReq);
            pkt->dataStatic(request->payload());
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

bool
LSQUnit::disjointWhileTranslating(LSQRequest *load,
                                  const DynInstPtr &store, LQEntry *admitting)
{
    // Address generation is complete. No store data, permission or
    // publication can be inferred from the page offset comparison.
    auto *write = store->memoryRequest();
    if (!load || !write || !store->isTranslationDelayed() ||
        store->fault != NoFault || store->isSquashed() ||
        !store->isStore() || store->isStoreConditional() ||
        store->isAtomic() || store->isReadBarrier() || store->isWriteBarrier() ||
        store->inHtmTransactionalState() || store->isNonSpeculative() ||
        (store->macroop && store->macroop->isArchitecturalLockedMemory()) ||
        write->isReleased() || write->hasStaleTranslation() ||
        write->isSplit() || load->isSplit() || lsq->waitingForStaleTranslation ||
        !load->isTranslationComplete() || !load->isMemAccessRequired() ||
        !canRetainLoadRequest(load) || !load->mainReq()->hasPaddr())
        return false;
    const auto &r = load->mainReq();
    const auto &w = write->mainReq();
    auto &older = storeQueue[store->sqIdx];
    if (older.streaming() || older.operation() != SQEntry::Operation::Ordinary ||
        older.size() || !r->hasVaddr() || !w->hasVaddr() ||
        !r->hasSize() || !w->hasSize() || r->hasNoAddr() || r->isLockedRMW() ||
        w->isStrictlyOrdered() || w->isUncacheable() ||
        w->isLocalAccess() || w->isLockedRMW() || w->hasNoAddr() ||
        (w->getFlags() & Request::REP_BULK) ||
        (r->getFlags() & Request::REP_BULK))
        return false;
    if (!ordinaryUserWriteBack(load))
        return false;
    if (!disjointPageOffsets(*r, *w)) {
        // An STLB hit can supply physical bytes before the store gets
        // another issue slot. Only a finished translation can disprove
        // a partial match. Keep aliases and incomplete walks blocked.
        if (!write->isTranslationComplete() || !write->isMemAccessRequired() ||
            !w->hasPaddr() || !ordinaryUserWriteBack(write))
            return false;
        const Addr read = r->getPaddr(), store_addr = w->getPaddr();
        return read < store_addr ? store_addr - read >= r->getSize() :
                                  read - store_addr >= w->getSize();
    }
    if (ordinaryUserWriteBack(write))
        return true;
    // A miss on an ordinary user store need not serialize an already
    // translated WB read of disjoint bytes. Keep the store in the SQ
    // and validate its memory type when the translation comes back.
    if (write->isTranslationComplete() ||
        !ordinaryDataAccess(*w))
        return false;
    // A wakeup probe alone does not let the load cross the store.
    if (admitting) {
        admitting->storeChecks.record(store->seqNum).bypassed = true;
        if (!older.countedOffsetBypass) {
            ++stats.storesBypassedDuringTranslation;
            older.countedOffsetBypass = true;
        }
    }
    return true;
}

DynInstPtr
LSQUnit::unresolvedStore(LSQRequest *request, Tick &checkReady)
{
    const auto &load_inst = request->instruction();
    auto older = storeBoundary(load_inst);
    assert(older >= storeWBIt);
    auto &entry = loadQueue[load_inst->lqIdx];
    bool allowBypass = false;
    const auto &read = request->mainReq();
    const Tick compare = cpu->cyclesToTicks(storeAliasCompareCycles);
    const Tick visibility = cpu->cyclesToTicks(storeAddressVisibilityCycles);
    StoreAddressCheck check(curTick(), compare, visibility);
    const bool qualify = (compare || visibility) &&
        !entry.addressReadAttempted && !request->isSplit() &&
        read->hasVaddr() && read->hasPaddr() && read->hasSize();
    constexpr RegVal SSBD = RegVal(1) << 2;
    while (older != storeWBIt) {
        --older;
        const auto &store = older->instruction();
        if (!store->readMemAccPredicate())
            continue;
        if (store->effAddrValid()) {
            const Tick ready = older->addressReadyTick();
            if (!qualify || !check.recent(ready) ||
                !isOrdinaryStore(older) || older->streaming() ||
                older->request()->isSplit())
                continue;
            const auto &write = older->request()->mainReq();
            if (!write->hasSize())
                continue;
            check.observe(ready, write->getVaddr() & cacheBlockMask,
                          compare && !disjointPageOffsets(*read, *write),
                          older->delayedTranslation);
            continue;
        }
        if (disjointWhileTranslating(request, store, &entry))
            continue;
        // Only startWatchedRead can cross an unresolved locked store.
        // All other stores retain the ordinary dependence check.
        if (store->macroop &&
            loadQueue[load_inst->lqIdx].lockedReadLine &&
            store->macroop->isArchitecturalLockedMemory())
            continue;
        auto *pending_store = store->memoryRequest();
        const auto &load_req = request->mainReq();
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
            if (disjointPageOffsets(*load_req, *store_req))
                continue;
        }
        // A known byte match must wait for its store, even if the store
        // has yet to reissue after translation.
        if (store_req && store_req->hasPaddr())
            return store;
        if (!allowBypass) {
            if ((load_inst->tcBase()->readMiscRegNoEffect(
                    X86ISA::misc_reg::SpecCtrl) & SSBD) ||
                !canReadBeforeStoreAddress(request, entry))
                return store;
            if (entry.trained)
                return store;
            if (!entry.predictedIndependent.has_value()) {
                entry.predictedIndependent = !dependenceState(load_inst);
                if (*entry.predictedIndependent)
                    ++stats.predictedIndependent;
                else
                    ++stats.predictedDependent;
            }
            if (!*entry.predictedIndependent) {
                entry.storeChecks.record(store->seqNum).predicted = true;
                return store;
            }
            allowBypass = true;
        }
        auto &prediction = entry.storeChecks.record(store->seqNum);
        prediction.predicted = prediction.bypassed = true;
    }
    checkReady = check.aliasReady();
    const Tick published = check.publicationReady();
    if (published > checkReady &&
        (load_inst->tcBase()->readMiscRegNoEffect(
            X86ISA::misc_reg::SpecCtrl) & SSBD))
        checkReady = published;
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

    if (store_it->isAllZeros())
        memset(request->payload(), 0,
                request->mainReq()->getSize());
    else
        memcpy(request->payload(),
            store_it->data() + shift_amt,
            request->mainReq()->getSize());

    DPRINTF(LSQUnit, "Forwarding from store idx %i to load to "
            "addr %#x\n", store_it._idx,
            request->mainReq()->getVaddr());

    PacketPtr data_pkt = new Packet(request->mainReq(),
            MemCmd::ReadReq);
    data_pkt->dataStatic(request->payload());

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

void
LSQUnit::waitForStoreAddress(LSQRequest *request, const DynInstPtr &store)
{
    const auto &load_inst = request->instruction();
    auto *pending_store = store->memoryRequest();
    const auto &load_req = request->mainReq();
    const auto store_req = pending_store && !pending_store->isReleased()
        ? pending_store->mainReq() : RequestPtr();
    ++cpu->loadBlockedStats.modelUnresolvedStoreWaits;
    // Only compare physical bytes at wakeup for a real address wait
    // across distinct virtual pages with overlapping page offsets.
    const bool physical_candidate = cpu->collectAddressAlias &&
        store_req && load_req && store_req->hasVaddr() &&
        load_req->hasVaddr() && store_req->hasSize() &&
        load_req->hasSize() && !request->isSplit() &&
        !pending_store->isSplit() && load_req->hasPaddr() &&
        (store_req->getVaddr() >> 12) != (load_req->getVaddr() >> 12) &&
        !disjointPageOffsets(*load_req, *store_req);
    auto &entry = loadQueue[load_inst->lqIdx];
    if (!entry.addressReadAttempted &&
        canReadBeforeStoreAddress(request, entry)) {
        entry.addressReadAttempted = true;
        // A rejected probe has not acquired a fill resource. Retain its
        // opportunity only while the older address still blocks this load.
        if (!tryAddressWaitRead(load_req, ProbeReason::Address))
            deferredAddressReads.emplace(load_inst->seqNum, load_inst);
    }
    if (entry.observing && !entry.addressWaitObserved) {
        entry.addressWaitObserved = true;
        iewStage->instQueue.memoryDependence(lsqID).noteAddressWait();
    }
    waitForStore(request, store->seqNum, WaitFor::Address,
                 physical_candidate);
}

// Return true if this issue forwarded bytes or subscribed to a store.
// A false result goes to the cache, including a rejected merge pattern.
bool
LSQUnit::serviceFromStores(LSQRequest *request, ssize_t load_idx)
{
    switch (collectSameStartForwarding(request, load_idx)) {
      case MergeResult::Handled:
        return true;
      case MergeResult::Cache:
        return false;
      case MergeResult::None:
        break;
    }

    auto &load_entry = loadQueue[load_idx];
    const auto &load_inst = load_entry.instruction();
    auto store_it = storeBoundary(load_inst);
    while (store_it != storeWBIt) {
        assert(store_it > storeWBIt);
        --store_it;
        assert(store_it->valid() &&
               store_it->instruction()->seqNum < load_inst->seqNum);
        bool forward_overlap = false;
        const auto coverage =
            storeCoverage(request, load_entry, store_it, forward_overlap);
        if (coverage == AddrRangeCoverage::NoAddrRangeCoverage)
            continue;

        // The youngest overlapping store decides. Do not skip a wait to
        // take bytes from an older store or from the committed buffer.
        if (store_it->instruction()->isStoreAddress() &&
            !store_it->dataReady() && !request->mainReq()->isLLSC()) {
            ++stats.splitStoreDataWaits;
            if (waitForStore(request, store_it->instruction()->seqNum,
                             WaitFor::Data))
                ++stats.retainedStoreDataWaits;
        } else if (coverage == AddrRangeCoverage::FullAddrRangeCoverage) {
            forwardStore(request, load_entry, store_it);
        } else {
            panic_if(store_it->publication.completed(),
                     "Forward from completed store");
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
        }
        return true;
    }
    return forwardFromStoreBuffer(request, load_idx);
}

bool
LSQUnit::startWatchedRead(LSQRequest *request)
{
    const auto &load = request->instruction();
    auto &entry = loadQueue[load->lqIdx];
    if (entry.lockedReadLine)
        return true;
    if (load->fault != NoFault || !request->isMemAccessRequired() ||
        request->isSplit() || lsq->waitingForStaleTranslation ||
        load->strictlyOrdered() || !canRetainLoadRequest(request) ||
        !ordinaryUserWriteBack(request))
        return false;
    const auto &src = request->mainReq();
    if (!src->hasPaddr() || src->hasNoAddr() || src->isPrefetch() ||
        src->isLockedRMW() || (src->getFlags() & Request::REP_BULK))
        return false;
    const Addr line = src->getPaddr() & cacheBlockMask;
    const auto *peer = dynamic_cast<const L1DataAccessPort *>(
        &dcachePort->getPeer());
    if (!peer || peer->isBlockedLine(line))
        return false;

    // Reject known overlaps. An unresolved split address can
    // be handled by the same SQ wait and forwarding checks as in read().
    // An older locked write must drain at its trailing barrier. It is
    // checked both on address resolution and on physical publication.
    refreshLoadCoverage(load);
    if (!entry.physicalReady) {
        ++stats.lockedReadMissingCoverage;
        return false;
    }
    // The read member can have an address well before the locked
    // store does. Its last translation is a negative hint only:
    // conflicts still use the ordinary ordering and replay paths.
    for (auto &prior : loadQueue) {
        if (prior.instruction()->seqNum >= load->seqNum)
            break;
        if (prior.instruction()->lockedAddressProbe &&
            prior.physicalReady && PhysicalLineCoverage::intersects(
                entry.physicalLines, prior.physicalLines)) {
            ++stats.lockedReadAliasDeferrals;
            return false;
        }
    }
    auto older = storeBoundary(load);
    while (older != storeWBIt) {
        --older;
        const auto &store = older->instruction();
        if (!store->readMemAccPredicate())
            continue;
        const bool locked = store->macroop &&
            store->macroop->isArchitecturalLockedMemory();
        if (!store->effAddrValid() && locked)
            continue;
        // This only admits the watch. unresolvedStore() still prevents
        // the read from taking data before this address is known. On
        // wakeup, read() checks the SQ again, including younger aliases.
        if (!store->effAddrValid() && store->isStoreAddress() &&
            !older->streaming() &&
            older->operation() == SQEntry::Operation::Ordinary &&
            !store->isNonSpeculative() && !store->strictlyOrdered() &&
            store->fault == NoFault) {
            continue;
        }
        if (!older->physicalReady || !older->request() ||
            older->request()->hasStaleTranslation()) {
            if (locked)
                ++stats.lockedReadPendingRmw;
            else
                ++stats.lockedReadPendingStore;
            return false;
        }
        if (PhysicalLineCoverage::intersects(
                entry.physicalLines, older->physicalLines)) {
            ++stats.lockedReadOverlap;
            return false;
        }
    }
    for (const auto &write : committedStoreBuffer) {
        if (write.line == line) {
            ++stats.lockedReadOverlap;
            return false;
        }
    }

    // Reuse the per-live-load subscription, including after private
    // eviction. Commit/squash already release this sequence's watches.
    entry.lockedReadLine = line;
    rememberCapacityRead(load->seqNum, line);
    ++stats.lockedReadValues;
    return true;
}

void
LSQUnit::probeReadBehindLock(LSQRequest *request)
{
    const auto &load = request->instruction();
    auto &entry = loadQueue[load->lqIdx];
    assert(load->lockedReadProbe && !load->isExecuted() &&
           !load->effAddrValid() && !entry.storeWait);
    entry.setRequest(request);
    if (load->fault == NoFault && request->isMemAccessRequired() &&
        !entry.addressReadAttempted && !request->isSplit() &&
        !lsq->waitingForStaleTranslation && !load->strictlyOrdered() &&
        canRetainLoadRequest(request) && ordinaryUserWriteBack(request)) {
        const auto &src = request->mainReq();
        if (src->hasPaddr() && !src->hasNoAddr() && !src->isPrefetch() &&
            !src->isLockedRMW() && !(src->getFlags() & Request::REP_BULK)) {
            entry.addressReadAttempted = true;
            // Ruby rejects other requests until the paired store releases
            // the line. Blocking the shared port on that rejection would
            // prevent the release itself. The later ordered load still runs.
            const auto *peer = dynamic_cast<const L1DataAccessPort *>(
                &dcachePort->getPeer());
            if (peer && peer->isBlockedLine(src->getPaddr())) {
                ++stats.lockedReadConflicts;
            } else {
                ++stats.lockedReadAttempts;
                if (tryAddressWaitRead(src, ProbeReason::Lock))
                    ++stats.lockedReadAccepted;
            }
        }
    }
    // The probe cannot deliver a fault, even for a partially translated
    // split. The ordered issue translates again and owns all fault, snoop,
    // store-forwarding and completion state.
    load->fault = NoFault;
    load->strictlyOrdered(false);
    ++stats.lockedReadReplays;
    discardForReplay(request);
}

Fault
LSQUnit::read(LSQRequest *request, ssize_t load_idx)
{
    auto &load_entry = loadQueue[load_idx];
    const auto &load_inst = load_entry.instruction();
    assert(load_inst && !load_inst->isExecuted());
    load_entry.setRequest(request);

    if (load_inst->lockedAddressProbe && !load_inst->isAtCommit()) {
        // This issue has only established the address. It must not take
        // Ruby's line lock, read bytes, forward data or complete a load.
        // Revalidate translation on the ordered issue. A rejected hint
        // need not be retried: the real read still obtains permission.
        const auto &req = request->mainReq();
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
        return NoFault;
    }
    // A retry owns an immutable packet prefix. Never run address
    // disambiguation or select new forwarding bytes on its behalf.
    if (request->retrying()) {
        lsq->offerLoad(request);
        return NoFault;
    }
    if (load_entry.lockedPrepare && !request->isSplit()) {
        const auto &req = request->mainReq();
        if (req->isLockedRMW() && req->hasPaddr() &&
            req->getPaddr() == load_entry.lockedPrepare->physical)
            req->setExtension(load_entry.lockedPrepare);
    }
    if (request->mainReq()->isStrictlyOrdered() &&
        (load_idx != loadQueue.head() || !load_inst->isAtCommit())) {
        discardForReplay(request);
        return std::make_shared<GenericISA::M5PanicFault>(
            "Strictly ordered load [sn:%llx] PC %s\n",
            load_inst->seqNum, load_inst->pcState());
    }

    Tick checkReady = 0;
    if (!load_inst->isDataPrefetch()) {
        if (auto store = unresolvedStore(request, checkReady)) {
            if (load_entry.lockedReadLine)
                ++stats.lockedReadAddressWaits;
            waitForStoreAddress(request, store);
            return NoFault;
        }
    }
    if (request->mainReq()->isLLSC()) {
        // Disable recording the result temporarily.  Writing to misc
        // regs normally updates the result, but this is not the
        // desired behavior when handling store conditionals.
        load_inst->recordResult(false);
        ExecutionContext context(*load_inst);
        load_inst->tcBase()->getIsaPtr()->handleLockedRead(&context,
                request->mainReq());
        load_inst->recordResult(cpu->checker != nullptr);
    }
    if (request->mainReq()->isLocalAccess()) {
        request->noteNativeTerminal(
            TaoTraceNativeTerminalReason::LocalAccess);

        gem5::ThreadContext *thread = cpu->tcBase(lsqID);
        PacketPtr main_pkt = new Packet(request->mainReq(), MemCmd::ReadReq);

        main_pkt->dataStatic(request->payload());

        Cycles delay = request->mainReq()->localAccessor(thread, main_pkt);
        request->completeLocalAccess();

        scheduleWriteback(load_inst, main_pkt, cpu->clockEdge(delay));
        return NoFault;
    }
    if (!load_inst->isDataPrefetch() && serviceFromStores(request, load_idx))
        return NoFault;

    // The SQ can have the physical address before it is visible to a
    // younger load's store-dependence check. Only a non-forwarded cache
    // access reaches here. While the check completes, an ordinary read
    // may fetch the line but cannot deliver a value or train the predictor.
    // Reuse the normal demand offer for the check's completion edge.
    if (checkReady > curTick() &&
        canReadBeforeStoreAddress(request, load_entry)) {
        request->readEligible = std::max(request->readEligible, checkReady);
    }

    DPRINTF(LSQUnit, "Doing memory access for inst [sn:%lli] PC %s "
            "vaddr %#x paddr %#x size %u\n",
            load_inst->seqNum, load_inst->pcState(),
            request->mainReq()->hasVaddr() ?
                request->mainReq()->getVaddr() : 0,
            request->mainReq()->hasPaddr() ?
                request->mainReq()->getPaddr() : 0,
            request->mainReq()->getSize());


    // hardware transactional memory
    if (request->mainReq()->isHTMCmd()) {
        // this is a simple sanity check
        // the Ruby cache controller will set
        // the returned status to zero on success.
        const uint64_t pending = 1;
        std::memcpy(request->payload(), &pending, sizeof(pending));
    }

    // Execution-port admission models AGU issue; packet admission below
    // models the separate L1 data service, charged only on successful send.

    request->buildPackets();
    lsq->offerLoad(request);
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

    const unsigned size = request->_size;
    storeQueue[store_idx].recordWrite(request, size);
    if (storeAddressForwardLatency || storeAddressVisibilityCycles ||
        storeAliasCompareCycles)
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
    if (!store_no_data && !request->req()->isAtomic())
        storeQueue[store_idx].setData(data, size);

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
