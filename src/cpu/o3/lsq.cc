/*
 * Copyright (c) 2011-2012, 2014, 2017-2019, 2021 ARM Limited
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
 * Copyright (c) 2005-2006 The Regents of The University of Michigan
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

#include "cpu/o3/lsq.hh"

#include <algorithm>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <utility>

#include "arch/generic/mmu.hh"
#include "base/amo.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/lsq_unit.hh"
#include "cpu/o3/sml/arbitration.hh"
#include "cpu/thread_context.hh"
#include "cpu/utils.hh"
#include "debug/Drain.hh"
#include "debug/Fetch.hh"
#include "debug/HtmCpu.hh"
#include "debug/LSQ.hh"
#include "debug/Writeback.hh"
#include "enums/SMTQueuePolicy.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "mem/request.hh"
#include "mem/functional_translation.hh"
#include "mem/l1_data_access.hh"
#include "mem/taotrace_response.hh"
#include "params/BaseO3CPU.hh"
#include "sim/cur_tick.hh"

namespace gem5
{

namespace o3
{

LSQ::DcachePort::DcachePort(LSQ *_lsq, CPU *_cpu) :
    RequestPort(_cpu->name() + ".dcache_port"), lsq(_lsq), cpu(_cpu),
    dcachePortStats(_cpu)
{}

LSQ::DcachePort::DcachePortStats::DcachePortStats(CPU* _cpu)
    : statistics::Group(_cpu->params().lsq),
      ADD_STAT(numRecvResp, statistics::units::Count::get(),
              "Number of received responses"),
      ADD_STAT(numRecvRespBytes, statistics::units::Byte::get(),
              "Number of received response bytes"),
      ADD_STAT(recvRespAvgBW,
               statistics::units::Rate<statistics::units::Byte,
                                       statistics::units::Cycle>::get(),
               "Average bandwidth of received responses"),
      ADD_STAT(recvRespAvgSize,
               statistics::units::Rate<statistics::units::Byte,
                                       statistics::units::Count>::get(),
               "Average packet size per received response"),
      ADD_STAT(recvRespAvgRate,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Cycle>::get(),
               "Average rate of received responses per cycle"),
      ADD_STAT(loadCompletionQueued, statistics::units::Count::get(),
               "Load values admitted to the shared completion resource"),
      ADD_STAT(loadCompletionDelivered, statistics::units::Count::get(),
               "Load values delivered by the shared completion resource"),
      ADD_STAT(loadCompletionCancelled, statistics::units::Count::get(),
               "Stale or squashed values withdrawn without a completion grant"),
      ADD_STAT(loadCompletionLive, statistics::units::Count::get(),
               "Queued load results at the observation endpoint"),
      ADD_STAT(loadCompletionBeforeSelection, statistics::units::Count::get(),
               "Undelayed response offers before IQ selection closed"),
      ADD_STAT(loadCompletionAfterSelection, statistics::units::Count::get(),
               "Undelayed response offers after IQ selection closed"),
      ADD_STAT(loadCompletionBlockedCycles, statistics::units::Cycle::get(),
               "Cycles with ready load values remaining after delivery"),
      ADD_STAT(walkReadGrants, statistics::units::Count::get(),
               "Demand reads admitted by L1D after a page walk"),
      ADD_STAT(walkToGrantCycles, statistics::units::Cycle::get(),
               "Walk translation completion to final read admission")
{
    recvRespAvgBW.precision(2);
    recvRespAvgBW = numRecvRespBytes / _cpu->baseStats.numCycles;

    recvRespAvgSize.precision(2);
    recvRespAvgSize = numRecvRespBytes / numRecvResp;

    recvRespAvgRate.precision(2);
    recvRespAvgRate = numRecvResp / _cpu->baseStats.numCycles;
}

LSQ::LSQ(CPU *cpu_ptr, IEW *iew_ptr, const BaseO3CPUParams &params)
    : cpu(cpu_ptr), iewStage(iew_ptr),
      _cacheBlocked(false),
      cacheStorePorts(params.lsq->params().cacheStorePorts), usedStorePorts(0),
      cacheLoadPorts(params.lsq->params().cacheLoadPorts), usedLoadPorts(0),
      completionBudget{params.lsq->params().loadCompletionWidth},
      assemblyBudget{params.lsq->params().splitLoadAssemblyWidth},
      splitLoadResourceCapacity(params.lsq->params().splitLoadResources),
      waitingForStaleTranslation(false),
      staleTranslationWaitTxnId(0),
      lsqPolicy(params.smtLSQPolicy),
      LQEntries(params.lsq->params().LQEntries),
      SQEntries(params.lsq->params().SQEntries),
      maxLQEntries(maxLSQAllocation(lsqPolicy, LQEntries, params.numThreads,
                  params.smtLSQThreshold)),
      maxSQEntries(maxLSQAllocation(lsqPolicy, SQEntries, params.numThreads,
                  params.smtLSQThreshold)),
      dcachePort(this, cpu_ptr),
      numThreads(params.numThreads),
      addressWaitReadCredits(params.lsq->params().addressWaitReadCredits)
{
    dcachePort.dcachePortStats.loadCompletionLive.functor(
        [this] { return loadCompletions.size(); });
    fatal_if(params.frontend && (!LQEntries || !SQEntries ||
             cacheLoadPorts <= 0 || cacheStorePorts <= 0),
             "SPR requires positive load/store queue capacities and port counts");
    fatal_if(!addressWaitReadCredits,
             "Store-address wait reads require a positive credit limit");
    fatal_if(assemblyBudget.width && !completionBudget.width,
             "Split-load assembly service requires load completion service");
    fatal_if(splitLoadResourceCapacity && !completionBudget.width,
             "Split-load resources require load completion service");
    assert(numThreads > 0 && numThreads <= MaxThreads);

    //**********************************************
    //************ Handle SMT Parameters ***********
    //**********************************************

    /* Run SMT olicy checks. */
        if (lsqPolicy == SMTQueuePolicy::Dynamic) {
        DPRINTF(LSQ, "LSQ sharing policy set to Dynamic\n");
    } else if (lsqPolicy == SMTQueuePolicy::Partitioned) {
        DPRINTF(Fetch, "LSQ sharing policy set to Partitioned: "
                "%i entries per LQ | %i entries per SQ\n",
                maxLQEntries,maxSQEntries);
    } else if (lsqPolicy == SMTQueuePolicy::Threshold) {

        assert(params.smtLSQThreshold > params.lsq->params().LQEntries);
        assert(params.smtLSQThreshold > params.lsq->params().SQEntries);

        DPRINTF(LSQ, "LSQ sharing policy set to Threshold: "
                "%i entries per LQ | %i entries per SQ\n",
                maxLQEntries,maxSQEntries);
    } else {
        panic("Invalid LSQ sharing policy. Options are: Dynamic, "
                    "Partitioned, Threshold");
    }

    thread.reserve(numThreads);
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        thread.emplace_back(
            std::make_unique<LSQUnit>(maxLQEntries, maxSQEntries));
        thread[tid]->init(cpu, iew_ptr, params, this, tid);
        thread[tid]->setDcachePort(&dcachePort);
    }
}

LSQ::~LSQ() = default;

std::string
LSQ::name() const
{
    return iewStage->name() + ".lsq";
}

void
LSQ::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
    assert(activeThreads != 0);
}

void
LSQ::drainSanityCheck() const
{
    assert(isDrained());

    for (ThreadID tid = 0; tid < numThreads; tid++)
        thread[tid]->drainSanityCheck();
}

bool
LSQ::isDrained() const
{
    bool drained(readyLoads.empty() && blockedLoads.empty() &&
                 translated.empty() && loadRound.empty() &&
                 loadCompletions.empty() && splitLoadAssemblies.empty() &&
                 !splitLoadResourceCount && splitLoadResourceWaiters.empty() &&
                 !detachedRequests &&
                 !waitingForStaleTranslation && !_cacheBlocked);

    // Suspended threads may still own accepted store publications.
    for (const auto &unit : thread) {
        if (!unit->isEmpty() || unit->nextWriteback() != MaxTick) {
            DPRINTF(Drain, "Not drained, %s still owns requests.\n",
                    unit->name());
            return false;
        }
    }

    return drained;
}

void
LSQ::takeOverFrom()
{
    assert(!detachedRequests && !detachedStaleRequests && !_cacheBlocked);
    assert(loadCompletions.empty());
    assert(splitLoadAssemblies.empty());
    assert(splitLoadResourceCount == 0);
    assert(splitLoadResourceWaiters.empty());
    usedStorePorts = 0;
    usedLoadPorts = 0;
    completionBudget.used = assemblyBudget.used = 0;
    cachedL1DataResource = nullptr;
    ++widthServiceEpoch;
    _cacheBlocked = false;

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        thread[tid]->takeOverFrom();
    }
}

Tick
LSQ::nextCompletionDeadline() const
{
    // Assembly and width retries use the next legal LSQ observation;
    // an unacknowledged packet still belongs to the downstream owner.
    if (!splitLoadAssemblies.empty() || !translated.empty() ||
        !readyLoads.empty() || (!splitLoadResourceWaiters.empty() &&
         splitLoadResourceCount < splitLoadResourceCapacity))
        return curTick();
    Tick due = loadCompletions.empty() ? MaxTick : loadCompletions.front().ready;
    for (const auto &unit : thread)
        due = std::min(due, unit->nextWriteback());
    return due;
}

