/*
 * Copyright (c) 2010-2014, 2025 Arm Limited
 * Copyright (c) 2012-2013 AMD
 * Copyright (c) 2022-2023 The University of Edinburgh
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

#include "cpu/o3/fetch.hh"
#include "arch/x86/pcstate.hh"

#include <algorithm>
#include <cstring>
#include <list>
#include <map>
#include <queue>

#include "arch/generic/tlb.hh"
#include "base/types.hh"
#include "cpu/base.hh"
#include "cpu/exetrace.hh"
#include "cpu/nop_static_inst.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/frontend.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/limits.hh"
#include "debug/Activity.hh"
#include "debug/Drain.hh"
#include "debug/Fetch.hh"
#include "debug/O3CPU.hh"
#include "mem/packet.hh"
#include "mem/inst_code.hh"
#include "mem/l1_data_access.hh"
#include "mem/taotrace_response.hh"
#include "mem/functional_translation.hh"
#include "params/BaseO3CPU.hh"
#include "sim/byteswap.hh"
#include "sim/core.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/system.hh"

namespace gem5
{

namespace o3
{

// clang-format off
std::string Fetch::FetchStatGroup::statusStrings[ThreadStatusMax] = {
    "running",
    "idle",
    "squashing",
    "blocked",
    "fetching",
    "trapPending",
    "quiescePending",
    "itlbWait",
    "icacheWaitResponse",
    "icacheWaitRetry",
    "icacheAccessComplete",
    "ftqWait",
    "noGoodAddr",
};

std::string Fetch::FetchStatGroup::statusDefinitions[ThreadStatusMax] = {
    "Number of cycles fetch has run and was not squashing or blocked",
    "Number of cycles fetch was idle",
    "Number of cycles fetch has spent squashing",
    "Number of cycles fetch has spent blocked",
    "Not in use",
    "Number of cycles fetch is waiting for a trap to be processed",
    "Number of cycles fetch is waiting for a quiesce instr. to be processed",
    "Number of cycles fetch is waiting for the ITLB to respond translation",
    "Number of cycles fetch is waiting for the Icache to respond",
    "Number of cycles fetch is waiting for the Icache to retry",
    "Number of cycles fetch is resuming after Icache access",
    "Number of cycles fetch is waiting for the FTQ to become ready",
    "Number of cycles fetch is in a 'NoGoodAddr' state",
};
// clang-format on

Fetch::IcachePort::IcachePort(Fetch *_fetch, CPU *_cpu) :
        RequestPort(_cpu->name() + ".icache_port"), fetch(_fetch)
{}

Fetch::Fetch(CPU *_cpu, const BaseO3CPUParams &params)
    : cpu(_cpu),
      frontend(params.frontend),
      bac(nullptr),
      ftq(nullptr),
      renameToFetchDelay(params.fetch->params().fromRename),
      retryPkt(NULL),
      retryTid(InvalidThreadID),
      cacheBlkSize(cpu->cacheLineSize()),
      fetchBufferSize(params.frontend->instructionBytes->blockSize()),
      fetchBufferMask(fetchBufferSize - 1),
      numThreads(params.numThreads),
      icachePort(this, _cpu),
      maxFTPerCycle(params.bac->params().maxFTPerCycle),
      fetchStats(_cpu, this)
{
    if (numThreads > MaxThreads)
        fatal("numThreads (%d) is larger than compiled limit (%d),\n"
              "\tincrease MaxThreads in src/cpu/o3/limits.hh\n",
              numThreads, static_cast<int>(MaxThreads));
    if (fetchBufferSize > cacheBlkSize)
        fatal("fetch buffer size (%u bytes) is greater than the cache "
              "block size (%u bytes)\n", fetchBufferSize, cacheBlkSize);
    if (cacheBlkSize % fetchBufferSize)
        fatal("cache block (%u bytes) is not a multiple of the "
              "fetch buffer (%u bytes)\n", cacheBlkSize, fetchBufferSize);
    for (int i = 0; i < MaxThreads; i++) {
        fetchStatus[i] = Idle;
        decoder[i] = nullptr;
        pc[i].reset(params.isa[0]->newPCState());
        fetchOffset[i] = 0;
        macroop[i] = nullptr;
        delayedCommit[i] = false;
        memReq[i] = nullptr;
        stalls[i] = {false, false};
        fetchBufferPC[i] = 0;
        fetchBufferValid[i] = false;
        lastIcacheStall[i] = 0;
    }

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        decoder[tid] = params.decoder[tid];
    }

    // Get the size of an instruction.
    instSize = decoder[0]->moreBytesSize();
}

uint64_t
Fetch::nextReady(uint64_t now) const
{
    if (!waitingForBytes() && !frontend->backpressured(now))
        return now + 1;
    // A newly waiting demand (including a promoted request) can overlap
    // prediction. A prediction uses only this edge's issue opportunity.
    // Neither needs a response before trying the next line.
    const unsigned depth = frontend->instructionBytes->requestDepth;
    if (depth > 1 && byteRequests.size() < depth &&
        (lastByteIssue == now || acquiredDemand))
        return now + 1;
    uint64_t due = frontend->instructionBytes->nextReady(now);
    if (delayedFault)
        due = std::min(due, delayedFault->ready);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (stalls[tid].drain) continue;
        if (btbReadyCycle[tid] > now) due = std::min(due, btbReadyCycle[tid]);
        if (decodedBoundary[tid] && boundaryReadyCycle[tid] > now)
            due = std::min(due, boundaryReadyCycle[tid]);
        if (ftq) {
            auto head = ftq->readHead(tid);
            if (head && head->exitReadyAt() > now)
                due = std::min(due, head->exitReadyAt());
        }
    }
    return due;
}

std::string Fetch::name() const { return cpu->name() + ".fetch"; }

void
Fetch::regProbePoints()
{
    ppFetch = new ProbePointArg<DynInstPtr>(cpu->getProbeManager(), "Fetch");
    ppFetchRequestSent = new ProbePointArg<RequestPtr>(cpu->getProbeManager(),
                                                       "FetchRequest");

}

Fetch::FetchStatGroup::FetchStatGroup(CPU *cpu, Fetch *fetch)
    : statistics::Group(cpu->params().fetch), owner(fetch),
      ADD_STAT(status, statistics::units::Cycle::get(), "Fetch status cycles"),
      ADD_STAT(predictedBranches, statistics::units::Count::get(),
               "Number of branches that fetch has predicted taken"),
      ADD_STAT(decodedBoundaries, statistics::units::Count::get(),
               "Boundaries decoded from available executable bytes"),
      ADD_STAT(decodedWithoutLease, statistics::units::Count::get(),
               "Reusable byte decodes missing at least one translation lease"),
      ADD_STAT(boundariesWaitingForMite, statistics::units::Count::get(),
               "Decoded boundaries held until MITE can accept them"),
      ADD_STAT(microcodeControlWaitCycles, statistics::units::Cycle::get(),
               "Selected-thread fetch cycles waiting for internal control resolution"),
      ADD_STAT(repControlWaitCycles, statistics::units::Cycle::get(),
               "Internal control wait cycles with a retained REP MOVS/STOS parent"),
      ADD_STAT(demandTranslationWaitCycles, statistics::units::Cycle::get(),
               "Demand instruction bytes unavailable while their address translation is pending"),
      ADD_STAT(translationWithoutTagMiss, statistics::units::Cycle::get(),
               "Live fetch translation cycles without a confirmed tag miss"),
      ADD_STAT(modelMissToResponseCycles, statistics::units::Cycle::get(),
               "Union of confirmed L1I misses until packet response"),
      ADD_STAT(byteSelectionPasses, statistics::units::Count::get(),
               "Byte request selection rounds after translations or retry"),
      ADD_STAT(modelIcacheDataStallEnds, statistics::units::Count::get(),
               "Ends of sampled demand-fetch waits on a confirmed L1I miss"),
      ADD_STAT(modelIcacheDataStallActive, statistics::units::Count::get(),
               "Threads in a sampled demand-fetch wait on a confirmed L1I miss"),
      ADD_STAT(
          miscStallCycles, statistics::units::Cycle::get(),
          "Number of cycles fetch has spent waiting on interrupts, or bad "
          "addresses, or out of MSHRs"),
      ADD_STAT(pendingDrainCycles, statistics::units::Cycle::get(),
               "Number of cycles fetch has spent waiting on pipes to drain"),
      ADD_STAT(noActiveThreadStallCycles, statistics::units::Cycle::get(),
               "Number of stall cycles due to no active thread to fetch from"),
      ADD_STAT(cacheLines, statistics::units::Count::get(),
               "Number of cache lines fetched"),
      ADD_STAT(icacheSquashes, statistics::units::Count::get(),
               "Number of outstanding Icache misses that were squashed"),
      ADD_STAT(tlbSquashes, statistics::units::Count::get(),
               "Number of outstanding ITLB misses that were squashed"),
      ADD_STAT(nisnDist, statistics::units::Count::get(),
               "Number of instructions fetched each cycle (Total)"),
      ADD_STAT(idleRate, statistics::units::Ratio::get(),
               "Ratio of cycles fetch was idle"),
      ADD_STAT(ftNumber, statistics::units::Count::get(),
               "Number of fetch targets processed each cycle (Total)")
{
    status.init(ThreadStatusMax).flags(statistics::pdf | statistics::nozero);
    for (int i = 0; i < ThreadStatusMax; ++i) {
        status.subname(i, statusStrings[i]);
        status.subdesc(i, statusDefinitions[i]);
    }
    predictedBranches.prereq(predictedBranches);
    cacheLines.prereq(cacheLines);
    miscStallCycles.prereq(miscStallCycles);
    pendingDrainCycles.prereq(pendingDrainCycles);
    noActiveThreadStallCycles.prereq(noActiveThreadStallCycles);
    icacheSquashes.prereq(icacheSquashes);
    tlbSquashes.prereq(tlbSquashes);
    ftNumber.init(0, fetch->maxFTPerCycle, 1);
    nisnDist
        .init(/* base value */ 0,
              /* last value */ MaxWidth,
              /* bucket size */ 1)
        .flags(statistics::pdf);
    idleRate.prereq(idleRate);
    idleRate = status[Idle] / cpu->baseStats.numCycles;
}

