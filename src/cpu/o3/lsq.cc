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
    : statistics::Group(_cpu),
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
      ADD_STAT(recvRespAvgRetryRate,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Count>::get(),
               "Average retry rate per received response"),
      ADD_STAT(numSendRetryResp, statistics::units::Count::get(),
               "Number of retry responses sent"),
      ADD_STAT(loadCompletionQueued, statistics::units::Count::get(),
               "Load values admitted to the shared completion resource"),
      ADD_STAT(loadCompletionDelivered, statistics::units::Count::get(),
               "Load values delivered by the shared completion resource"),
      ADD_STAT(loadCompletionBlockedCycles, statistics::units::Cycle::get(),
               "Cycles with ready load values remaining after delivery")
{
    recvRespAvgBW.precision(2);
    recvRespAvgBW = numRecvRespBytes / _cpu->baseStats.numCycles;

    recvRespAvgSize.precision(2);
    recvRespAvgSize = numRecvRespBytes / numRecvResp;

    recvRespAvgRate.precision(2);
    recvRespAvgRate = numRecvResp / _cpu->baseStats.numCycles;

    recvRespAvgRetryRate.precision(2);
    recvRespAvgRetryRate = numSendRetryResp / numRecvResp;
}

LSQ::LSQ(CPU *cpu_ptr, IEW *iew_ptr, const BaseO3CPUParams &params)
    : cpu(cpu_ptr), iewStage(iew_ptr),
      _cacheBlocked(false),
      cacheStorePorts(params.cacheStorePorts), usedStorePorts(0),
      cacheLoadPorts(params.cacheLoadPorts), usedLoadPorts(0),
      sprL1WidthService(params.sprL1WidthService),
      loadCompletionWidth(params.loadCompletionWidth),
      splitLoadAssemblyWidth(params.sprSplitLoadAssemblyWidth),
      splitLoadResourceCapacity(params.sprSplitLoadResources),
      splitLoadReleaseOnAssembly(params.sprSplitLoadReleaseOnAssembly),
      boundedStoreAddressRechecks(params.sprStoreAddressRecheckWidth != 0),
      waitingForStaleTranslation(false),
      staleTranslationWaitTxnId(0),
      lsqPolicy(params.smtLSQPolicy),
      LQEntries(params.LQEntries),
      SQEntries(params.SQEntries),
      maxLQEntries(maxLSQAllocation(lsqPolicy, LQEntries, params.numThreads,
                  params.smtLSQThreshold)),
      maxSQEntries(maxLSQAllocation(lsqPolicy, SQEntries, params.numThreads,
                  params.smtLSQThreshold)),
      dcachePort(this, cpu_ptr),
      numThreads(params.numThreads),
      recvRespThrottling(params.recvRespThrottling),
      recvRespMaxCachelines(params.recvRespMaxCachelines),
      recvRespBufferSize(params.recvRespBufferSize),
      recvRespBytes(0),
      recvRespPendBytes(0),
      recvRespCachelines(0),
      recvRespLastCachelineAddr(0),
      recvRespLastActiveCycle(0),
      retryRespEvent([this]{ sendRetryResp(); }, name())
{
    fatal_if(splitLoadAssemblyWidth && !loadCompletionWidth,
             "Split-load assembly service requires load completion service");
    fatal_if(splitLoadResourceCapacity && !loadCompletionWidth,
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

        assert(params.smtLSQThreshold > params.LQEntries);
        assert(params.smtLSQThreshold > params.SQEntries);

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
    bool drained(loadCompletions.empty() && splitLoadAssemblies.empty() &&
                 splitLoadResourceCount == 0 && splitLoadResourceWaiters.empty());

    if (!lqEmpty()) {
        DPRINTF(Drain, "Not drained, LQ not empty.\n");
        drained = false;
    }

    if (!sqEmpty()) {
        DPRINTF(Drain, "Not drained, SQ not empty.\n");
        drained = false;
    }

    return drained;
}

void
LSQ::takeOverFrom()
{
    assert(loadCompletions.empty());
    assert(splitLoadAssemblies.empty());
    assert(splitLoadResourceCount == 0);
    assert(splitLoadResourceWaiters.empty());
    usedStorePorts = 0;
    usedLoadPorts = 0;
    cachedL1DataResource = nullptr;
    if (sprL1WidthService)
        ++widthServiceEpoch;
    _cacheBlocked = false;

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        thread[tid]->takeOverFrom();
    }
}