void
LSQ::deferTranslation(const DynInstPtr &inst)
{
    panic_if(inst->translationTicket, "Address already waiting for translation");
    inst->translationTicket = ++translationOrder;
}

void
LSQ::translationComplete(const DynInstPtr &inst)
{
    auto *request = inst->savedRequest;
    if (request && inst->isLoad() && !inst->isDataPrefetch() &&
        inst->getFault() == NoFault) {
        for (const auto &fragment : request->_reqs) {
            const auto facts = fragment->getExtension<TranslationMissExtension>();
            if (facts && facts->stlbMiss) {
                request->walkCompleted = curTick();
                break;
            }
        }
    }
    if (!inst->translationTicket)
        return;
    translated.push_back({inst, inst->translationTicket});
    cpu->wakePipeline();
}

void
LSQ::offerLoad(LSQRequest *request)
{
    if (request->queuedForRead)
        return;
    request->queuedForRead = true;
    readyLoads.push_back({request->instruction(), request});
    cpu->wakePipeline();
}

void
LSQ::cancelOffer(LSQRequest *request)
{
    auto match = [request](const LoadOffer &o) { return o.request == request; };
    std::erase_if(readyLoads, match);
    std::erase_if(blockedLoads, match);
    request->queuedForRead = false;
}

InstSeqNum
LSQ::oldestPendingLoad(ThreadID tid) const
{
    InstSeqNum oldest = std::numeric_limits<InstSeqNum>::max();
    for (auto *offers : {&readyLoads, &blockedLoads}) {
        for (auto &[inst, request] : *offers) {
            if (inst->threadNumber == tid && !inst->isSquashed() &&
                inst->savedRequest == request && !inst->isDataPrefetch() &&
                !inst->isAtomic() && !inst->isNonSpeculative())
                oldest = std::min(oldest, inst->seqNum);
        }
    }
    return oldest;
}

Tick
LSQ::nextService() const
{
    // A suspended thread can still own a committed store. A blocked
    // packet waits for recvReqRetry or a response, without polling.
    for (const auto &unit : thread) {
        if (unit->willWB() || (!activeThreads->empty() &&
                (unit->storeServicePending() || unit->preparePending())))
            return curTick();
    }
    return nextCompletionDeadline();
}

void
LSQ::accountWait(uint64_t cycles)
{
    thread[0]->sampleStoreOccupancy(cycles);
}

void
LSQ::serviceLoads()
{
    if (!splitLoadResourceWaiters.empty())
        serviceSplitWaiters();
    auto probe = [&](const LoadOffer &offer) {
        const auto &[inst, request] = offer;
        if (inst->savedRequest != request)
            return Admission::Skip;
        request->queuedForRead = false;
        if (inst->isSquashed() || request->isReleased())
            return Admission::Skip;
        if (!request->isMemAccessRequired()) {
            if (inst->getFault() != NoFault && !inst->isExecuted()) {
                inst->setExecuted();
                iewStage->instToCommit(inst);
            }
            return Admission::Skip;
        }
        if (request->retrying())
            iewStage->instQueue.recordCacheResume();
        request->sendPacketToCache();
        if (request->waitingForSplitResource())
            return Admission::Skip;
        return request->retrying() ? Admission::Retry : Admission::Grant;
    };
    auto accepted = [&](const LoadOffer &offer) {
        const auto &inst = offer.inst;
        if (offer.request->walkCompleted != MaxTick) {
            auto &stats = dcachePort.dcachePortStats;
            ++stats.walkReadGrants;
            stats.walkToGrantCycles += uint64_t(cpu->ticksToCycles(
                curTick() - offer.request->walkCompleted));
        }
        // A prefetch can retire after the last fragment is accepted.
        // Partial faults and HTM still require the response.
        if ((inst->isDataPrefetch() || inst->isInstPrefetch()) &&
            !inst->isExecuted() && !inst->inHtmTransactionalState() &&
            !offer.request->isPartialFault() && inst->getFault() == NoFault) {
            inst->setExecuted();
            iewStage->instToCommit(inst);
        }
        iewStage->activityThisCycle();
    };
    auto retry = [&](const LoadOffer &offer) {
        offer.request->queuedForRead = true;
        (cacheBlocked() ? blockedLoads : readyLoads).push_back(offer);
    };
    arbitrateLoads(readyLoads, loadRound, probe, accepted, retry);
}

void
LSQ::openPorts()
{
    usedLoadPorts = 0;
    usedStorePorts = 0;
    ++widthServiceEpoch;
}

void
LSQ::serviceReturns()
{
    for (auto &unit : thread)
        unit->deliverWritebacks(curTick());

    // Writebacks above may themselves offer a value. Even on an empty
    // return edge, occupancy is sampled once for every active thread.
    if (translated.empty() && splitLoadAssemblies.empty() &&
        (loadCompletions.empty() || loadCompletions.front().ready > curTick())) {
        for (ThreadID tid : *activeThreads)
            thread[tid]->sampleStoreOccupancy();
        return;
    }
    // A translation resumes an existing AGU grant. A stale ticket cannot
    // consume the continuation of a replacement request.
    std::sort(translated.begin(), translated.end(), [](const auto &a, const auto &b) {
        return a.inst->seqNum < b.inst->seqNum;
    });
    auto translation = translated.begin();
    auto hasTicket = [&] { return translation != translated.end(); };
    auto current = [&] {
        return translation->inst->translationTicket == translation->ticket &&
               !translation->inst->isSquashed();
    };
    auto resume = [&] {
        const auto &inst = translation++->inst;
        inst->translationTicket = 0;
        iewStage->instQueue.resumeTranslation(inst);
    };
    auto ignore = [&] { ++translation; };
    auto split = [&] { return !splitLoadAssemblies.empty(); };
    auto staleSplit = [&] {
        const auto &item = splitLoadAssemblies.front();
        return item.inst->isSquashed() || item.inst->savedRequest != item.request;
    };
    const Cycles cycle = cpu->curCycle();
    auto canAssemble = [&] { return assemblyBudget.available(cycle); };
    auto discard = [&] {
        auto item = std::move(splitLoadAssemblies.front());
        splitLoadAssemblies.pop_front();
        ++cpu->loadBlockedStats.modelSplitAssemblySquashed;
        thread[item.inst->threadNumber]->finishLoadResult(
            item.inst, item.request, nullptr);
    };
    auto assemble = [&] {
        assemblyBudget.grant(cycle);
        auto item = std::move(splitLoadAssemblies.front());
        splitLoadAssemblies.pop_front();
        ++cpu->loadBlockedStats.modelSplitAssemblyDispatched;
        enqueueLoadCompletion(item.inst, item.request, nullptr, false,
                              item.delay);
    };
    auto due = [&] {
        return !loadCompletions.empty() && loadCompletions.front().ready <= curTick();
    };
    auto stale = [&] {
        const auto &item = loadCompletions.front();
        return item.inst->isSquashed() ||
               item.inst->savedRequest != item.request;
    };
    auto credit = [&] { return completionBudget.available(cycle); };
    auto release = [&] {
        auto item = std::move(loadCompletions.front());
        loadCompletions.pop_front();
        thread[item.inst->threadNumber]->finishLoadResult(
            item.inst, item.request, item.forwarded.get());
    };
    auto withdraw = [&] {
        ++dcachePort.dcachePortStats.loadCompletionCancelled;
        release();
    };
    auto deliver = [&] {
        completionBudget.grant(cycle);
        auto &stats = dcachePort.dcachePortStats;
        ++stats.loadCompletionDelivered;
        release();
    };
    auto blocked = [&] { ++dcachePort.dcachePortStats.loadCompletionBlockedCycles; };
    while (hasTicket()) {
        if (current())
            resume();
        else
            ignore();
    }
    while (split()) {
        if (staleSplit())
            discard();
        else if (canAssemble())
            assemble();
        else
            break;
    }
    while (due()) {
        if (stale()) {
            withdraw();
        } else if (credit()) {
            deliver();
        } else {
            blocked();
            break;
        }
    }
    translated.clear();
    if (split() || due())
        iewStage->activityThisCycle();
    for (ThreadID tid : *activeThreads)
        thread[tid]->sampleStoreOccupancy();
}

unsigned
LSQ::demandLoadStages(ThreadID tid) const
{
    return thread.at(tid)->demandLoadStages();
}

bool
LSQ::hasDemandLoadOperandWait(ThreadID tid) const
{
    return thread.at(tid)->hasDemandLoadOperandWait();
}

bool
LSQ::cacheBlocked() const
{
    return _cacheBlocked;
}

void
LSQ::cacheBlocked(bool v)
{
    _cacheBlocked = v;
}

bool
LSQ::addressReadCreditAvailable() const
{
    // Include requests surviving a squash or thread suspension.
    unsigned outstanding = 0;
    for (const auto &unit : thread)
        outstanding += unit->outstandingAddressReads();
    return outstanding < addressWaitReadCredits;
}