void
Fetch::FetchStatGroup::preDumpStats()
{
    owner->accountIcacheStalls();
    unsigned active = 0;
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid)
        active += owner->lastIcacheDataStall[tid];
    modelIcacheDataStallActive = active;
    statistics::Group::preDumpStats();
}
void
Fetch::setFeedback(StageLink<TimeStruct> *link)
{
    feedback = link;

    // Connect feedback at the first legal observation of each signal.
    feedback->bindFeedback(fromRename, renameToFetchDelay);
    feedback->bindFeedback(previousEdge, 1);

    // Create a wire to send information to BAC. There is no delay between
    // the BAC and fetch stage as the BAC stage does the PC updated
    // functionality and holds the branch predictor.
    feedback->bind(toBAC);
    feedback->bind(fromBAC);
}

void
Fetch::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
Fetch::setBACandFTQPtr(BAC *bac_ptr, FTQ *ftq_ptr)
{
    // Set pointer to the fetch target queue
    bac = bac_ptr;
    ftq = ftq_ptr;
}

void
Fetch::startupStage()
{
    assert(bac != nullptr);
    assert(ftq != nullptr);
    resetStage();

    // Fetch needs to start fetching instructions at the very beginning,
    // so it must start up in active state.
    switchToActive();
}

void
Fetch::clearStates(ThreadID tid)
{
    discardByteRequests(tid);
    noTargetBranch[tid] = 0;
    takenTargetBlock[tid].reset();
    lateHoldSequences[tid].clear();
    btbReadyCycle[tid] = 0;
    frontend->reset();
    expansionTemplate.reset();
    memoryExpansionGroup.reset();
    deliveryExpansionGroup.reset();
    pendingMemoryExpansion.clear();
    fetchStatus[tid] = Running;
    set(pc[tid], cpu->pcState(tid));
    decodedBoundary[tid] = nullptr;
    boundaryReadyCycle[tid] = 0;
    dsbMissExposed[tid].reset();
    dsbPredecessor[tid].reset();
    decoder[tid]->reset();
    fetchOffset[tid] = 0;
    clearCodeDecode(tid);
    macroop[tid] = NULL;
    macroInstances[tid] = 0;
    delayedCommit[tid] = false;
    memReq[tid] = NULL;
    stalls[tid].rename = false;
    stalls[tid].drain = false;
    fetchBufferPC[tid] = 0;
    fetchBufferValid[tid] = false;

}