void
LSQ::tick()
{
    updateLoadCompletionBudget();
    updateSplitLoadAssemblyBudget();
    while (!splitLoadAssemblies.empty()) {
        const auto &head = splitLoadAssemblies.front();
        const bool live = !head.inst->isSquashed() &&
            head.inst->savedRequest == head.request;
        if (live && usedSplitLoadAssembly == splitLoadAssemblyWidth)
            break;
        auto assembly = std::move(splitLoadAssemblies.front());
        splitLoadAssemblies.pop_front();
        if (live) {
            ++usedSplitLoadAssembly;
            ++cpu->loadBlockedStats.modelSplitAssemblyDispatched;
            enqueueLoadCompletion(assembly.inst, assembly.request,
                                  std::move(assembly.complete), false,
                                  assembly.delay);
        } else {
            ++cpu->loadBlockedStats.modelSplitAssemblySquashed;
            assembly.complete();
        }
    }
    if (!splitLoadAssemblies.empty()) {
        cpu->wakeCPU();
        iewStage->activityThisCycle();
    }
    // A delayed return is not eligible for a result slot until its ready
    // edge. The queue is sorted by ready time, then instruction sequence.
    while (!loadCompletions.empty() &&
           loadCompletions.front().ready <= curTick()) {
        const auto &head = loadCompletions.front();
        const bool live = !head.inst->isSquashed() &&
            (!head.request || head.inst->savedRequest == head.request);
        if (live && usedLoadCompletions == loadCompletionWidth)
            break;
        auto completion = std::move(loadCompletions.front());
        loadCompletions.pop_front();
        if (live) {
            // Charge before callbacks can deliver another predicted value.
            ++usedLoadCompletions;
            ++dcachePort.dcachePortStats.loadCompletionDelivered;
        }
        completion.complete();
    }
    if (!loadCompletions.empty() && loadCompletions.front().ready <= curTick()) {
        ++dcachePort.dcachePortStats.loadCompletionBlockedCycles;
        if (splitLoadReleaseOnAssembly && splitLoadResourceCount) {
            // Ready results are already in the return queue. A blocked result
            // can give up its assembly credit while waiting for a grant.
            for (const auto &completion : loadCompletions) {
                if (completion.ready > curTick())
                    break;
                auto *request = completion.request;
                if (request && completion.inst->savedRequest == request &&
                    !completion.inst->isSquashed())
                    releaseSplitLoadResource(request);
            }
        }
    }
    for (ThreadID tid : *activeThreads) {
        if (thread[tid]->hasFastForwardingModel())
            thread[tid]->advanceForwarding();
        thread[tid]->sampleStoreOccupancy();
    }
    // Re-issue loads which got blocked on the per-cycle load ports limit.
    if ((usedLoadPorts == cacheLoadPorts ||
         (sprL1WidthService &&
          l1DataResource()->loadWidthExhausted(widthServiceEpoch))) &&
        !_cacheBlocked)
        iewStage->cacheUnblocked();

    usedLoadPorts = 0;
    usedStorePorts = 0;
    if (sprL1WidthService)
        ++widthServiceEpoch;
    if (boundedStoreAddressRechecks) {
        for (ThreadID tid : *activeThreads)
            thread[tid]->serviceStoreAddressRechecks();
    }
}