bool
LSQ::cachePortAvailable(bool is_load, unsigned bytes)
{
    bool ret;
    if (is_load) {
        ret  = usedLoadPorts < cacheLoadPorts;
    } else {
        ret  = usedStorePorts < cacheStorePorts;
    }
    if (bytes) {
        // Mixed-width proxy, not a claim about SRAM bank geometry.
        ret &= l1DataResource()->widthAvailable(is_load, bytes,
                                                widthServiceEpoch,
                                                cpu->curCycle());
    }
    return ret;
}

void
LSQ::cachePortBusy(bool is_load, unsigned bytes)
{
    assert(cachePortAvailable(is_load, bytes));
    if (is_load) {
        usedLoadPorts++;
    } else {
        usedStorePorts++;
    }
    if (bytes)
        l1DataResource()->noteWidthAccess(is_load, bytes, widthServiceEpoch,
                                          cpu->curCycle());
}

L1DataAccessResource *
LSQ::l1DataResource()
{
    if (cachedL1DataResource)
        return cachedL1DataResource;
    fatal_if(!dcachePort.isConnected(),
             "L1 data service limits require a connected cache port");
    auto *peer = dynamic_cast<L1DataAccessPort *>(&dcachePort.getPeer());
    cachedL1DataResource = peer ? peer->l1DataAccess() : nullptr;
    if (!cachedL1DataResource) {
        // Non-Ruby ports use the local width budget.
        if (!localL1DataResource)
            localL1DataResource = std::make_unique<L1DataAccessBudget>();
        cachedL1DataResource = localL1DataResource.get();
    }
    return cachedL1DataResource;
}

bool
LSQ::loadBankAvailable(Addr addr)
{
    auto *resource = l1DataResource();
    const uint64_t cycle = resource->speculativeLookupEnabled() ?
        uint64_t(cpu->curCycle()) : widthServiceEpoch;
    return resource->bankAvailable(addr, cycle);
}

void
LSQ::noteLoadBank(Addr addr)
{
    auto *resource = l1DataResource();
    const uint64_t cycle = resource->speculativeLookupEnabled() ?
        uint64_t(cpu->curCycle()) : widthServiceEpoch;
    resource->noteBankAccess(addr, cycle);
}

void
LSQ::beginSpeculativeL1Lookup(const RequestPtr &request,
                              const DynInstPtr &inst, unsigned access_size)
{
    if (!inst->isLoad() || inst->isDataPrefetch() ||
        inst->isAtomic() || inst->isReadBarrier() || inst->isWriteBarrier() ||
        inst->inHtmTransactionalState() || !request->hasVaddr() ||
        !request->getSize() || (request->getFlags() & Request::NO_ACCESS) ||
        request->isPrefetch() || request->isLLSC() ||
        request->isLockedRMW() || request->isReadModifyWrite() ||
        request->isCacheMaintenance() || request->isLocalAccess() ||
        request->isUncacheable() || request->isStrictlyOrdered())
        return;
    auto *resource = l1DataResource();
    if (!resource->speculativeLookupEnabled()) return;
    const Tick ready = cpu->clockEdge(Cycles(1));
    auto lookup = resource->beginLookup(request->getVaddr(), ready,
        uint64_t(cpu->curCycle()), access_size, request->getSize(),
        inst->seqNum, true);
    if (!lookup) {
        // Retain the original operation width even when this fragment did
        // not start a speculative array read (e.g., a split 512-bit load).
        lookup = std::make_shared<L1IndexPreparation>(
            ready, (request->getVaddr() >> 6) & 0x3f);
        lookup->consumed = true;
    }
    lookup->accessBytes = access_size;
    request->setExtension(std::move(lookup));
}

bool
LSQ::usesSpeculativeL1Lookup()
{
    return l1DataResource()->speculativeLookupEnabled();
}

void
LSQ::insertLoad(const DynInstPtr &load_inst)
{
    ThreadID tid = load_inst->threadNumber;

    thread[tid]->insertLoad(load_inst);
}

void
LSQ::insertStore(const DynInstPtr &store_inst)
{
    ThreadID tid = store_inst->threadNumber;

    thread[tid]->insertStore(store_inst);
}

void
LSQ::insertStoreData(const DynInstPtr &inst)
{
    thread[inst->threadNumber]->insertStoreData(inst);
}

Fault
LSQ::writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size)
{
    return thread[inst->threadNumber]->writeStoreData(inst, data, size);
}

Fault
LSQ::executeLoad(const DynInstPtr &inst)
{
    ThreadID tid = inst->threadNumber;

    return thread[tid]->executeLoad(inst);
}

Fault
LSQ::executeStore(const DynInstPtr &inst)
{
    ThreadID tid = inst->threadNumber;

    return thread[tid]->executeStore(inst);
}

void
LSQ::commitLoads(InstSeqNum &youngest_inst, ThreadID tid)
{ thread.at(tid)->commitLoads(youngest_inst); }

void
LSQ::commitStores(InstSeqNum &youngest_inst, ThreadID tid)
{ thread.at(tid)->commitStores(youngest_inst); }

void
LSQ::writebackStores()
{
    for (ThreadID tid : *activeThreads)
        thread[tid]->writebackStores();
    if (activeThreads->size() == numThreads)
        return;

    // The last architectural instruction can suspend its context before
    // the final retirement credit, retry or NT timeout reaches the SQ.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        auto &unit = *thread[tid];
        if (unit.storeServicePending() &&
            std::find(activeThreads->begin(), activeThreads->end(), tid) ==
                activeThreads->end())
            unit.writebackStores();
    }
}

void
LSQ::squash(const InstSeqNum &squashed_num, ThreadID tid)
{ thread.at(tid)->squash(squashed_num); }

bool
LSQ::violation()
{
    /* Answers: Does Anybody Have a Violation?*/
    for (ThreadID tid : *activeThreads) {
        if (thread[tid]->violation()) {
            return true;
        }
    }

    return false;
}

bool
LSQ::violation(ThreadID tid)
{ return thread.at(tid)->violation(); }

DynInstPtr
LSQ::getMemDepViolator(ThreadID tid)
{ return thread.at(tid)->getMemDepViolator(); }

int
LSQ::getLoadHead(ThreadID tid)
{ return thread.at(tid)->getLoadHead(); }

InstSeqNum
LSQ::getLoadHeadSeqNum(ThreadID tid)
{ return thread.at(tid)->getLoadHeadSeqNum(); }

int
LSQ::getStoreHead(ThreadID tid)
{ return thread.at(tid)->getStoreHead(); }

InstSeqNum
LSQ::getStoreHeadSeqNum(ThreadID tid)
{ return thread.at(tid)->getStoreHeadSeqNum(); }

int
LSQ::getCount(ThreadID tid)
{ return thread.at(tid)->getCount(); }

int
LSQ::numLoads(ThreadID tid)
{ return thread.at(tid)->numLoads(); }

int
LSQ::numStores(ThreadID tid)
{ return thread.at(tid)->numStores(); }

int
LSQ::numHtmStarts(ThreadID tid) const
{
    if (tid == InvalidThreadID)
        return 0;
    else
        return thread[tid]->numHtmStarts();
}
int
LSQ::numHtmStops(ThreadID tid) const
{
    if (tid == InvalidThreadID)
        return 0;
    else
        return thread[tid]->numHtmStops();
}

void
LSQ::resetHtmStartsStops(ThreadID tid)
{
    if (tid != InvalidThreadID) {
        thread[tid]->resetHtmStartsStops();
    }
}

uint64_t
LSQ::getLatestHtmUid(ThreadID tid) const
{
    if (tid == InvalidThreadID)
        return 0;
    else
        return thread[tid]->getLatestHtmUid();
}

void
LSQ::setLastRetiredHtmUid(ThreadID tid, uint64_t htmUid)
{
    if (tid != InvalidThreadID) {
        thread[tid]->setLastRetiredHtmUid(htmUid);
    }
}

void
LSQ::recvReqRetry()
{
    cacheBlocked(false);
    readyLoads.insert(readyLoads.end(), blockedLoads.begin(), blockedLoads.end());
    blockedLoads.clear();
    cpu->wakePipeline();

    for (auto &unit : thread)
        unit->recvRetry();
    finishDrainCallback();
}

void
LSQ::finishDrainCallback()
{
    // A final reply can be the only remaining work after the CPU went idle.
    if (cpu->drainState() == DrainState::Draining)
        cpu->wakeCPU();
}

void
LSQ::completeDataAccess(PacketPtr pkt)
{
    LSQRequest *request = dynamic_cast<LSQRequest*>(pkt->senderState);
    thread[cpu->contextToThread(request->contextId())]->completeDataAccess(
        pkt);
}

bool
LSQ::usesLoadCompletion(const DynInstPtr &inst, const RequestPtr &req) const
{
    return completionBudget.width && inst && req && inst->isLoad() &&
        !inst->isAtomic() && !inst->isDataPrefetch() &&
        !inst->isReadBarrier() && !inst->isWriteBarrier() &&
        !inst->inHtmTransactionalState() && inst->fault == NoFault &&
        !req->isLLSC() && !req->isReadModifyWrite() && !req->isAcquire() &&
        !req->isLocalAccess() && !req->isUncacheable() &&
        !req->isStrictlyOrdered() && !req->isCacheMaintenance() &&
        !req->isMemMgmt() && !(req->getFlags() & Request::NO_ACCESS);
}