void
Fetch::resetStage()
{
    frontend->reset();
    expansionTemplate.reset();
    memoryExpansionGroup.reset();
    deliveryExpansionGroup.reset();
    pendingMemoryExpansion.clear();
    numInst = 0;
    interruptPending = false;
    panic_if(cacheBlocked, "Cannot reset Fetch while an I-cache retry is outstanding");


    // Setup PC and nextPC with initial state.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        discardByteRequests(tid);
        btbReadyCycle[tid] = 0;
        microcodeControl[tid] = 0;
        noTargetBranch[tid] = 0;
        takenTargetBlock[tid].reset();
        lateHoldSequences[tid].clear();
        fetchStatus[tid] = Running;
        set(pc[tid], cpu->pcState(tid));
        decodedBoundary[tid] = nullptr;
        boundaryReadyCycle[tid] = 0;
        dsbMissExposed[tid].reset();
        dsbPredecessor[tid].reset();
        decoder[tid]->reset();
        fetchOffset[tid] = 0;
        clearCodeDecode(tid);
        macroop[tid] = NULL;
        macroInstances[tid] = 0;

        delayedCommit[tid] = false;
        memReq[tid] = NULL;

        stalls[tid].rename = false;
        stalls[tid].drain = false;

        fetchBufferPC[tid] = 0;
        fetchBufferValid[tid] = false;
        byteLookahead[tid] = false;


    }

    wroteFeedback = false;
    _status = Inactive;
}

void
Fetch::processCacheCompletion(PacketPtr pkt)
{
    accountIcacheStalls();
    const auto &request = pkt->req;
    const ThreadID tid = cpu->contextToThread(request->contextId());
    const bool demand = request == memReq[tid];
    auto it = byteRequests.find(request);
    panic_if(it == byteRequests.end(), "Unowned instruction response");
    auto &state = it->second;
    const bool live = !state.progress.detached();
    const bool reusable = !state.evicted && !request->isUncacheable();
    if (live)
        state.progress.received();
    const auto epoch = state.epoch;
    const auto started = state.started;
    byteRequests.erase(it);
    byteBufferBlocked[tid].reset();

    // A promoted request has exactly the same ownership as a demand miss.
    // A revoked packet only closes the old request, even if the current PC
    // or block address now matches that request again.
    const bool pending = demand && fetchStatus[tid] == IcacheWaitResponse;
    const bool valid = live && (!demand || pending) &&
        validByteRequest(request, epoch);
    if (cpu->firstReads && cpu->memoryObservationActive) {
        // Observe the response before the frontend consumes the miss
        // bits. Retain detached and lookahead responses with their status.
        auto miss = request->getExtension<InstFetchMisses>();
        if (miss && miss->bits) {
            auto &stats = *cpu->firstReads;
            if (stats.responses < stats.MaxFetch) {
                auto row = stats.fetchMisses[stats.responses++];
                row[0] = curTick() - stats.start;
                // Preserve high-half code addresses exactly in a double.
                row[1] = request->getVaddr() & mask(48);
                row[2] = request->getPaddr();
                row[3] = miss->bits;
                row[4] = demand | (live << 1) | (valid << 2);
                row[5] = uint64_t(cpu->curCycle()) - started;
            } else {
                ++stats.fetchDropped;
            }
        }
    }
    if (valid) {
        assert(!cpu->switchedOut());
        std::optional<fastsim::fst::TranslationFragment> translation;
        if (cpu->instructionTranslationObservation) {
            const auto extension =
                request->getExtension<FunctionalTranslationExtension>();
            if (extension) translation = extension->fragment;
        }
        frontend->instructionBytes->complete(
            request->getVaddr(), request->getPaddr(),
            pkt->getConstPtr<uint8_t>(), fetchBufferSize,
            uint64_t(cpu->curCycle()), reusable,
            std::move(translation), request->getExtension<InstFetchMisses>());
        if (pending) fetchBufferValid[tid] = true;
    }
    if (pending) {
        fetchStatus[tid] = checkStall(tid) ? Blocked :
            valid ? IcacheAccessComplete : Running;
    } else if (demand || !live) {
        ++fetchStats.icacheSquashes;
    }
    if (pending || (!demand &&
                    (live || cpu->drainState() == DrainState::Draining))) {
        cpu->wakeCPU();
        switchToActive();
    } else if (!live) {
        // Releasing a detached packet can open a byte-request slot. Only
        // an active path can use that slot. Leave its Fetch state intact.
        cpu->wakePipeline();
    }
    if (valid) {
        request->setAccessLatency();
        cpu->ppInstAccessComplete->notify(pkt);
    }
    TaoTraceFrontendRegistry::noteTerminal(request,
        valid ? TaoTraceFrontendRegistry::Terminal::Response :
                TaoTraceFrontendRegistry::Terminal::SquashedResponse,
        uint64_t(curTick()));
    if (demand) memReq[tid] = nullptr;
    delete pkt;
}