unsigned
LSQ::demandLoadStages(ThreadID tid) const
{
    return thread.at(tid)->demandLoadStages();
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
LSQ::cachePortAvailable(bool is_load, unsigned bytes)
{
    bool ret;
    if (is_load) {
        ret  = usedLoadPorts < cacheLoadPorts;
    } else {
        ret  = usedStorePorts < cacheStorePorts;
    }
    if (sprL1WidthService && bytes) {
        // Mixed-width proxy, not a claim about SRAM bank geometry.
        ret &= l1DataResource()->widthAvailable(is_load, bytes,
                                                widthServiceEpoch);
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
    if (sprL1WidthService && bytes)
        l1DataResource()->noteWidthAccess(is_load, bytes, widthServiceEpoch);
}

std::vector<DynInstPtr>
LSQ::olderStores(const DynInstPtr &load) const
{
    std::vector<DynInstPtr> stores;
    for (const auto &entry : thread[load->threadNumber]->storeQueue) {
        if (entry.instruction()->seqNum >= load->seqNum)
            break;
        stores.push_back(entry.instruction());
    }
    return stores;
}

bool
LSQ::memorySpeculationAllowed(const DynInstPtr &load) const
{
    return thread[load->threadNumber]->memorySpeculationAllowed();
}

bool
LSQ::hasFastForwardingPrediction(const DynInstPtr &load) const
{
    const auto &unit = thread[load->threadNumber];
    return unit->hasFastForwardingModel() &&
        unit->hasFastForwardingPrediction(load);
}

void
LSQ::clearFastForwarding(ThreadID tid)
{
    if (thread[tid]->hasFastForwardingModel())
        thread[tid]->clearFastForwarding();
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
        // X86O3CPU enables width service by default and can connect through
        // non-Ruby ports. Preserve its existing local budget in that case.
        if (!localL1DataResource)
            localL1DataResource = std::make_unique<L1DataAccessBudget>();
        cachedL1DataResource = localL1DataResource.get();
    }
    return cachedL1DataResource;
}

bool
LSQ::loadBankAvailable(Addr addr)
{
    if (!sprL1WidthService) return true;
    auto *resource = l1DataResource();
    const uint64_t cycle = resource->speculativeLookupEnabled() ?
        uint64_t(cpu->curCycle()) : widthServiceEpoch;
    return resource->bankAvailable(addr, cycle);
}

void
LSQ::noteLoadBank(Addr addr)
{
    if (sprL1WidthService) {
        auto *resource = l1DataResource();
        const uint64_t cycle = resource->speculativeLookupEnabled() ?
            uint64_t(cpu->curCycle()) : widthServiceEpoch;
        resource->noteBankAccess(addr, cycle);
    }
}

void
LSQ::beginSpeculativeL1Lookup(const RequestPtr &request,
                              const DynInstPtr &inst, unsigned access_size)
{
    if (!sprL1WidthService || !inst->isLoad() || inst->isDataPrefetch() ||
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
    return sprL1WidthService && l1DataResource()->speculativeLookupEnabled();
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
    for (ThreadID tid : *activeThreads) {
        if (numStoresToWB(tid) > 0) {
            DPRINTF(Writeback,"[tid:%i] Writing back stores. %i stores "
                "available for Writeback.\n", tid, numStoresToWB(tid));
        }

        thread[tid]->writebackStores();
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
    iewStage->cacheUnblocked();
    cacheBlocked(false);

    for (ThreadID tid : *activeThreads) {
        thread[tid]->recvRetry();
    }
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
    return loadCompletionWidth && inst && req && inst->isLoad() &&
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
    if (!splitLoadResourceCapacity || request->splitResourceHeld)
        return true;
    if (splitLoadResourceCount == splitLoadResourceCapacity) {
        if (!request->splitResourceWaiting) {
            request->splitResourceWaiting = true;
            splitLoadResourceWaiters.push_back(request->instruction());
            ++cpu->loadBlockedStats.modelSplitResourceRejected;
        }
        return false;
    }
    request->splitResourceHeld = true;
    ++splitLoadResourceCount;
    ++cpu->loadBlockedStats.modelSplitResourceAcquired;
    return true;
}

void
LSQ::releaseSplitLoadResource(LSQRequest *request)
{
    if (!request->splitResourceHeld)
        return;
    assert(splitLoadResourceCount);
    request->splitResourceHeld = false;
    --splitLoadResourceCount;
    ++cpu->loadBlockedStats.modelSplitResourceReleased;
    // Reserve each newly available slot for the oldest live waiter before
    // waking it. This avoids a retry storm and prevents younger arrivals from
    // stealing a released slot before the selected request runs again.
    while (splitLoadResourceCount < splitLoadResourceCapacity &&
           !splitLoadResourceWaiters.empty()) {
        auto inst = std::move(splitLoadResourceWaiters.front());
        splitLoadResourceWaiters.pop_front();
        auto *next = inst->savedRequest;
        if (!next || !next->splitResourceWaiting)
            continue;
        next->splitResourceWaiting = false;
        if (inst->isSquashed())
            continue;
        next->splitResourceHeld = true;
        ++splitLoadResourceCount;
        ++cpu->loadBlockedStats.modelSplitResourceAcquired;
        iewStage->retryMemInst(inst);
        cpu->wakeCPU();
        iewStage->activityThisCycle();
    }
}

void
LSQ::cancelSplitLoadWait(LSQRequest *request)
{
    if (!request->splitResourceWaiting)
        return;
    request->splitResourceWaiting = false;
    const auto &inst = request->instruction();
    const auto found = std::find(splitLoadResourceWaiters.begin(),
                                 splitLoadResourceWaiters.end(), inst);
    if (found != splitLoadResourceWaiters.end())
        splitLoadResourceWaiters.erase(found);
}

void
LSQ::updateLoadCompletionBudget()
{
    const auto cycle = cpu->curCycle();
    if (cycle != loadCompletionCycle) {
        loadCompletionCycle = cycle;
        usedLoadCompletions = 0;
    }
}

void
LSQ::updateSplitLoadAssemblyBudget()
{
    const auto cycle = cpu->curCycle();
    if (cycle != splitLoadAssemblyCycle) {
        splitLoadAssemblyCycle = cycle;
        usedSplitLoadAssembly = 0;
    }
}

void
LSQ::enqueueSplitLoadAssembly(const DynInstPtr &inst, LSQRequest *request,
                              std::function<void()> complete, Cycles delay)
{
    assert(splitLoadAssemblyWidth && loadCompletionWidth && inst && request);
    updateSplitLoadAssemblyBudget();
    if (splitLoadAssemblies.empty() &&
        usedSplitLoadAssembly < splitLoadAssemblyWidth) {
        ++usedSplitLoadAssembly;
        ++cpu->loadBlockedStats.modelSplitAssemblyDispatched;
        enqueueLoadCompletion(inst, request, std::move(complete), false, delay);
    } else {
        ++cpu->loadBlockedStats.modelSplitAssemblyQueued;
        splitLoadAssemblies.push_back({inst, request, std::move(complete), delay});
        cpu->wakeCPU();
        iewStage->activityThisCycle();
    }
}

void
LSQ::enqueueLoadCompletion(const DynInstPtr &inst, LSQRequest *request,
                           std::function<void()> complete, bool same_cycle,
                           Cycles delay)
{
    assert(loadCompletionWidth && inst);
    updateLoadCompletionBudget();
    ++dcachePort.dcachePortStats.loadCompletionQueued;
    // A predicted register value has no cache-response handoff. It may use
    // remaining result slots now, but cannot pass older queued responses.
    if (same_cycle && delay == Cycles(0) &&
        (loadCompletions.empty() || loadCompletions.front().ready > curTick()) &&
        usedLoadCompletions < loadCompletionWidth) {
        if (!inst->isSquashed()) {
            ++usedLoadCompletions;
            ++dcachePort.dcachePortStats.loadCompletionDelivered;
        }
        complete();
        return;
    }
    LoadCompletion item{delay > Cycles(0) ? cpu->clockEdge(delay) : curTick(),
                        inst->seqNum, inst, request, std::move(complete)};
    auto position = std::upper_bound(loadCompletions.begin(),
        loadCompletions.end(), item,
        [](const LoadCompletion &a, const LoadCompletion &b) {
            return a.ready < b.ready ||
                (a.ready == b.ready && a.sequence < b.sequence);
        });
    loadCompletions.insert(position, std::move(item));
    cpu->wakeCPU();
    iewStage->activityThisCycle();
}

void
LSQ::sendRetryResp()
{
    dcachePort.sendRetryResp();
}

bool
LSQ::recvTimingResp(PacketPtr pkt)
{
    if (pkt->isError())
        DPRINTF(LSQ, "Got error packet back for address: %#X\n",
                pkt->getAddr());

    if (dynamic_cast<StorePrepareSenderState*>(pkt->senderState)) {
        delete pkt->popSenderState();
        delete pkt;
        return true;
    }

    if (auto *state = dynamic_cast<StoreBufferSenderState*>(pkt->senderState)) {
        thread.at(state->threadId)->completeStoreBufferWrite(state->entryId);
        delete pkt->popSenderState();
        delete pkt;
        if (waitingForStaleTranslation)
            checkStaleTranslations();
        return true;
    }

    LSQRequest *request = dynamic_cast<LSQRequest*>(pkt->senderState);
    panic_if(!request, "Got packet back with unknown sender state\n");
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
LSQ::isStalled()
{
    for (ThreadID tid : *activeThreads) {
        if (!thread[tid]->isStalled()) {
            return false;
        }
    }

    return true;
}

bool
LSQ::isStalled(ThreadID tid)
{
    if (lsqPolicy == SMTQueuePolicy::Dynamic)
        return isStalled();
    else
        return thread[tid]->isStalled();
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
    if (!loadCompletions.empty() || !splitLoadAssemblies.empty())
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
        // Ordinary LSU retries reuse this request and do not query MDP again.
        thread[tid]->beginLoadObservation(inst);
        const bool prepare_l1_index = sprL1WidthService && isLoad &&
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
    if (!flags.isSet(Flag::TranslationFinished) || _hasStaleTranslation ||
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
SingleDataRequest::finish(const Fault &fault, const RequestPtr &request,
                          gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    _fault.push_back(fault);
    numInTranslationFragments = 0;
    numTranslatedFragments = 1;
    /* If the instruction has been squahsed, let the request know
     * as it may have to self-destruct. */
    if (_inst->isSquashed() || _inst->savedRequest != this || isReleased()) {
        squashTranslation();
    } else {
        _inst->strictlyOrdered(request->isStrictlyOrdered());

        flags.set(Flag::TranslationFinished);
        if (fault == NoFault) {
            appendFunctionalTranslation(request, _inst->functionalTranslations);
            _inst->physEffAddr = request->getPaddr();
            _inst->memReqFlags = request->getFlags();
            if (request->isCondSwap()) {
                assert(_res);
                request->setExtraData(*_res);
            }
            setState(State::Request);
        } else {
            setState(State::Fault);
        }

        LSQRequest::_inst->fault = fault;
        LSQRequest::_inst->translationCompleted(true);
        _port.translationComplete(_inst);
    }
}

void
SplitDataRequest::finish(const Fault &fault, const RequestPtr &req,
                         gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    int i;
    for (i = 0; i < _reqs.size() && _reqs[i] != req; i++);
    assert(i < _reqs.size());
    _fault[i] = fault;

    numInTranslationFragments--;
    numTranslatedFragments++;

    if (fault == NoFault)
        _mainReq->setFlags(req->getFlags());

    if (numTranslatedFragments == _reqs.size()) {
        if (_inst->isSquashed() || _inst->savedRequest != this || isReleased()) {
            squashTranslation();
        } else {
            _inst->strictlyOrdered(_mainReq->isStrictlyOrdered());
            flags.set(Flag::TranslationFinished);
            _inst->translationCompleted(true);

            for (i = 0; i < _fault.size() && _fault[i] == NoFault; i++);
            // Completion callbacks may arrive out of order. Record only the
            // executable successful prefix in virtual request order. Facts
            // beyond a partial fault never belong to this memory operation.
            replaceFunctionalTranslationPrefix(_reqs, i,
                                                _inst->functionalTranslations);
            if (i > 0) {
                _inst->physEffAddr = LSQRequest::req()->getPaddr();
                _inst->memReqFlags = _mainReq->getFlags();
                if (_mainReq->isCondSwap()) {
                    assert (i == _fault.size());
                    assert(_res);
                    _mainReq->setExtraData(*_res);
                }
                if (i == _fault.size()) {
                    _port.noteSplitTranslation(_reqs);
                    _inst->fault = NoFault;
                    setState(State::Request);
                } else {
                  _inst->fault = _fault[i];
                  setState(State::PartialFault);
                }
            } else {
                _inst->fault = _fault[0];
                setState(State::Fault);
            }
            _port.translationComplete(_inst);
        }

    }
}

void
SingleDataRequest::initiateTranslation()
{
    assert(_reqs.size() == 0);

    addReq(_addr, _size, _byteEnable);

    if (_reqs.size() > 0) {
        _reqs.back()->setReqInstSeqNum(_inst->seqNum);
        _reqs.back()->taskId(_taskId);
        _inst->translationStarted(true);
        setState(State::Translation);
        flags.set(Flag::TranslationStarted);

        _inst->savedRequest = this;
        sendFragmentToTranslation(0);
    } else {
        _inst->setMemAccPredicate(false);
    }
}

PacketPtr
SplitDataRequest::mainPacket()
{
    return _mainPacket;
}

RequestPtr
SplitDataRequest::mainReq()
{
    return _mainReq;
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

    if (_reqs.size() > 0) {
        /* Setup the requests and send them to translation. */
        for (auto& r: _reqs) {
            r->setReqInstSeqNum(_inst->seqNum);
            r->taskId(_taskId);
        }

        _inst->translationStarted(true);
        setState(State::Translation);
        flags.set(Flag::TranslationStarted);
        _inst->savedRequest = this;
        numInTranslationFragments = 0;
        numTranslatedFragments = 0;
        _fault.resize(_reqs.size());

        for (uint32_t i = 0; i < _reqs.size(); i++) {
            sendFragmentToTranslation(i);
        }
    } else {
        _inst->setMemAccPredicate(false);
    }
}

LSQRequest::LSQRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad)
    : _state(State::NotIssued),
      numTranslatedFragments(0),
      numInTranslationFragments(0),
      _port(*port),
      _inst(inst),
      _data(nullptr),
      _res(nullptr),
      _addr(0),
      _size(0),
      _flags(0),
      _numOutstandingPackets(0),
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
    : _state(State::NotIssued),
      numTranslatedFragments(0),
      numInTranslationFragments(0),
      _port(*port),
      _inst(inst),
      _data(data),
      _res(res),
      _addr(addr),
      _size(size),
      _flags(flags_),
      _numOutstandingPackets(0),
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
    flags.set(Flag::Delayed);
    _inst->dataTlbMissObserved(true);
}

void
LSQRequest::install()
{
    if (isLoad()) {
        _port.loadQueue[_inst->lqIdx].setRequest(this);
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
    if (_inst->savedRequest == this)
        _inst->savedRequest = nullptr;

    for (auto r: _packets)
        delete r;
};

void
LSQRequest::releaseSplitResource()
{
    // Cancellation releases the candidate resource even when already-issued
    // packets or a delayed callback still need to drain.
    _port.getLSQ()->cancelSplitLoadWait(this);
    if (splitResourceHeld)
        ++_port.getLSQ()->cpu->loadBlockedStats.modelSplitResourceCancelled;
    _port.getLSQ()->releaseSplitLoadResource(this);
}

ContextID
LSQRequest::contextId() const
{
    return _inst->contextId();
}

void
LSQRequest::sendFragmentToTranslation(int i)
{
    numInTranslationFragments++;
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
SingleDataRequest::markAsStaleTranslation()
{
    // If this element has been translated and is currently being requested,
    // then it may be stale
    if ((!flags.isSet(Flag::Complete)) &&
        (!flags.isSet(Flag::Discarded)) &&
        (flags.isSet(Flag::TranslationStarted))) {
        _hasStaleTranslation = true;
    }

    DPRINTF(LSQ, "SingleDataRequest %d 0x%08x isBlocking:%d\n",
        (int)_state, (uint32_t)flags, _hasStaleTranslation);
}

void
SplitDataRequest::markAsStaleTranslation()
{
    // If this element has been translated and is currently being requested,
    // then it may be stale
    if ((!flags.isSet(Flag::Complete)) &&
        (!flags.isSet(Flag::Discarded)) &&
        (flags.isSet(Flag::TranslationStarted))) {
        _hasStaleTranslation = true;
    }

    DPRINTF(LSQ, "SplitDataRequest %d 0x%08x isBlocking:%d\n",
        (int)_state, (uint32_t)flags, _hasStaleTranslation);
}

bool
SingleDataRequest::recvTimingResp(PacketPtr pkt)
{
    assert(_numOutstandingPackets == 1);
    flags.set(Flag::Complete);
    assert(pkt == _packets.front());
    _port.completeDataAccess(pkt);
    _hasStaleTranslation = false;
    return true;
}

bool
SplitDataRequest::recvTimingResp(PacketPtr pkt)
{
    uint32_t pktIdx = 0;
    while (pktIdx < _packets.size() && pkt != _packets[pktIdx])
        pktIdx++;
    assert(pktIdx < _packets.size());
    numReceivedPackets++;
    if (numReceivedPackets == _packets.size()) {
        flags.set(Flag::Complete);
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
        _port.completeDataAccess(resp);
        delete resp;
    }
    _hasStaleTranslation = false;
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
        for (int i = 0; i < _reqs.size() && _fault[i] == NoFault; i++) {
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
SingleDataRequest::sendPacketToCache()
{
    assert(_numOutstandingPackets == 0);
    if (lsqUnit()->trySendPacket(isLoad(), _packets.at(0))) {
        _numOutstandingPackets = 1;
        noteNativeIssuanceClosed();
        if (isLoad())
            _port.getLSQ()->noteAcceptedLoad(_inst, mainReq());
    }
}

void
SplitDataRequest::sendPacketToCache()
{
    // This optional resource belongs only to ordinary demand loads using the
    // modeled completion path. Release depends on the selected return policy.
    auto *lsq = _port.getLSQ();
    if (lsq->usesSplitLoadResources() && isLoad() &&
        lsq->usesLoadCompletion(_inst, _mainReq) &&
        !lsq->acquireSplitLoadResource(this)) {
        packetNotSent();
        return;
    }
    /* Try to send the packets. */
    while (numReceivedPackets + _numOutstandingPackets < _packets.size() &&
            lsqUnit()->trySendPacket(isLoad(),
                _packets.at(numReceivedPackets + _numOutstandingPackets))) {
        _numOutstandingPackets++;
    }
    if (numReceivedPackets + _numOutstandingPackets == _packets.size()) {
        noteNativeIssuanceClosed();
    }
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
    unsigned offset = 0;

    for (auto r: _reqs) {
        PacketPtr pkt =
            new Packet(r, isLoad() ? MemCmd::ReadReq : MemCmd::WriteReq);
        pkt->dataStatic(mainPkt->getPtr<uint8_t>() + offset);
        Cycles d = r->localAccessor(thread, pkt);
        if (d > delay)
            delay = d;
        offset += r->getSize();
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
LSQ::DcachePort::throttleReadResp(PacketPtr pkt)
{
    // Check if tick is unaligned to correct +1 curCycle delta
    bool is_unaligned_tick = curTick() % cpu->clockPeriod() != 0;
    Cycles current_cycle = cpu->curCycle() - Cycles(is_unaligned_tick);

    // Reset counters/flags on new cycle
    if (current_cycle > lsq->recvRespLastActiveCycle) {
        lsq->recvRespBytes = 0;
        lsq->recvRespCachelines = 0;
        lsq->recvRespLastCachelineAddr = 0;
    }

    lsq->recvRespLastActiveCycle = current_cycle;

    Addr cacheline_addr = addrBlockAlign(pkt->getAddr(), cpu->cacheLineSize());

    bool throttle_cycle = false;

    // Check limits
    bool is_new_cacheline = cacheline_addr != lsq->recvRespLastCachelineAddr;
    bool max_cachelines = (lsq->recvRespCachelines + is_new_cacheline)
                          > lsq->recvRespMaxCachelines;
    int free_buf_size = lsq->recvRespBufferSize - lsq->recvRespBytes;
    bool max_bytes = pkt->getSize() > free_buf_size;

    // No pending response and either per cycle limit reached
    if (lsq->recvRespPendBytes == 0 && (max_cachelines || max_bytes)) {
        // If the buffer size is an exclusive limit try to saturate it and save
        // any remaining bytes for later
        if (max_bytes && !max_cachelines) {
            lsq->recvRespBytes += free_buf_size;
            assert(lsq->recvRespBytes <= lsq->recvRespBufferSize);

            lsq->recvRespPendBytes = pkt->getSize() - free_buf_size;
        }

        // Throttle this cycle
        throttle_cycle = true;
        DPRINTF(LSQ, "throttling ReadResp: max_cachelines=%d max_bytes=%d\n",
                max_cachelines, max_bytes);

    // Still processing previous response
    } else if (lsq->recvRespPendBytes > 0) {
        DPRINTF(LSQ, "recvRespPendBytes=%u\n", lsq->recvRespPendBytes);

        // Shouldn't have processed anything this cycle yet
        assert(lsq->recvRespBytes == 0 && lsq->recvRespCachelines == 0);

        // Throttle if pending bytes are greater than buffer size
        throttle_cycle = lsq->recvRespPendBytes > lsq->recvRespBufferSize;

        // Process as much pending bytes as possible this cycle
        lsq->recvRespBytes += (throttle_cycle) ? lsq->recvRespBufferSize
                                               : lsq->recvRespPendBytes;
        lsq->recvRespPendBytes -= lsq->recvRespBytes;

    // No pending response and no limit reached
    } else {
        // Process whole response
        lsq->recvRespBytes += pkt->getSize();
    }

    // Got new cacheline on this cycle. Count and save for later (assumes
    // we cannot get previous cachelines again this cycle)
    if (is_new_cacheline) {
        lsq->recvRespCachelines++;
        lsq->recvRespLastCachelineAddr = cacheline_addr;
    }

    // Throttling this cycle
    if (throttle_cycle) {
        Tick next_cycle = cpu->cyclesToTicks(current_cycle + Cycles(1));

        // Sanity checks
        assert(next_cycle > curTick());
        assert(!(lsq->retryRespEvent.scheduled()));

        // Schedule retry on next cycle
        cpu->schedule(lsq->retryRespEvent, next_cycle);
        DPRINTF(LSQ, "retryRespEvent scheduled for tick=%lu\n", next_cycle);

        dcachePortStats.numSendRetryResp++;
    }

    return throttle_cycle;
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
    if (lsq->recvRespThrottling && pkt->cmd == MemCmd::ReadResp) {
        if (throttleReadResp(pkt)) {
            return false;
        }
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

        flags.set(Flag::TranslationStarted);
        flags.set(Flag::TranslationFinished);

        _inst->translationStarted(true);
        _inst->translationCompleted(true);

        setState(State::Request);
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