void
LSQ::noteAcceptedLoad(const DynInstPtr &inst, const RequestPtr &request)
{
    if (iewStage->instQueue.predictsLoadWakeup() &&
        usesLoadCompletion(inst, request))
        iewStage->instQueue.predictLoadWakeup(inst, request);
}

bool
LSQ::acquireSplitLoadResource(LSQRequest *request)
{
    auto unlimited = [&] { return !splitLoadResourceCapacity; };
    auto held = [&] { return request->splitReservation.has_value(); };
    auto acquire = [&] { request->splitReservation.emplace().mustIssue(); };
    auto free = [&] { return splitLoadResourceCount < splitLoadResourceCapacity; };
    auto grant = [&] { grantSplitLoad(request); };
    auto wait = [&] {
        const auto position = std::upper_bound(splitLoadResourceWaiters.begin(),
            splitLoadResourceWaiters.end(), request->instruction()->seqNum,
            [](auto seq, auto *other) {
                return seq < other->instruction()->seqNum;
            });
        splitLoadResourceWaiters.insert(position, request);
        ++cpu->loadBlockedStats.modelSplitResourceRejected;
    };
    if (!unlimited() && !held()) {
        acquire();
        if (free())
            grant();
        else
            wait();
    }
    return !request->waitingForSplitResource();
}

void
LSQ::grantSplitLoad(LSQRequest *request)
{
    panic_if(splitLoadResourceCount >= splitLoadResourceCapacity ||
             !request->waitingForSplitResource(), "Invalid split load grant");
    request->splitReservation->granted();
    ++splitLoadResourceCount;
    ++cpu->loadBlockedStats.modelSplitResourceAcquired;
}

void
LSQ::releaseSplitLoadResource(LSQRequest *request)
{
    if (!request->splitReservation)
        return;
    panic_if(!splitLoadResourceCount || !request->splitReservation->done(),
             "Split load release without a live reservation");
    request->splitReservation.reset();
    --splitLoadResourceCount;
    ++cpu->loadBlockedStats.modelSplitResourceReleased;
    if (!splitLoadResourceWaiters.empty())
        cpu->wakePipeline();
}

void
LSQ::serviceSplitWaiters()
{
    // Release callbacks make capacity visible. Only the next load arbitration
    // awards it, giving the oldest retained waiter priority over new offers.
    LSQRequest *request = nullptr;
    auto available = [&] {
        return !splitLoadResourceWaiters.empty() &&
               splitLoadResourceCount < splitLoadResourceCapacity;
    };
    auto take = [&] {
        request = splitLoadResourceWaiters.front();
        splitLoadResourceWaiters.pop_front();
        assert(request->waitingForSplitResource());
    };
    auto stale = [&] {
        const auto &inst = request->instruction();
        return inst->isSquashed() || inst->savedRequest != request;
    };
    auto cancel = [&] {
        request->splitReservation->cancel();
        request->splitReservation.reset();
    };
    auto grant = [&] {
        grantSplitLoad(request);
        offerLoad(request);
        iewStage->activityThisCycle();
    };
    while (available()) {
        take();
        if (stale())
            cancel();
        else
            grant();
    }
}

void
LSQ::cancelSplitLoadWait(LSQRequest *request)
{
    assert(request->waitingForSplitResource());
    const auto found = std::find(splitLoadResourceWaiters.begin(),
                                 splitLoadResourceWaiters.end(), request);
    panic_if(found == splitLoadResourceWaiters.end(),
             "Lost split load resource waiter");
    splitLoadResourceWaiters.erase(found);
    request->splitReservation->cancel();
    request->splitReservation.reset();
}

void
LSQ::enqueueSplitLoadAssembly(const DynInstPtr &inst, LSQRequest *request,
                              Cycles delay)
{
    assert(assemblyBudget.width && completionBudget.width && inst && request);
    // Replies only offer work. Two replies on one edge must not acquire
    // assembly or result width in EventQueue callback order.
    const auto at = std::upper_bound(splitLoadAssemblies.begin(),
        splitLoadAssemblies.end(), inst->seqNum,
        [](auto seq, const auto &item) { return seq < item.inst->seqNum; });
    splitLoadAssemblies.insert(at, {inst, request, delay});
    ++cpu->loadBlockedStats.modelSplitAssemblyQueued;
    cpu->wakeCPU();
    iewStage->activityThisCycle();
}

void
LSQ::enqueueLoadCompletion(const DynInstPtr &inst, LSQRequest *request,
                           std::unique_ptr<Packet> forwarded, bool response,
                           Cycles delay)
{
    assert(completionBudget.width && inst && request);
    auto &stats = dcachePort.dcachePortStats;
    ++stats.loadCompletionQueued;
    // Observe the offer here. Grants always run before IQ selection,
    // including a late response deferred to the next edge.
    if (response && delay == Cycles(0)) {
        if (cpu->iqSelectionFinishedThisTick())
            ++stats.loadCompletionAfterSelection;
        else
            ++stats.loadCompletionBeforeSelection;
    }
    const auto edge = cpu->clockEdge(delay);
    LoadCompletion item{edge, inst->seqNum, inst, request, std::move(forwarded)};
    const auto earlier = [](const LoadCompletion &a, const LoadCompletion &b) {
        return a.ready < b.ready ||
            (a.ready == b.ready && a.sequence < b.sequence);
    };
    if (loadCompletions.empty() || !earlier(item, loadCompletions.back())) {
        loadCompletions.push_back(std::move(item));
    } else {
        const auto position = std::upper_bound(loadCompletions.begin(),
            loadCompletions.end(), item, earlier);
        loadCompletions.insert(position, std::move(item));
    }
    if (nextCompletionDeadline() <= curTick()) {
        cpu->wakeCPU();
        iewStage->activityThisCycle();
    } else {
        cpu->refreshPipelineWake();
    }
}

bool
LSQ::recvTimingResp(PacketPtr pkt)
{
    if (pkt->isError())
        DPRINTF(LSQ, "Got error packet back for address: %#X\n",
                pkt->getAddr());

    if (auto *state = dynamic_cast<StoreBufferSenderState*>(pkt->senderState)) {
        thread.at(state->threadId)->completeStoreBufferWrite(state->entryId);
        delete pkt->popSenderState();
        delete pkt;
        if (waitingForStaleTranslation)
            checkStaleTranslations();
        return true;
    }

    LSQRequest *request = dynamic_cast<LSQRequest*>(pkt->senderState);
    if (!request) {
        auto *state = dynamic_cast<AddressWaitSenderState *>(pkt->senderState);
        panic_if(!state, "Got packet back with unknown sender state\n");
        // No operand or LQ pointer is attached. Still honor any invalidate
        // in the reply and discharge the cache and translation obligations.
        if (pkt->isInvalidate()) {
            for (const auto &unit : thread)
                unit->checkSnoop(pkt);
        }
        thread.at(state->threadId)->completeAddressWaitRead();
        delete pkt->popSenderState();
        delete pkt;
        if (waitingForStaleTranslation)
            checkStaleTranslations();
        finishDrainCallback();
        return true;
    }
    if (pkt->req) {
        if (const auto observation = pkt->req->getExtension<DemandMissObservation>()) {
            if (observation->isActive()) {
                ++cpu->cycleActivityStats.completedDemandPackets;
                if (request->instruction()->isSquashed())
                    ++cpu->cycleActivityStats.squashedDemandResponses;
            }
            observation->finish();
        }
    }

    thread[cpu->contextToThread(request->contextId())]->recvTimingResp(pkt);

    if (pkt->isInvalidate()) {
        // This response also contains an invalidate; e.g. this can be the case
        // if cmd is ReadRespWithInvalidate.
        //
        // The calling order between completeDataAccess and checkSnoop matters.
        // By calling checkSnoop after completeDataAccess, we ensure that the
        // fault set by checkSnoop is not lost. Calling writeback (more
        // specifically inst->completeAcc) in completeDataAccess overwrites
        // fault, and in case this instruction requires squashing (as
        // determined by checkSnoop), the ReExec fault set by checkSnoop would
        // be lost otherwise.

        DPRINTF(LSQ, "received invalidation with response for addr:%#x\n",
                pkt->getAddr());

        for (ThreadID tid = 0; tid < numThreads; tid++) {
            thread[tid]->checkSnoop(pkt);
        }
    }
    // Update the LSQRequest state (this may delete the request)
    request->packetReplied();

    if (waitingForStaleTranslation) {
        checkStaleTranslations();
    }

    return true;
}

void
LSQ::recvTimingSnoopReq(PacketPtr pkt)
{
    DPRINTF(LSQ, "received pkt for addr:%#x %s\n", pkt->getAddr(),
            pkt->cmdString());

    // must be a snoop
    if (pkt->isInvalidate()) {
        DPRINTF(LSQ, "received invalidation for addr:%#x\n",
                pkt->getAddr());
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            thread[tid]->checkSnoop(pkt);
        }
    } else if (pkt->req && pkt->req->isTlbiExtSync()) {
        DPRINTF(LSQ, "received TLBI Ext Sync\n");
        assert(!waitingForStaleTranslation);

        waitingForStaleTranslation = true;
        staleTranslationWaitTxnId = pkt->req->getExtraData();

        for (auto& unit : thread) {
            unit->startStaleTranslationFlush();
        }

        // In case no units have pending ops, just go ahead
        checkStaleTranslations();
    }
}