void
Fetch::drainResume()
{
    for (ThreadID i = 0; i < numThreads; ++i) {
        if (!macroop[i] &&
            (decodedBoundary[i] || codeDecodeInProgress[i]))
            discardDecodedBoundary(i);
        stalls[i].rename = false;
        stalls[i].drain = false;
    }
}

void
Fetch::drainSanityCheck() const
{
    assert(isDrained());
    assert(retryPkt == NULL);
    assert(retryTid == InvalidThreadID);
    assert(!cacheBlocked);
    assert(!interruptPending);

    for (ThreadID i = 0; i < numThreads; ++i) {
        assert(!memReq[i]);
        assert(fetchStatus[i] == Idle || stalls[i].drain);
    }
    assert(byteRequests.empty());
}

bool
Fetch::isDrained() const
{
    if (cacheBlocked) return false;
    if (!byteRequests.empty()) return false;
    if (!frontend->empty()) return false;
    // A decoded boundary has no accepted operations or source credits. It is
    // discarded at drain stall/resume and must not prevent an idle thread
    // from draining.
    /* Make sure that threads are either idle of that the commit stage
     * has signaled that draining has completed by setting the drain
     * stall flag. This effectively forces the pipeline to be disabled
     * until the whole system is drained (simulation may continue to
     * drain other components).
     */
    for (ThreadID i = 0; i < numThreads; ++i) {
        // Return false if not idle or drain stalled
        if (fetchStatus[i] != Idle) {
            if (fetchStatus[i] == Blocked && stalls[i].drain)
                continue;
            else
                return false;
        }
    }

    return !delayedFault;
}

void
Fetch::takeOverFrom()
{
    assert(cpu->getInstPort().isConnected());
    resetStage();
    switchToActive();
}

void
Fetch::drainStall(ThreadID tid)
{
    assert(cpu->isDraining());
    assert(!stalls[tid].drain);
    DPRINTF(Drain, "%i: Thread drained.\n", tid);
    stalls[tid].drain = true;
    frontend->finishLookahead();
    if (!macroop[tid] &&
        (decodedBoundary[tid] || codeDecodeInProgress[tid]))
        discardDecodedBoundary(tid);
}

void
Fetch::wakeFromQuiesce()
{
    DPRINTF(Fetch, "Waking up from quiesce\n");
    // Hopefully this is safe
    // @todo: Allow other threads to wake from quiesce.
    fetchStatus[0] = Running;
}

void
Fetch::switchToActive()
{
    if (_status == Inactive) {
        DPRINTF(Activity, "Activating stage.\n");

        cpu->activateStage(CPU::FetchIdx);

        _status = Active;
    }
}

void
Fetch::switchToInactive()
{
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");

        cpu->deactivateStage(CPU::FetchIdx);

        _status = Inactive;
    }
}

bool
Fetch::ftqReady(ThreadID tid)
{
    // If the FTQ is empty, wait until it is available.
    // Need at least two cycles for now.
    if (!ftq->isHeadReady(tid)) {
        fetchStatus[tid] = FtqWait;
        return false;
    }
    return true;
}

bool
Fetch::fetchCacheLine(Addr vaddr, ThreadID tid, Addr pc, bool lookahead)
{
    Fault fault = NoFault;

    assert(!cpu->switchedOut());
    if (memReq[tid])
        return false;

    // @todo: not sure if these should block translation.
    //AlphaDep
    if (checkInterrupt(pc) && !delayedCommit[tid]) {
        // Hold off fetch from getting new instructions when:
        // Cache is blocked, or
        // while an interrupt is pending and we're not in PAL mode, or
        // fetch is switched out.
        DPRINTF(Fetch, "[tid:%i] Can't fetch cache line, interrupt pending\n",
                tid);
        return false;
    }

    // Align the fetch address to the start of a fetch buffer segment.
    Addr fetchBufferBlockPC = fetchBufferAlignPC(vaddr);

    DPRINTF(Fetch, "[tid:%i] Fetching cache line %#x for addr %#x\n",
            tid, fetchBufferBlockPC, vaddr);

    for (auto it = byteRequests.begin(); it != byteRequests.end(); ++it) {
        const auto &request = it->first;
        if (it->second.progress.detached() ||
            cpu->contextToThread(request->contextId()) != tid ||
            request->getVaddr() != fetchBufferBlockPC)
            continue;
        if (lookahead)
            return false;
        // Once decode needs these bytes, the existing predicted request
        // owns demand completion, including its architectural fault.
        // Otherwise repeated predicted faults can prevent demand from
        // ever issuing and leave an active CPU with no retirement.
        memReq[tid] = request;
        it->second.needsBytes |= !canUseTemplate(tid, pc);
        acquiredDemand = true;
        byteLookahead[tid] = false;
        fetchBufferPC[tid] = fetchBufferBlockPC;
        fetchBufferValid[tid] = false;
        if (it->second.progress.issued()) {
            fetchStatus[tid] = IcacheWaitResponse;
            lastIcacheStall[tid] = curTick();
        } else if (it->second.progress.retrying()) {
            fetchStatus[tid] = IcacheWaitRetry;
        } else {
            fetchStatus[tid] = ItlbWait;
        }
        return true;
    }
    // Setup the memReq to do a read of the first instruction's address.
    // Set the appropriate read size and flags as well.
    // Build request here.
    RequestPtr mem_req = std::make_shared<Request>(
        fetchBufferBlockPC, fetchBufferSize,
        Request::INST_FETCH, cpu->instRequestorId(), pc,
        cpu->thread[tid]->contextId());

    TaoTraceFrontendRegistry::noteRequestStart(
        mem_req, cpu->inUserMode(tid),
        fetchBufferValid[tid], fetchBufferBlockPC == fetchBufferPC[tid],
        uint64_t(curTick()));

    mem_req->taskId(cpu->taskId());

    memReq[tid] = mem_req;
    acquiredDemand = !lookahead;
    byteLookahead[tid] = lookahead;

    // Initiate translation of the icache block
    fetchStatus[tid] = ItlbWait;
    // A resident DSB template only needs an Execute translation to validate
    // its code lease, including either half of a cross-block template.
    const bool fetch_bytes = !canUseTemplate(tid, pc);
    startInstructionTranslation(mem_req, tid, fetch_bytes);
    return true;
}

void
Fetch::startInstructionTranslation(const RequestPtr &request, ThreadID tid,
                                   bool fetch_bytes)
{
    if (cpu->collectFetchMisses)
        request->setExtension(
            std::make_shared<InstFetchMisses>(cpu->inUserMode(tid)));
    auto [entry, added] = byteRequests.emplace(request, ByteRequest{
        frontend->translationEpoch(), nextByteRequestOrder++,
        uint64_t(cpu->curCycle()), fetch_bytes});
    panic_if(!added, "Duplicate instruction translation");
    entry->second.progress.translate();
    if (fetch_bytes) {
        if (auto *peer = dynamic_cast<L1DataAccessPort *>(&icachePort.getPeer()))
            peer->prepareInstructionLookup(request);
    }
    cpu->mmu->translateTiming(request, cpu->thread[tid]->getTC(),
                             new FetchTranslation(this, request),
                             BaseMMU::Execute);
}

bool
Fetch::FetchTranslation::squashed() const
{
    // Redirects revoke demand and predicted-byte request identities. Let the
    // walker discard their queued translations rather than repeatedly walking
    // abandoned paths under later CR3 contexts ahead of the live demand.
    const auto entry = fetch->byteRequests.find(request);
    return entry == fetch->byteRequests.end() ||
        entry->second.epoch != fetch->frontend->translationEpoch();
}

void
Fetch::FetchTranslation::finish(const Fault &fault, const RequestPtr &req,
                                gem5::ThreadContext *tc, BaseMMU::Mode mode)
{
    assert(mode == BaseMMU::Execute);
    // Retrying delivery of a deferred fault is not another MMU response.
    TaoTraceFrontendRegistry::noteTranslationComplete(req);
    fetch->finishTranslation(fault, req);
    delete this;
}

void
Fetch::deliverTranslationFault(ThreadID tid, const Fault &fault)
{
    const PCStateBase &fetch_pc = *pc[tid];

    DPRINTF(Fetch, "[tid:%i] Translation faulted, building noop.\n", tid);
    // We will use a nop in order to carry the fault.
    auto record = std::make_unique<FrontendRecord>(
        cpu, tid, nopStaticInstPtr, nullptr, fetch_pc,
        FrontendSource::Mite, OrderingForm::None, false);
    // The fault carrier does not advance through the predictor.
    record->predictedPC.reset(fetch_pc.clone());
    record->notAnInstruction = true;
    record->fault = fault;
    std::vector<FrontendRecordPtr> records;
    records.push_back(std::move(record));
    frontend->submit(FrontendSource::Mite, std::move(records), 0, {},
                     uint64_t(cpu->curCycle()));
    wroteFeedback = true;

    DPRINTF(Activity, "Activity this cycle.\n");
    cpu->activityThisCycle();

    fetchStatus[tid] = TrapPending;

    DPRINTF(Fetch, "[tid:%i] Blocked, need to handle the trap.\n", tid);
    DPRINTF(Fetch, "[tid:%i] fault (%s) detected @ PC %s.\n", tid,
            fault->name(), *pc[tid]);
    _status = updateFetchStatus();
}