int
LSQ::getCount()
{
    unsigned total = 0;

    for (ThreadID tid : *activeThreads) {
        total += getCount(tid);
    }

    return total;
}

int
LSQ::numLoads()
{
    unsigned total = 0;

    for (ThreadID tid : *activeThreads) {
        total += numLoads(tid);
    }

    return total;
}

int
LSQ::numStores()
{
    unsigned total = 0;

    for (ThreadID tid : *activeThreads) {
        total += thread[tid]->numStores();
    }

    return total;
}

unsigned
LSQ::numFreeLoadEntries()
{
    unsigned total = 0;

    for (ThreadID tid : *activeThreads) {
        total += thread[tid]->numFreeLoadEntries();
    }

    return total;
}

unsigned
LSQ::numFreeStoreEntries()
{
    unsigned total = 0;

    for (ThreadID tid : *activeThreads) {
        total += thread[tid]->numFreeStoreEntries();
    }

    return total;
}

unsigned
LSQ::numFreeLoadEntries(ThreadID tid)
{ return thread[tid]->numFreeLoadEntries(); }

unsigned
LSQ::numFreeStoreEntries(ThreadID tid)
{ return thread[tid]->numFreeStoreEntries(); }

bool
LSQ::isFull()
{
    for (ThreadID tid : *activeThreads) {
        if (!(thread[tid]->lqFull() || thread[tid]->sqFull())) {
            return false;
        }
    }

    return true;
}

bool
LSQ::isFull(ThreadID tid)
{
    //@todo: Change to Calculate All Entries for
    //Dynamic Policy
    if (lsqPolicy == SMTQueuePolicy::Dynamic)
        return isFull();
    else
        return thread[tid]->lqFull() || thread[tid]->sqFull();
}

bool
LSQ::isEmpty() const
{
    return lqEmpty() && sqEmpty();
}

bool
LSQ::lqEmpty() const
{
    for (ThreadID tid : *activeThreads) {
        if (!thread[tid]->lqEmpty()) {
            return false;
        }
    }

    return true;
}

bool
LSQ::sqEmpty() const
{
    for (ThreadID tid : *activeThreads) {
        if (!thread[tid]->sqEmpty()) {
            return false;
        }
    }

    return true;
}

bool
LSQ::lqFull()
{
    for (ThreadID tid : *activeThreads) {
        if (!thread[tid]->lqFull()) {
            return false;
        }
    }

    return true;
}

bool
LSQ::lqFull(ThreadID tid)
{
    //@todo: Change to Calculate All Entries for
    //Dynamic Policy
    if (lsqPolicy == SMTQueuePolicy::Dynamic)
        return lqFull();
    else
        return thread[tid]->lqFull();
}

bool
LSQ::sqFull()
{
    for (ThreadID tid : *activeThreads) {
        if (!sqFull(tid))
            return false;
    }

    return true;
}

bool
LSQ::sqFull(ThreadID tid)
{
     //@todo: Change to Calculate All Entries for
    //Dynamic Policy
    if (lsqPolicy == SMTQueuePolicy::Dynamic)
        return sqFull();
    else
        return thread[tid]->sqFull();
}

bool
LSQ::hasStoresToWB()
{
    for (ThreadID tid : *activeThreads) {
        if (hasStoresToWB(tid))
            return true;
    }

    return false;
}

bool
LSQ::hasStoresToWB(ThreadID tid)
{ return thread.at(tid)->hasStoresToWB(); }

bool
LSQ::waitForStoreDrain(ThreadID tid, bool fence, bool allowBuffered)
{
    return thread.at(tid)->waitForStoreDrain(fence, allowBuffered);
}

bool
LSQ::hasPendingCodeWrite(ThreadID tid, Addr physical_block)
{
    return thread.at(tid)->hasPendingCodeWrite(physical_block);
}

int
LSQ::numStoresToWB(ThreadID tid)
{ return thread.at(tid)->numStoresToWB(); }

bool
LSQ::willWB()
{
    if (nextCompletionDeadline() <= curTick())
        return true;
    for (ThreadID tid : *activeThreads) {
        if (willWB(tid))
            return true;
    }

    return false;
}

bool
LSQ::willWB(ThreadID tid)
{ return thread.at(tid)->willWB(); }

void
LSQ::dumpInsts() const
{
    for (ThreadID tid : *activeThreads) {
        thread[tid]->dumpInsts();
    }
}

void
LSQ::dumpInsts(ThreadID tid) const
{ thread.at(tid)->dumpInsts(); }

Fault
LSQ::pushRequest(const DynInstPtr& inst, bool isLoad, uint8_t *data,
        unsigned int size, Addr addr, Request::Flags flags, uint64_t *res,
        AtomicOpFunctorPtr amo_op, const std::vector<bool>& byte_enable)
{
    // This comming request can be either load, store or atomic.
    // Atomic request has a corresponding pointer to its atomic memory
    // operation
    [[maybe_unused]] bool isAtomic = !isLoad && amo_op;

    ThreadID tid = cpu->contextToThread(inst->contextId());
    auto cacheLineSize = cpu->cacheLineSize();
    bool needs_burst = transferNeedsBurst(addr, size, cacheLineSize);
    LSQRequest* request = nullptr;

    // Atomic requests that access data across cache line boundary are
    // currently not allowed since the cache does not guarantee corresponding
    // atomic memory operations to be executed atomically across a cache line.
    // For ISAs such as x86 that supports cross-cache-line atomic instructions,
    // the cache needs to be modified to perform atomic update to both cache
    // lines. For now, such cross-line update is not supported.
    assert(!isAtomic || (isAtomic && !needs_burst));

    const bool htm_cmd = isLoad && (flags & Request::HTM_CMD);
    const bool tlbi_cmd = isLoad && (flags & Request::TLBI_CMD);

    if (inst->translationStarted()) {
        request = inst->savedRequest;
        assert(request);
    } else {
        // A new execution attempt must not inherit an earlier translation.
        inst->functionalTranslations.clear();
        if (htm_cmd || tlbi_cmd) {
            assert(addr == 0x0lu);
            assert(size == 8);
            request =
                new UnsquashableDirectRequest(thread[tid].get(), inst, flags);
        } else if (needs_burst) {
            request = new SplitDataRequest(thread[tid].get(), inst, isLoad,
                                           addr, size, flags, data, res);
        } else {
            request = new SingleDataRequest(thread[tid].get(), inst, isLoad,
                                            addr, size, flags, data, res,
                                            std::move(amo_op));
        }
        assert(request);
        request->_byteEnable = byte_enable;
        inst->setRequest();
        request->taskId(cpu->taskId());

        // There might be fault from a previous execution attempt if this is
        // a strictly ordered load
        inst->getFault() = NoFault;

        // The effective virtual address exists before translation starts.
        // Ordinary LSU retries reuse this request.
        if (isLoad)
            thread[tid]->beginLoadObservation(inst);
        const bool prepare_l1_index = isLoad &&
            inst->isLoad() && !inst->isDataPrefetch() && !inst->isAtomic() &&
            !inst->isReadBarrier() && !inst->isWriteBarrier() &&
            !inst->inHtmTransactionalState();
        const Tick index_ready = cpu->clockEdge(Cycles(1));
        request->initiateTranslation();
        if (prepare_l1_index &&
            !l1DataResource()->speculativeLookupEnabled()) {
            // Every split fragment has its own virtual address and request.
            // Starting this preparation never issues a cache transaction.
            for (const auto &fragment : request->_reqs) {
                if (fragment->hasVaddr()) {
                    const Addr index = (fragment->getVaddr() >> 6) & 0x3f;
                    fragment->setExtension(std::make_shared<L1IndexPreparation>(
                        index_ready, index));
                }
            }
        }
    }

    /* This is the place were instructions get the effAddr. */
    if (request->isTranslationComplete()) {
        if (request->isMemAccessRequired()) {
            inst->effAddr = request->getVaddr();
            inst->effSize = size;
            inst->effAddrValid(true);

            // Preserve physical ranges before forwarding or retirement can
            // release the request that owns its byte-enable information.
            if (isLoad && !request->retrying())
                thread[tid]->refreshLoadCoverage(inst);

            if (cpu->checker) {
                inst->reqToVerify = std::make_shared<Request>(*request->req());
            }
            Fault fault;
            if (isLoad)
                fault = read(request, inst->lqIdx);
            else
                fault = write(request, data, inst->sqIdx);
            // inst->getFault() may have the first-fault of a
            // multi-access split request at this point.
            // Overwrite that only if we got another type of fault
            // (e.g. re-exec).
            if (fault != NoFault)
                inst->getFault() = fault;
        } else {
            inst->setMemAccPredicate(false);
            if (isLoad) {
                inst->setExecuted();
            } else {
                if (inst->sqIdx >= 0) {
                    thread[tid]->storeQueue[inst->sqIdx].setRequest(nullptr);
                }
                request->discard();
                inst->clearRequest();
            }
        }
    }

    if (inst->traceData)
        inst->traceData->setMem(addr, size, flags);

    return inst->getFault();
}