void
Fetch::finishTranslation(const Fault &fault, const RequestPtr &mem_req)
{
    accountIcacheStalls();
    const ThreadID tid = cpu->contextToThread(mem_req->contextId());
    const Addr fetchBufferBlockPC = mem_req->getVaddr();
    const auto entry = byteRequests.find(mem_req);
    const bool tracked = entry != byteRequests.end();
    const bool predicted = tracked && mem_req != memReq[tid];

    using Terminal = TaoTraceFrontendRegistry::Terminal;
    const auto finish = [&](Terminal reason) {
        TaoTraceFrontendRegistry::noteTerminal(mem_req, reason,
                                               uint64_t(curTick()));
        if (tracked) {
            auto &progress = entry->second.progress;
            if (reason == Terminal::TranslationFault ||
                reason == Terminal::NoGoodAddress) {
                progress.fault();
            } else if (reason == Terminal::DsbValidation) {
                progress.localComplete();
            } else {
                progress.detach();
            }
            byteRequests.erase(entry);
            byteBufferBlocked[tid].reset();
            // A failed prediction reopens the translation port but
            // sends no I-cache packet. There is no later response to
            // wake a parked core for the next lookahead opportunity.
            if (predicted)
                cpu->wakePipeline();
        }
        if (mem_req == memReq[tid]) {
            memReq[tid] = nullptr;
        }
    };

    // An abandoned request cannot restart a suspended thread.
    if (!predicted &&
        (fetchStatus[tid] != ItlbWait || mem_req != memReq[tid])) {
        finish(Terminal::TranslationSquash);
        ++fetchStats.tlbSquashes;
        return;
    }
    panic_if(!tracked, "Live untracked instruction translation");
    assert(!cpu->switchedOut());
    if (!predicted) {
        cpu->wakeCPU();
    }

    // Each path that falls through releases a live demand without sending
    // an I-cache packet. A stale translation must not inspect its address.
    if (entry->second.epoch != frontend->translationEpoch()) {
        finish(Terminal::TranslationSquash);
    } else if (fault != NoFault) {
        if (!predicted && !byteLookahead[tid]) {
            // A synchronous fault cannot overtake this edge's older batch.
            const bool full = frontendBatchPending ||
                !frontend->canAccept(FrontendSource::Mite);
            if (full) {
                panic_if(delayedFault, "Duplicate delayed fetch fault");
                delayedFault.emplace(DelayedFault{
                    fault, mem_req, uint64_t(cpu->curCycle()) + 1});
                cpu->wakePipeline();
            } else {
                finish(Terminal::TranslationFault);
                deliverTranslationFault(tid, fault);
            }
            return;
        }
        finish(Terminal::TranslationFault);
        if (!predicted) {
            byteLookahead[tid] = false;
        }
    } else if (pendingCodeWrite(tid, mem_req->getPaddr())) {
        finish(Terminal::TranslationSquash);
    } else if (!cpu->system->isMemAddr(mem_req->getPaddr())) {
        finish(predicted ? Terminal::TranslationSquash
                         : Terminal::NoGoodAddress);
        if (!predicted) {
            warn("Address %#x outside physical memory, stopping fetch\n",
                 mem_req->getPaddr());
            fetchStatus[tid] = NoGoodAddr;
        }
        return;
    } else {
        entry->second.progress.translated();
        std::optional<fastsim::fst::TranslationFragment> translation;
        if (cpu->instructionTranslationObservation) {
            const auto extension =
                mem_req->getExtension<FunctionalTranslationExtension>();
            if (extension) {
                translation = extension->fragment;
            }
        }
        frontend->translated(fetchBufferBlockPC, mem_req->getPaddr(),
                             std::move(translation),
                             mem_req->getExtension<InstFetchMisses>());
        if (predicted && !entry->second.needsBytes) {
            finish(Terminal::DsbValidation);
            return;
        }
        if (predicted) {
            cpu->wakeCPU();
            switchToActive();
            byteSelectionNeeded = true;
            return;
        }
        if (!canUseTemplate(tid, byteLookahead[tid] ? mem_req->getPC()
                                                   : pc[tid]->instAddr())) {
            fetchBufferPC[tid] = fetchBufferBlockPC;
            fetchBufferValid[tid] = false;
            byteSelectionNeeded = true;
            return;
        }
        // An Execute lease on a DSB hit consumes no I-cache packet.
        finish(Terminal::DsbValidation);
    }

    if (!predicted) {
        fetchStatus[tid] = Running;
        _status = updateFetchStatus();
    }
}

void
Fetch::correctDirectTarget(const DynInstPtr &branch, ThreadID tid)
{
    const auto seq_num = branch->seqNum;
    doSquash(branch->readPredTarg(), branch, tid);
    lateHoldSequences[tid].erase(lateHoldSequences[tid].lower_bound(seq_num),
                                 lateHoldSequences[tid].end());
    cpu->recoveryStats.restarted(tid);

    frontend->redirect(seq_num);
}

void
Fetch::squashFromCommit(const PCStateBase &new_pc, const InstSeqNum seq_num,
                        DynInstPtr squashInst, ThreadID tid)
{
    DPRINTF(Fetch, "[tid:%i] Squash from commit.\n", tid);

    doSquash(new_pc, squashInst, tid);
    lateHoldSequences[tid].erase(lateHoldSequences[tid].lower_bound(seq_num),
                                 lateHoldSequences[tid].end());
    cpu->recoveryStats.restarted(tid);

    if (squashInst && squashInst->isSquashAfter() &&
        squashInst->isSerializing()) {
        // A serializing instruction requires later code to be fetched after
        // it completes, including bytes and templates fetched speculatively.
        fetchBufferValid[tid] = false;
        invalidateTranslations();
    }

    frontend->redirect(seq_num, previousEdge->commitInfo[tid].restoreAllocator);
}

void
Fetch::doSquash(const PCStateBase &new_pc, const DynInstPtr squashInst,
        ThreadID tid)
{
    accountIcacheStalls();
    memoryExpansionGroup.reset();
    deliveryExpansionGroup.reset();
    pendingMemoryExpansion.clear();
    btbReadyCycle[tid] = 0;
    microcodeControl[tid] = 0;
    noTargetBranch[tid] = 0;
    takenTargetBlock[tid].reset();
    decodedBoundary[tid] = nullptr;
    boundaryReadyCycle[tid] = 0;
    dsbMissExposed[tid].reset();
    dsbPredecessor[tid].reset();
    DPRINTF(Fetch, "[tid:%i] Squashing, setting PC to: %s.\n",
            tid, new_pc);

    TaoTraceFrontendRegistry::noteSquash(
        uint32_t(cpu->thread[tid]->contextId()), memReq[tid] != nullptr);
    discardByteRequests(tid);

    set(pc[tid], new_pc);
    fetchOffset[tid] = 0;
    clearCodeDecode(tid);
    if (squashInst && squashInst->pcState().instAddr() == new_pc.instAddr() &&
        !squashInst->isLastMicroop()) {
        macroop[tid] = squashInst->macroop;
        macroInstances[tid] = squashInst->macroInstance;
    } else {
        macroop[tid] = NULL;
        macroInstances[tid] = 0;
    }
    decoder[tid]->reset();
    expansionTemplate.reset();
    expansionSource = FrontendSource::Mite;
    decodeCanReuse = true;

    fetchStatus[tid] = Squashing;
    byteLookahead[tid] = false;

    // Empty fetch queue

    // microops are being squashed, it is not known wheather the
    // youngest non-squashed microop was  marked delayed commit
    // or not. Setting the flag to true ensures that the
    // interrupts are not handled when they cannot be, though
    // some opportunities to handle interrupts may be missed.
    delayedCommit[tid] = true;

    fetchStats.status[Squashing]++;
}