bool
LSQRequest::physicalLineMasks(PhysicalLineCoverage::Lines &lines) const
{
    if (!isTranslationComplete() || _hasStaleTranslation ||
        _inst->fault != NoFault || _reqs.empty())
        return false;

    lines.clear();
    for (const auto &req : _reqs) {
        if (!req->hasVaddr() || !req->hasPaddr() || req->getVaddr() < _addr)
            return false;
        const Addr offset = req->getVaddr() - _addr;
        if (offset > _size || req->getSize() > _size - offset)
            return false;

        unsigned byte = 0;
        while (byte < req->getSize()) {
            const Addr pa = req->getPaddr() + byte;
            const Addr line = pa & ~Addr(63);
            const unsigned start = pa & 63;
            const unsigned count = std::min(64 - start, req->getSize() - byte);
            uint64_t mask = 0;
            if (_byteEnable.empty()) {
                mask = (~uint64_t(0) >> (64 - count)) << start;
            } else {
                for (unsigned i = 0; i < count; ++i)
                    if (_byteEnable.at(offset + byte + i))
                        mask |= uint64_t(1) << (start + i);
            }
            byte += count;
            if (!mask)
                continue;

            auto slot = std::lower_bound(lines.begin(), lines.end(), line,
                [](const auto &entry, Addr addr) { return entry.line < addr; });
            if (slot != lines.end() && slot->line == line)
                slot->bytes |= mask;
            else
                lines.insert(slot, {line, mask});
        }
    }
    return true;
}

void
LSQRequest::beginTranslation()
{
    if (_reqs.empty()) {
        _inst->setMemAccPredicate(false);
        return;
    }
    for (auto &fragment : _reqs) {
        fragment->setReqInstSeqNum(_inst->seqNum);
        fragment->taskId(_taskId);
    }

    // Reserve all callbacks before the first translateTiming. A hit may
    // finish synchronously while other fragments have not even started.
    const uint32_t count = _reqs.size();
    numInTranslationFragments = count;
    progress.translate();
    _inst->translationStarted(true);
    _inst->savedRequest = this;
    for (uint32_t i = 0; i < count; ++i)
        sendFragmentToTranslation(i);
}

bool
LSQRequest::finishTranslationFragment()
{
    assert(numInTranslationFragments);
    if (--numInTranslationFragments)
        return false;
    if (isReleased()) {
        finishDetached();
        return false;
    }
    return !_inst->isSquashed() && _inst->savedRequest == this;
}

void
SingleDataRequest::finish(const Fault &fault, const RequestPtr &request,
                          gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    assert(request == req());
    if (!finishTranslationFragment())
        return;

    _inst->strictlyOrdered(request->isStrictlyOrdered());
    if (fault == NoFault) {
        appendFunctionalTranslation(request, _inst->functionalTranslations);
        _inst->physEffAddr = request->getPaddr();
        _inst->memReqFlags = request->getFlags();
        if (request->isCondSwap()) {
            assert(_res);
            request->setExtraData(*_res);
        }
        progress.translated();
    } else {
        progress.fault();
    }
    _inst->fault = fault;
    _inst->translationCompleted(true);
    _port.translationComplete(_inst);
}

void
SplitDataRequest::finish(const Fault &fault, const RequestPtr &fragment,
                         gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    const auto pos = std::find(_reqs.begin(), _reqs.end(), fragment);
    panic_if(pos == _reqs.end(), "Unexpected split translation response");
    _fault[pos - _reqs.begin()] = fault;
    if (!finishTranslationFragment())
        return;

    // Select the first fault in virtual order regardless of callback
    // order. A later successful fragment cannot change the prefix flags.
    while (translatedPrefix < _reqs.size() &&
           _fault[translatedPrefix] == NoFault) {
        _mainReq->setFlags(_reqs[translatedPrefix]->getFlags());
        ++translatedPrefix;
    }
    replaceFunctionalTranslationPrefix(_reqs, translatedPrefix,
                                       _inst->functionalTranslations);
    _inst->strictlyOrdered(_mainReq->isStrictlyOrdered());
    const bool full = translatedPrefix == _reqs.size();
    if (translatedPrefix) {
        _inst->physEffAddr = req()->getPaddr();
        _inst->memReqFlags = _mainReq->getFlags();
    }
    if (full) {
        if (_mainReq->isCondSwap()) {
            assert(_res);
            _mainReq->setExtraData(*_res);
        }
        _port.noteSplitTranslation(_reqs);
    }
    // Only a read may issue the successful prefix. A store cannot
    // publish a partial value when translation of its tail failed.
    if (full || (isLoad() && translatedPrefix))
        progress.translated();
    else
        progress.fault();
    _inst->fault = full ? NoFault : _fault[translatedPrefix];
    _inst->translationCompleted(true);
    _port.translationComplete(_inst);
}

void
SingleDataRequest::initiateTranslation()
{
    assert(_reqs.empty());
    addReq(_addr, _size, _byteEnable);
    beginTranslation();
}

PacketPtr
SplitDataRequest::mainPacket()
{
    return _mainPacket;
}

void
SplitDataRequest::initiateTranslation()
{
    auto cacheLineSize = _port.cacheLineSize();
    Addr base_addr = _addr;
    Addr next_addr = addrBlockAlign(_addr + cacheLineSize, cacheLineSize);
    Addr final_addr = addrBlockAlign(_addr + _size, cacheLineSize);
    uint32_t size_so_far = 0;

    _mainReq = std::make_shared<Request>(base_addr,
                _size, _flags, _inst->requestorId(),
                _inst->pcState().instAddr(), _inst->contextId());
    _mainReq->setReqInstSeqNum(_inst->seqNum);
    _mainReq->setByteEnable(_byteEnable);

    // Paddr is not used in _mainReq. However, we will accumulate the flags
    // from the sub requests into _mainReq by calling setFlags() in finish().
    // setFlags() assumes that paddr is set so flip the paddr valid bit here to
    // avoid a potential assert in setFlags() when we call it from  finish().
    _mainReq->setPaddr(0);

    /* Get the pre-fix, possibly unaligned. */
    auto it_start = _byteEnable.begin();
    auto it_end = _byteEnable.begin() + (next_addr - base_addr);
    addReq(base_addr, next_addr - base_addr,
                     std::vector<bool>(it_start, it_end));
    size_so_far = next_addr - base_addr;

    /* We are block aligned now, reading whole blocks. */
    base_addr = next_addr;
    while (base_addr != final_addr) {
        auto it_start = _byteEnable.begin() + size_so_far;
        auto it_end = _byteEnable.begin() + size_so_far + cacheLineSize;
        addReq(base_addr, cacheLineSize,
                         std::vector<bool>(it_start, it_end));
        size_so_far += cacheLineSize;
        base_addr += cacheLineSize;
    }

    /* Deal with the tail. */
    if (size_so_far < _size) {
        auto it_start = _byteEnable.begin() + size_so_far;
        auto it_end = _byteEnable.end();
        addReq(base_addr, _size - size_so_far,
                         std::vector<bool>(it_start, it_end));
    }

    _fault.resize(_reqs.size());
    beginTranslation();
}

LSQRequest::LSQRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad)
    : _port(*port),
      _inst(inst),
      _data(nullptr),
      _res(nullptr),
      _addr(0),
      _size(0),
      _flags(0),
      _amo_op(nullptr),
      _hasStaleTranslation(false)
{
    flags.set(Flag::IsLoad, isLoad);
    // A prefetch has no destination register, so keep it off the load
    // writeback path. HTM prefetches are excluded: their response may
    // signal a transaction abort handled in completeDataAccess().
    flags.set(Flag::WriteBackToRegister,
              _inst->isStoreConditional() || _inst->isAtomic() ||
                  (_inst->isLoad() &&
                   !((_inst->isDataPrefetch() || _inst->isInstPrefetch()) &&
                     !_inst->inHtmTransactionalState())));
    flags.set(Flag::IsAtomic, _inst->isAtomic());
    install();
}

LSQRequest::LSQRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad,
                       const Addr &addr, const uint32_t &size,
                       const Request::Flags &flags_, PacketDataPtr data,
                       uint64_t *res, AtomicOpFunctorPtr amo_op,
                       bool stale_translation)
    : _port(*port),
      _inst(inst),
      _data(data),
      _res(res),
      _addr(addr),
      _size(size),
      _flags(flags_),
      _amo_op(std::move(amo_op)),
      _hasStaleTranslation(stale_translation)
{
    flags.set(Flag::IsLoad, isLoad);
    // See the comment on WriteBackToRegister in the constructor above.
    flags.set(Flag::WriteBackToRegister,
              _inst->isStoreConditional() || _inst->isAtomic() ||
                  (_inst->isLoad() &&
                   !((_inst->isDataPrefetch() || _inst->isInstPrefetch()) &&
                     !_inst->inHtmTransactionalState())));
    flags.set(Flag::IsAtomic, _inst->isAtomic());
    install();
}