void
Fetch::bacResteer(const PCStateBase &new_pc, ThreadID tid)
{
    DPRINTF(Fetch, "[tid:%i] Resteer BAC to PC: %s\n", tid, new_pc);

    toBAC->fetchInfo[tid].squash = true;
    set(toBAC->fetchInfo[tid].nextPC, new_pc);
    wroteFeedback = true;
    // Also invalidate FTQ. Shall be fixed from BAC.
    ftq->invalidate(tid);
}

bool
Fetch::checkStall(ThreadID tid) const
{
    bool ret_val = false;

    if (stalls[tid].drain) {
        assert(cpu->isDraining());
        DPRINTF(Fetch,"[tid:%i] Drain stall detected.\n",tid);
        ret_val = true;
    }

    return ret_val;
}

Fetch::FetchStatus
Fetch::updateFetchStatus()
{
    if (frontend->instructionBytes->requestDepth > 1 &&
        !byteRequests.empty()) {
        if (_status == Inactive) cpu->activateStage(CPU::FetchIdx);
        return Active;
    }
    if (!frontend->empty()) {
        if (_status == Inactive) cpu->activateStage(CPU::FetchIdx);
        return Active;
    }
    //Check Running
    for (ThreadID tid : *activeThreads) {
        if (fetchStatus[tid] == Running ||
            fetchStatus[tid] == Squashing ||
            fetchStatus[tid] == IcacheAccessComplete ||
            (byteLookahead[tid] &&
             (fetchStatus[tid] == ItlbWait ||
              fetchStatus[tid] == IcacheWaitResponse ||
              fetchStatus[tid] == IcacheWaitRetry))) {

            if (_status == Inactive) {
                DPRINTF(Activity, "[tid:%i] Activating stage.\n",tid);

                if (fetchStatus[tid] == IcacheAccessComplete) {
                    DPRINTF(Activity, "[tid:%i] Activating fetch due to cache"
                            "completion\n",tid);
                }

                cpu->activateStage(CPU::FetchIdx);
            }

            return Active;
        }
    }

    // Stage is switching from active to inactive, notify CPU of it.
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");

        cpu->deactivateStage(CPU::FetchIdx);
    }

    return Inactive;
}

void
Fetch::receiveSignals()
{
    accountIcacheStalls();

    acquiredDemand = false;
    heldTemplateHit = false;
    wroteFeedback = false;

    for (ThreadID tid : *activeThreads) {
        applyRedirect(tid);
    }

    // A simultaneous redirect invalidates the old request before a
    // deferred fault can consume a delivery slot.
    if (delayedFault && delayedFault->ready <= uint64_t(cpu->curCycle())) {
        auto pending = std::move(*delayedFault);
        delayedFault.reset();
        finishTranslation(pending.fault, pending.request);
    }

    if (FullSystem) {
        if (previousEdge->commitInfo[0].interruptPending) {
            interruptPending = true;
        }

        if (previousEdge->commitInfo[0].clearInterrupt) {
            interruptPending = false;
        }
    }

}

InstructionBytes::Wait
Fetch::byteWait() const
{
    bool translation = fetchStatus[0] == ItlbWait;
    bool response = fetchStatus[0] == IcacheWaitResponse;
    bool retry = fetchStatus[0] == IcacheWaitRetry;
    const auto demand = byteRequests.find(memReq[0]);
    if (demand != byteRequests.end() &&
        demand->second.progress.maySend()) {
        translation = false;
        retry |= cacheBlocked;
    }
    const Addr address = pc[0]->instAddr() + fetchOffset[0];
    if (!frontend->instructionBytes->contains(address)) {
        for (const auto &[request, state] : byteRequests) {
            const auto &progress = state.progress;
            if (progress.detached() ||
                request->getVaddr() != fetchBufferAlignPC(address)) continue;
            retry |= progress.maySend() && cacheBlocked;
            response |= progress.issued();
            translation |= progress.translating();
            break;
        }
    }
    return {translation, response, retry};
}

void
Fetch::supplyRename()
{
    frontend->instructionBytes->waiting(byteWait());
    frontend->advance(uint64_t(cpu->curCycle()), stalls[0].rename,
        fromRename->renameInfo[0], *this, !lateHoldSequences[0].empty() ||
           fromBAC->bacInfo[0].holdFetch ||
           cpu->renameRedirectPending(0));
}

void
Fetch::requestBytes()
{
    if (lateHoldSequences[0].empty() &&
        !fromBAC->bacInfo[0].holdFetch &&
        !fromBAC->bacInfo[0].holdDecodeOnly &&
        !cpu->renameRedirectPending(0))
        fetchFrontend();

    sendReadyByteRequests();
    _status = updateFetchStatus();

    if (wroteFeedback)
        cpu->activityThisCycle();
    fetchStats.nisnDist.sample(numInst);
    numInst = 0;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        TaoTraceFrontendRegistry::noteStatusCycle(
            uint32_t(cpu->thread[tid]->contextId()),
            static_cast<unsigned>(fetchStatus[tid]));
    }
}