void
LSQRequest::markDelayed()
{
    _inst->dataTlbMissObserved(true);
}

void
LSQRequest::install()
{
    if (isLoad()) {
        _port.loadQueue[_inst->lqIdx].setRequest(this);
        if (!_inst->isDataPrefetch())
            _port.watchDemandLoad(this);
    } else {
        // Store, StoreConditional, and Atomic requests are pushed
        // to this storeQueue
        _port.storeQueue[_inst->sqIdx].setRequest(this);
    }
}

bool
LSQRequest::squashed() const
{ return _inst->isSquashed(); }

void
LSQRequest::addReq(Addr addr, unsigned size,
                   const std::vector<bool> &byte_enable)
{
    unsigned inactive_tail_size = inactiveTailSize(byte_enable.begin(),
                                                   byte_enable.end());

    if (inactive_tail_size != byte_enable.size()) {
        auto req = new Request(
                addr, size-inactive_tail_size, _flags, _inst->requestorId(),
                _inst->pcState().instAddr(), _inst->contextId(),
                std::move(_amo_op));

        req->setByteEnable(
                std::vector<bool>(byte_enable.begin(),
                                  byte_enable.end()-inactive_tail_size));

        /* If the request is marked as NO_ACCESS, setup a local access */
        if (_flags.isSet(Request::NO_ACCESS)) {
            req->setLocalAccessor(
                [this, req](gem5::ThreadContext *tc, PacketPtr pkt) -> Cycles
                {
                    if ((req->isHTMStart() || req->isHTMCommit())) {
                        auto& inst = this->instruction();
                        assert(inst->inHtmTransactionalState());
                        pkt->setHtmTransactional(
                            inst->getHtmTransactionUid());
                    }
                    return Cycles(1);
                }
            );
        }

        _reqs.emplace_back(req);
    }
}

LSQRequest::~LSQRequest()
{
    assert(!isAnyOutstandingRequest());
    if (demandPosition)
        _port.forgetDemandLoad(this);
    if (_inst->savedRequest == this)
        _inst->savedRequest = nullptr;

    for (auto r: _packets)
        delete r;
};

void
LSQRequest::release()
{
    assert(!isReleased());
    if (queuedForRead)
        _port.getLSQ()->cancelOffer(this);
    if (demandPosition)
        _port.forgetDemandLoad(this);
    if (splitReservation)
        releaseSplitResource();
    if (!isAnyOutstandingRequest()) {
        if (_hasStaleTranslation) {
            _hasStaleTranslation = false;
            _port.getLSQ()->checkStaleTranslations();
        }
        delete this;
        return;
    }
    progress.detach();
    auto *lsq = _port.getLSQ();
    ++lsq->detachedRequests;
    if (_hasStaleTranslation)
        ++lsq->detachedStaleRequests;
}

void
LSQRequest::finishDetached()
{
    assert(isReleased());
    if (isAnyOutstandingRequest())
        return;
    auto *lsq = _port.getLSQ();
    assert(lsq->detachedRequests);
    --lsq->detachedRequests;
    if (_hasStaleTranslation) {
        assert(lsq->detachedStaleRequests);
        --lsq->detachedStaleRequests;
        lsq->checkStaleTranslations();
    }
    lsq->finishDrainCallback();
    delete this;
}

void
LSQRequest::releaseSplitResource()
{
    // Cancellation releases the candidate resource even when already-issued
    // packets or a delayed callback still need to drain.
    auto *lsq = _port.getLSQ();
    if (waitingForSplitResource()) {
        lsq->cancelSplitLoadWait(this);
    } else {
        ++lsq->cpu->loadBlockedStats.modelSplitResourceCancelled;
        lsq->releaseSplitLoadResource(this);
    }
}

ContextID
LSQRequest::contextId() const
{
    return _inst->contextId();
}

void
LSQRequest::sendFragmentToTranslation(int i)
{
    // Translation may synchronously finish and release its LSQRequest.
    // Keep only the fragment alive across the callback.
    const auto fragment = req(i);
    if (isLoad())
        _port.getLSQ()->beginSpeculativeL1Lookup(fragment, _inst, _size);
    _port.getMMUPtr()->translateTiming(fragment, _inst->thread->getTC(),
            this, isLoad() ? BaseMMU::Read : BaseMMU::Write);
    // Keep an in-flight probe only when the MMU has found an STLB hit.
    // A discarded probe still used its original array service.
    if (!fragment->hasPaddr()) {
        if (auto lookup = fragment->getExtension<L1IndexPreparation>();
            lookup && lookup->speculative && !lookup->retainedAcrossStlbHit) {
            lookup->invalidate();
        }
    }
}

void
LSQRequest::markAsStaleTranslation()
{
    if (progress.started() && !isComplete() && !isReleased() &&
        (!progress.faulted() || outstandingPackets()))
        _hasStaleTranslation = true;

    DPRINTF(LSQ, "%s [sn:%llu] isBlocking:%d\n",
            name(), _inst->seqNum, _hasStaleTranslation);
}

void
LSQRequest::completeLocalAccess()
{
    assert(!isAnyOutstandingRequest());
    progress.localComplete();
    if (_hasStaleTranslation) {
        // Forwarding and local service have no cache reply to trigger this.
        _hasStaleTranslation = false;
        _port.getLSQ()->checkStaleTranslations();
    }
}

bool
SingleDataRequest::recvTimingResp(PacketPtr pkt)
{
    assert(outstandingPackets() == 1);
    progress.received();
    assert(pkt == _packets.front());
    _hasStaleTranslation = false;
    _port.completeDataAccess(pkt);
    return true;
}

bool
SplitDataRequest::recvTimingResp(PacketPtr pkt)
{
    assert(outstandingPackets());
    assert(std::find(_packets.begin(), _packets.end(), pkt) != _packets.end());
    if (packets.lastResponse(_packets.size())) {
        progress.received();
        // The synthetic split main response did not traverse Ruby. Aggregate
        // response facts from every physical fragment onto its Request so the
        // O3 completion observer sees the complete line population.
        auto aggregate = std::make_shared<TaoTraceRubyResponseExtension>();
        // sendPacketToCache() closes issuance only after all fragments have
        // been accepted. Preserve that identity-wide state when replacing the
        // main extension with the fragment aggregate; otherwise a completed
        // split access has admissions == responses but appears permanently
        // open when it is imported at a measurement/target boundary.
        if (const auto main =
                _mainReq->getExtension<TaoTraceRubyResponseExtension>()) {
            aggregate->merge(*main);
        }
        for (const auto &request : _reqs) {
            auto fragment =
                request->getExtension<TaoTraceRubyResponseExtension>();
            if (fragment) aggregate->merge(*fragment);
        }
        if (aggregate->responses != 0 || aggregate->bypassAccepted != 0 ||
            aggregate->terminalNoRuby ||
            aggregate->issuanceClosed) {
            _mainReq->setExtension(aggregate);
        }
        /* Assemble packets. */
        PacketPtr resp = isLoad()
            ? Packet::createRead(_mainReq)
            : Packet::createWrite(_mainReq);
        if (isLoad())
            resp->dataStatic(_inst->memData);
        else
            resp->dataStatic(_data);
        resp->senderState = this;
        // A TLBI sync still owes the other fragments until the last reply.
        _hasStaleTranslation = false;
        _port.completeDataAccess(resp);
        delete resp;
    }
    return true;
}

void
SingleDataRequest::buildPackets()
{
    /* Retries do not create new packets. */
    if (_packets.size() == 0) {
        _packets.push_back(
                isLoad()
                    ?  Packet::createRead(req())
                    :  Packet::createWrite(req()));
        _packets.back()->dataStatic(_inst->memData);
        _packets.back()->senderState = this;

        // hardware transactional memory
        // If request originates in a transaction (not necessarily a HtmCmd),
        // then the packet should be marked as such.
        if (_inst->inHtmTransactionalState()) {
            _packets.back()->setHtmTransactional(
                _inst->getHtmTransactionUid());

            DPRINTF(HtmCpu,
              "HTM %s pc=0x%lx - vaddr=0x%lx - paddr=0x%lx - htmUid=%u\n",
              isLoad() ? "LD" : "ST",
              _inst->pcState().instAddr(),
              _packets.back()->req->hasVaddr() ?
                  _packets.back()->req->getVaddr() : 0lu,
              _packets.back()->getAddr(),
              _inst->getHtmTransactionUid());
        }
    }
    assert(_packets.size() == 1);
}