void
Fetch::applyRedirect(ThreadID tid)
{
    if (fromRename->renameBlock[tid]) stalls[tid].rename = true;
    if (fromRename->renameUnblock[tid]) stalls[tid].rename = false;

    auto &status = fetchStatus[tid];
    const auto &commit = previousEdge->commitInfo[tid];
    const auto &direct = previousEdge->directCorrection[tid];
    const auto &target = fromBAC->bacInfo[tid];
    auto &held = lateHoldSequences[tid];

    // Commit, then traps, then a direct target repair take priority over
    // decode. Account late releases even on a redirect edge.
    bool redirected = true;
    if (commit.squash) {
        squashFromCommit(*commit.pc, commit.doneSeqNum, commit.squashInst,
                         tid);
    } else if (commit.trapPending) {
        status = TrapPending;
    } else if (target.frontendRedirect && target.redirectTarget) {
        doSquash(*target.redirectTarget, nullptr, tid);
        held.erase(held.lower_bound(target.redirectSequence), held.end());
        frontend->redirect(target.redirectSequence);
    } else {
        redirected = false;
        if (target.correctionInst) {
            held.insert(target.correctionInst->seqNum);
        }
        if (noTargetBranch[tid] &&
            target.resolvedNoTarget == noTargetBranch[tid]) {
            noTargetBranch[tid] = 0;
            if (ftq->isLocked(tid)) {
                bacResteer(*pc[tid], tid);
            }
        }
    }
    for (InstSeqNum sequence : commit.releaseLateSequences) {
        held.erase(sequence);
    }
    if (redirected) {
        return;
    }

    if (direct && status != Squashing) {
        correctDirectTarget(direct, tid);
    } else if (checkStall(tid) && status != IcacheWaitResponse &&
               status != IcacheWaitRetry && status != ItlbWait &&
               status != FtqWait && status != QuiescePending) {
        status = Blocked;
    } else if (status == Blocked || status == Squashing) {
        status = ftq->isEmpty(tid) ? FtqWait : Running;
    } else if (status == FtqWait && ftq->isHeadReady(tid)) {
        status = Running;
    }
}

void
Fetch::recvReqRetry()
{
    panic_if(!cacheBlocked, "Unsolicited instruction port retry");
    byteSelectionNeeded |= retryPkt != nullptr;
    // Cancellation can remove the packet, but the blocked port still
    // belongs to this callback until the peer grants a retry.
    cacheBlocked = false;
    cpu->wakeCPU();
    switchToActive();
}

ThreadID
Fetch::getFetchingThread()
{
    if (activeThreads->empty())
        return InvalidThreadID;
    const auto status = fetchStatus[0];
    if (status == Running || status == IcacheAccessComplete || status == Idle ||
        (byteLookahead[0] && (status == ItlbWait ||
         status == IcacheWaitResponse || status == IcacheWaitRetry)))
        return 0;
    return InvalidThreadID;
}

void
Fetch::profileStall(ThreadID tid)
{
    DPRINTF(Fetch,"There are no more threads available to fetch from.\n");

    // @todo Per-thread stats

    if (stalls[tid].drain) {
        ++fetchStats.pendingDrainCycles;
        DPRINTF(Fetch, "Fetch is waiting for a drain!\n");
    } else if (activeThreads->empty()) {
        ++fetchStats.noActiveThreadStallCycles;
        DPRINTF(Fetch, "Fetch has no active thread!\n");
    } else if (fetchStatus[tid] == Blocked) {
        fetchStats.status[Blocked]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is blocked!\n", tid);
    } else if (fetchStatus[tid] == Squashing) {
        fetchStats.status[Squashing]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is squashing!\n", tid);
    } else if (fetchStatus[tid] == IcacheWaitResponse) {
        cpu->fetchStats[tid]->icacheStallCycles++;
        fetchStats.status[IcacheWaitResponse]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting cache response!\n",
                tid);
    } else if (fetchStatus[tid] == ItlbWait) {
        fetchStats.status[ItlbWait]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting ITLB walk to "
                "finish!\n", tid);
    } else if (fetchStatus[tid] == FtqWait) {
        fetchStats.status[FtqWait]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for the BPU to fill FTQ!\n",
                tid);
    } else if (fetchStatus[tid] == TrapPending) {
        fetchStats.status[TrapPending]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for a pending trap!\n",
                tid);
    } else if (fetchStatus[tid] == QuiescePending) {
        fetchStats.status[QuiescePending]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for a pending quiesce "
                "instruction!\n", tid);
    } else if (fetchStatus[tid] == IcacheWaitRetry) {
        fetchStats.status[IcacheWaitRetry]++;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for an I-cache retry!\n",
                tid);
    } else if (fetchStatus[tid] == NoGoodAddr) {
        fetchStats.status[NoGoodAddr]++;
        DPRINTF(Fetch, "[tid:%i] Fetch predicted non-executable address\n",
                tid);
    } else {
        DPRINTF(Fetch, "[tid:%i] Unexpected fetch stall reason "
            "(Status: %i)\n",
            tid, fetchStatus[tid]);
    }
}

bool
Fetch::IcachePort::recvTimingResp(PacketPtr pkt)
{
    DPRINTF(O3CPU, "Fetch unit received timing\n");
    // We shouldn't ever get a cacheable block in Modified state
    assert(pkt->req->isUncacheable() ||
           !(pkt->cacheResponding() && !pkt->hasSharers()));
    fetch->processCacheCompletion(pkt);

    return true;
}

void
Fetch::IcachePort::recvReqRetry()
{
    fetch->recvReqRetry();
}

} // namespace o3
} // namespace gem5