void
SplitDataRequest::buildPackets()
{
    /* Extra data?? */
    Addr base_address = _addr;

    if (_packets.size() == 0) {
        /* New stuff */
        if (isLoad()) {
            _mainPacket = Packet::createRead(_mainReq);
            _mainPacket->dataStatic(_inst->memData);

            // hardware transactional memory
            // If request originates in a transaction,
            // packet should be marked as such
            if (_inst->inHtmTransactionalState()) {
                _mainPacket->setHtmTransactional(
                    _inst->getHtmTransactionUid());
                DPRINTF(HtmCpu,
                  "HTM LD.0 pc=0x%lx-vaddr=0x%lx-paddr=0x%lx-htmUid=%u\n",
                  _inst->pcState().instAddr(),
                  _mainPacket->req->hasVaddr() ?
                      _mainPacket->req->getVaddr() : 0lu,
                  _mainPacket->getAddr(),
                  _inst->getHtmTransactionUid());
            }
        }
        for (size_t i = 0; i < translatedPrefix; ++i) {
            RequestPtr req = _reqs[i];
            PacketPtr pkt = isLoad() ? Packet::createRead(req)
                                     : Packet::createWrite(req);
            ptrdiff_t offset = req->getVaddr() - base_address;
            if (isLoad()) {
                pkt->dataStatic(_inst->memData + offset);
            } else {
                uint8_t* req_data = new uint8_t[req->getSize()];
                std::memcpy(req_data,
                        _inst->memData + offset,
                        req->getSize());
                pkt->dataDynamic(req_data);
            }
            pkt->senderState = this;
            _packets.push_back(pkt);

            // hardware transactional memory
            // If request originates in a transaction,
            // packet should be marked as such
            if (_inst->inHtmTransactionalState()) {
                _packets.back()->setHtmTransactional(
                    _inst->getHtmTransactionUid());
                DPRINTF(HtmCpu,
                  "HTM %s.%d pc=0x%lx-vaddr=0x%lx-paddr=0x%lx-htmUid=%u\n",
                  isLoad() ? "LD" : "ST",
                  i+1,
                  _inst->pcState().instAddr(),
                  _packets.back()->req->hasVaddr() ?
                      _packets.back()->req->getVaddr() : 0lu,
                  _packets.back()->getAddr(),
                  _inst->getHtmTransactionUid());
            }
        }
    }
    assert(_packets.size() > 0);
}

void
LSQRequest::sendPacketToCache()
{
    auto *lsq = _port.getLSQ();
    auto offer = [&] {
        if (isSplit() && isLoad() && lsq->usesSplitLoadResources() &&
            lsq->usesLoadCompletion(_inst, mainReq()) &&
            !lsq->acquireSplitLoadResource(this))
            return false;
        return packets.admit(_packets.size(), [this](uint32_t index) {
            return lsqUnit()->trySendPacket(isLoad(), _packets[index]);
        });
    };
    if (!progress.submit(offer))
        return;
    noteNativeIssuanceClosed();
    if (isLoad() && !isSplit())
        lsq->noteAcceptedLoad(_inst, mainReq());
}

Cycles
SingleDataRequest::handleLocalAccess(gem5::ThreadContext *thread,
                                     PacketPtr pkt)
{
    return pkt->req->localAccessor(thread, pkt);
}

Cycles
SplitDataRequest::handleLocalAccess(gem5::ThreadContext *thread,
                                    PacketPtr mainPkt)
{
    Cycles delay(0);
    // Masked holes and trimmed suffixes still occupy bytes in the
    // original operand. Only the successfully translated prefix is live.
    for (size_t i = 0; i < translatedPrefix; ++i) {
        const auto &r = _reqs[i];
        const auto offset = r->getVaddr() - _addr;
        PacketPtr pkt =
            new Packet(r, isLoad() ? MemCmd::ReadReq : MemCmd::WriteReq);
        pkt->dataStatic(mainPkt->getPtr<uint8_t>() + offset);
        Cycles d = r->localAccessor(thread, pkt);
        if (d > delay)
            delay = d;
        delete pkt;
    }
    return delay;
}

bool
SingleDataRequest::isCacheBlockHit(Addr blockAddr, Addr blockMask)
{ return ((LSQRequest::_reqs[0]->getPaddr() & blockMask) == blockAddr); }

/**
 * Caches may probe into the load-store queue to enforce memory ordering
 * guarantees. This method supports probes by providing a mechanism to compare
 * snoop messages with requests tracked by the load-store queue.
 *
 * Consistency models must enforce ordering constraints. TSO, for instance,
 * must prevent memory reorderings except stores which are reordered after
 * loads. The reordering restrictions negatively impact performance by
 * cutting down on memory level parallelism. However, the core can regain
 * performance by generating speculative loads. Speculative loads may issue
 * without affecting correctness if precautions are taken to handle invalid
 * memory orders. The load queue must squash under memory model violations.
 * Memory model violations may occur when block ownership is granted to
 * another core or the block cannot be accurately monitored by the load queue.
 */
bool
SplitDataRequest::isCacheBlockHit(Addr blockAddr, Addr blockMask)
{
    bool is_hit = false;
    for (auto &r: _reqs) {
       /**
        * The load-store queue handles partial faults which complicates this
        * method. Physical addresses must be compared between requests and
        * snoops. Some requests will not have a valid physical address, since
        * partial faults may have outstanding translations. Therefore, the
        * existence of a valid request address must be checked before
        * comparing block hits. We assume no pipeline squash is needed if a
        * valid request address does not exist.
        */
        if (r->hasPaddr() && (r->getPaddr() & blockMask) == blockAddr) {
            is_hit = true;
            break;
        }
    }
    return is_hit;
}

bool
LSQ::DcachePort::recvTimingResp(PacketPtr pkt)
{
    // A local write need not invalidate our already-owned cache line. Its
    // completed visibility must still trigger an armed address monitor.
    if (pkt->isWrite()) {
        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid)
            if (cpu->getCpuAddrMonitor(tid)->doMonitor(pkt))
                cpu->wakeup(tid);
    }

    dcachePortStats.numRecvResp++;
    dcachePortStats.numRecvRespBytes += pkt->getSize();

    return lsq->recvTimingResp(pkt);
}

void
LSQ::DcachePort::recvTimingSnoopReq(PacketPtr pkt)
{
    for (ThreadID tid = 0; tid < cpu->numThreads; tid++) {
        if (cpu->getCpuAddrMonitor(tid)->doMonitor(pkt)) {
            cpu->wakeup(tid);
        }
    }
    lsq->recvTimingSnoopReq(pkt);
}

void
LSQ::DcachePort::recvReqRetry()
{
    lsq->recvReqRetry();
}

UnsquashableDirectRequest::UnsquashableDirectRequest(
    LSQUnit *port, const DynInstPtr &inst, const Request::Flags &flags_)
    : SingleDataRequest(port, inst, true, 0x0lu, 8, flags_, nullptr, nullptr,
                        nullptr)
{
}

void
UnsquashableDirectRequest::initiateTranslation()
{
    // Special commands are implemented as loads to avoid significant
    // changes to the cpu and memory interfaces
    // The virtual and physical address uses a dummy value of 0x00
    // Address translation does not really occur thus the code below

    assert(_reqs.size() == 0);

    addReq(_addr, _size, _byteEnable);

    if (_reqs.size() > 0) {
        _reqs.back()->setReqInstSeqNum(_inst->seqNum);
        _reqs.back()->taskId(_taskId);
        _reqs.back()->setPaddr(_addr);
        _reqs.back()->setInstCount(_inst->getCpuPtr()->totalInsts());

        _inst->strictlyOrdered(_reqs.back()->isStrictlyOrdered());
        _inst->fault = NoFault;
        _inst->physEffAddr = _reqs.back()->getPaddr();
        _inst->memReqFlags = _reqs.back()->getFlags();
        _inst->savedRequest = this;

        _inst->translationStarted(true);
        _inst->translationCompleted(true);

        progress.translated();
    } else {
        panic("unexpected behaviour in initiateTranslation()");
    }
}

void
UnsquashableDirectRequest::markAsStaleTranslation()
{
    // HTM/TLBI operations do not translate,
    // so cannot have stale translations
    _hasStaleTranslation = false;
}

void
UnsquashableDirectRequest::finish(const Fault &fault, const RequestPtr &req,
                                  gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    panic("unexpected behaviour - finish()");
}

void
LSQ::checkStaleTranslations()
{
    assert(waitingForStaleTranslation);

    DPRINTF(LSQ, "Checking pending TLBI sync\n");
    if (detachedStaleRequests)
        return;
    // Check if all thread queues are complete
    for (const auto& unit : thread) {
        if (unit->checkStaleTranslations()) {
            return;
        }
    }
    DPRINTF(LSQ, "No threads have blocking TLBI sync\n");

    // All thread queues have committed their sync operations
    // => send a RubyRequest to the sequencer
    auto req = Request::createMemManagement(
        Request::TLBI_EXT_SYNC_COMP,
        cpu->dataRequestorId());
    req->setExtraData(staleTranslationWaitTxnId);
    PacketPtr pkt = Packet::createRead(req);

    // TODO - reserve some credit for these responses?
    if (!dcachePort.sendTimingReq(pkt)) {
        panic("Couldn't send TLBI_EXT_SYNC_COMP message");
    }

    waitingForStaleTranslation = false;
    staleTranslationWaitTxnId = 0;
}

Fault
LSQ::read(LSQRequest* request, ssize_t load_idx)
{
    assert(request->req()->contextId() == request->contextId());
    ThreadID tid = cpu->contextToThread(request->req()->contextId());

    return thread.at(tid)->read(request, load_idx);
}

Fault
LSQ::write(LSQRequest* request, uint8_t *data, ssize_t store_idx)
{
    ThreadID tid = cpu->contextToThread(request->req()->contextId());

    return thread.at(tid)->write(request, data, store_idx);
}

} // namespace o3
} // namespace gem5
