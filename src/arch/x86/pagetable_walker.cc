/*
 * Copyright (c) 2012 ARM Limited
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
 * Copyright (c) 2007 The Hewlett-Packard Development Company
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

#include "arch/x86/pagetable_walker.hh"

#include <algorithm>
#include <memory>
#include <utility>

#include "arch/x86/faults.hh"
#include "arch/x86/isa.hh"
#include "arch/x86/pagetable.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/tlb.hh"
#include "base/bitfield.hh"
#include "base/trie.hh"
#include "cpu/base.hh"
#include "cpu/thread_context.hh"
#include "debug/PageTableWalker.hh"
#include "mem/functional_translation.hh"
#include "mem/inst_fetch_misses.hh"
#include "mem/packet_access.hh"
#include "mem/request.hh"
#include "sim/faults.hh"

namespace gem5
{

namespace X86ISA {

Walker::PageTableStats::PageTableStats(Walker *parent)
    : statistics::Group(parent, "pageTable"),
      ADD_STAT(reads, statistics::units::Count::get(),
               "Physical paging-structure reads accepted by the port"),
      ADD_STAT(replies, statistics::units::Count::get(),
               "Physical paging-structure read replies, including cancelled walks"),
      ADD_STAT(accessedWrites, statistics::units::Count::get(),
               "Accepted conditional updates of the Accessed flag"),
      ADD_STAT(accessedReplies, statistics::units::Count::get(),
               "Conditional Accessed update replies"),
      ADD_STAT(dirtyWrites, statistics::units::Count::get(),
               "Accepted conditional leaf updates setting the Dirty flag"),
      ADD_STAT(dirtyReplies, statistics::units::Count::get(),
               "Conditional Dirty update replies"),
      ADD_STAT(dirtyReplays, statistics::units::Count::get(),
               "Oldest stores requiring a clean translation to be rechecked"),
      ADD_STAT(updateRestarts, statistics::units::Count::get(),
               "Live walks restarted after another writer changed the entry"),
      ADD_STAT(accessedReplays, statistics::units::Count::get(),
               "Data translations returning ReExec after a leaf Accessed assist")
{}

Walker::ItlbStats::ItlbStats(Walker *parent)
    : statistics::Group(parent, "ITLB_MISSES"), owner(parent),
      ADD_STAT(WALK_COMPLETED_4K, statistics::units::Count::get(),
               "Completed instruction walks with an identified 4 KiB leaf"),
      ADD_STAT(WALK_COMPLETED_2M_4M, statistics::units::Count::get(),
               "Completed instruction walks with an identified 2 or 4 MiB leaf"),
      ADD_STAT(WALK_COMPLETED, statistics::units::Count::get(),
               "Completed modeled instruction walks including faults"),
      ADD_STAT(WALK_COMPLETED_1G, statistics::units::Count::get(),
               "Completed instruction walks with an identified 1 GiB leaf"),
      ADD_STAT(unclassifiedCompleted, statistics::units::Count::get(),
               "Completed instruction walks ending before leaf size was established"),
      ADD_STAT(faultCompleted, statistics::units::Count::get(),
               "Completed instruction walks ending in a fault"),
      ADD_STAT(WALK_ACTIVE, statistics::units::Cycle::get(),
               "Cycles with an instruction walk in service"),
      ADD_STAT(WALK_PENDING, statistics::units::Cycle::get(),
               "Integral of instruction walks in service; excludes queue"),
      ADD_STAT(COALESCED_REQUESTS, statistics::units::Count::get(),
               "Model instruction translations joined to an in-flight walk")
{}

Walker::DtlbWalkStats::DtlbWalkStats(Walker *parent, const char *name,
                                    BaseMMU::Mode mode)
    : statistics::Group(parent, name), owner(parent),
      ADD_STAT(WALK_COMPLETED, statistics::units::Count::get(),
               "Completed timing demand walks, including faults and completed speculation"),
      ADD_STAT(WALK_COMPLETED_4K, statistics::units::Count::get(),
               "Completed demand walks with an identified 4 KiB leaf"),
      ADD_STAT(WALK_COMPLETED_2M_4M, statistics::units::Count::get(),
               "Completed demand walks with an identified 2 or 4 MiB leaf"),
      ADD_STAT(WALK_COMPLETED_1G, statistics::units::Count::get(),
               "Completed demand walks with an identified 1 GiB leaf"),
      ADD_STAT(unclassifiedCompleted, statistics::units::Count::get(),
               "Completed demand walks ending before leaf size was established"),
      ADD_STAT(faultCompleted, statistics::units::Count::get(),
               "Completed demand walks ending in a fault"),
      ADD_STAT(userCompleted, statistics::units::Count::get(),
               "Walks initiated from CPL3 and completed"),
      ADD_STAT(kernelCompleted, statistics::units::Count::get(),
               "Walks initiated outside CPL3 and completed"),
      ADD_STAT(faultRechecks, statistics::units::Count::get(),
               "Completed user data fault confirmation walks"),
      ADD_STAT(dirtyCompleted, statistics::units::Count::get(),
               "Completed walks requested by dirty-bit service"),
      ADD_STAT(entryChecks, statistics::units::Count::get(),
               "Completed write checks in the privilege-entry microprogram"),
      ADD_STAT(WALK_ACTIVE, statistics::units::Cycle::get(),
               "Cycles with at least one demand walk in service"),
      ADD_STAT(WALK_PENDING, statistics::units::Cycle::get(),
               "Integral of demand walks in service; excludes queued requests"),
      ADD_STAT(WALK_PENDING_GE_2, statistics::units::Cycle::get(),
               "Cycles with at least two active demand leaders"),
      ADD_STAT(WALK_PENDING_GE_3, statistics::units::Cycle::get(),
               "Cycles with at least three active demand leaders"),
      ADD_STAT(WALK_PENDING_GE_4, statistics::units::Cycle::get(),
               "Cycles with at least four active demand leaders"),
      ADD_STAT(WALK_PENDING_GE_5, statistics::units::Cycle::get(),
               "Cycles with at least five active demand leaders"),
      ADD_STAT(pteReadCycles, statistics::units::Cycle::get(),
               "PTE read acceptance to response, charged at response"),
      ADD_STAT(responseDelayCycles, statistics::units::Cycle::get(),
               "Processing delay charged on PTE response arrival"),
      ADD_STAT(slotReleaseCycles, statistics::units::Cycle::get(),
               "Reuse delay charged at slot release, outside WALK_PENDING"),
      ADD_STAT(COALESCED_REQUESTS, statistics::units::Count::get(),
               "Model translations joined to an in-flight walk"),
      ADD_STAT(oppositeModeJoins, statistics::units::Count::get(),
               "Demand followers joining a walk for the other data access mode"),
      ADD_STAT(oppositeModeResponses, statistics::units::Count::get(),
               "Completed walks supplying a leaf to a live opposite-mode follower"),
      ADD_STAT(oppositeModeQueued, statistics::units::Count::get(),
               "Opposite-mode joins before the leader starts service"),
      ADD_STAT(oppositeModeSameCycle, statistics::units::Count::get(),
               "Opposite-mode joins in the leader admission cycle"),
      ADD_STAT(unrequestedLoadFills, statistics::units::Count::get(),
               "Store walks offering a load leaf without a live read follower"),
      ADD_STAT(leadersQueued, statistics::units::Count::get(),
               "Demand walk leaders admitted, including immediate starts"),
      ADD_STAT(leadersStarted, statistics::units::Count::get(),
               "Demand walk leaders that started walker service"),
      ADD_STAT(queueCyclesToStart, statistics::units::Cycle::get(),
               "Elapsed time before service for demand leaders starting in the window"),
      ADD_STAT(queuedLeaders, statistics::units::Count::get(),
               "Demand walk leaders waiting for service at the observation endpoint"),
      ADD_STAT(activeLeaders, statistics::units::Count::get(),
               "Demand walk leaders in service at the observation endpoint"),
      ADD_STAT(pteReadResponses, statistics::units::Count::get(),
               "Real PTE read replies for timing demand walks; excludes synthetic prefix replies"),
      ADD_STAT(pteReadRequests, statistics::units::Count::get(),
               "Accepted real PTE reads for timing demand walks"),
      ADD_STAT(cancelledQueued, statistics::units::Count::get(),
               "Queued walk leaders cancelled before starting"),
      ADD_STAT(cancelledStarted, statistics::units::Count::get(),
               "Started walks stopped before a terminal page-table result"),
      ADD_STAT(sharedFaultRequests, statistics::units::Count::get(),
               "Live joined translations completed from the leader's page-table fault")
{
    queuedLeaders.functor([parent, mode] { return parent->queuedDataWalks(mode); });
    activeLeaders.functor([parent, mode] {
        return mode == BaseMMU::Read ? parent->activeDataLoads :
                                      parent->activeDataStores;
    });
}

Walker::DtlbLoadWalkOutcomeStats::DtlbLoadWalkOutcomeStats(Walker *parent)
    : statistics::Group(parent, "dtlbLoadWalkOutcome"),
      ADD_STAT(faultSquashed, statistics::units::Count::get(),
               "Load walks with walker fault and squashed translation at completion"),
      ADD_STAT(faultNotSquashed, statistics::units::Count::get(),
               "Load walks with walker fault and not squashed at completion"),
      ADD_STAT(noFaultSquashed, statistics::units::Count::get(),
               "Load walks without walker fault and squashed translation at completion"),
      ADD_STAT(noFaultNotSquashed, statistics::units::Count::get(),
               "Load walks without walker fault and not squashed at completion"),
      ADD_STAT(squashedLeaderWithLiveFollower, statistics::units::Count::get(),
               "Completed load walks with a squashed leader and a live follower")
{}

void
Walker::DtlbWalkStats::account(unsigned active, uint64_t elapsed)
{
    if (!active || !elapsed) return;
    WALK_ACTIVE += elapsed;
    WALK_PENDING += elapsed * active;
    if (active >= 2) WALK_PENDING_GE_2 += elapsed;
    if (active >= 3) WALK_PENDING_GE_3 += elapsed;
    if (active >= 4) WALK_PENDING_GE_4 += elapsed;
    if (active >= 5) WALK_PENDING_GE_5 += elapsed;
}

void
Walker::accountDataWalks()
{
    const uint64_t now = uint64_t(curCycle());
    const uint64_t elapsed = now - lastDataWalkCycle;
    dtlbLoadStats.account(activeDataLoads, elapsed);
    dtlbStoreStats.account(activeDataStores, elapsed);
    lastDataWalkCycle = now;
}

unsigned
Walker::queuedDataWalks(BaseMMU::Mode mode) const
{
    const bool pending = mode == BaseMMU::Write &&
        entryService.remaining && !entryService.slot;
    return pending + std::count_if(leaders.begin(), leaders.end(),
        [mode](const WalkerState *walk) {
            return walk->progress.queued() &&
                   walk->mode == mode && !walk->req->isPrefetch();
        });
}

void Walker::DtlbWalkStats::preDumpStats()
{
    owner->accountDataWalks();
    statistics::Group::preDumpStats();
}

void Walker::DtlbWalkStats::resetStats()
{
    owner->accountDataWalks();
    statistics::Group::resetStats();
}

void
Walker::accountInstructionWalks()
{
    const uint64_t now = uint64_t(curCycle());
    const uint64_t elapsed = now - lastInstructionWalkCycle;
    if (activeInstructionWalks) itlbStats.WALK_ACTIVE += elapsed;
    itlbStats.WALK_PENDING += elapsed * activeInstructionWalks;
    lastInstructionWalkCycle = now;
}

void Walker::ItlbStats::preDumpStats()
{
    owner->accountInstructionWalks();
    statistics::Group::preDumpStats();
}

void Walker::ItlbStats::resetStats()
{
    owner->accountInstructionWalks();
    statistics::Group::resetStats();
}

void
Walker::probePage(ThreadContext *tc, Addr page)
{
    assert(sys->isTimingMode() && !(page & 4095));
    for (auto *walk : leaders) {
        if (walk->tc == tc && (walk->req->getVaddr() >> 12) == page >> 12 &&
            walk->currentContext() && walk->hasLiveUsers())
            return;
    }

    // The normal demand queue orders by sequence number. Page probes
    // have no sequence number and follow waiting demand translations.
    auto req = std::make_shared<Request>(
        page, 1, Request::PREFETCH, requestorId, 0, tc->contextId());
    auto *walk = new WalkerState(this, nullptr, req);
    walk->initState(tc, BaseMMU::Read, true);
    walk->adjacent = true;
    walk->queuedAt = curCycle();
    queueLeader(walk);
}

bool
Walker::warmupProbe(ThreadContext *tc, Addr page, std::vector<Addr> &ptes)
{
    // Keep probe cancellation local. Reusing funcState would leave a
    // demand walk capable of terminating as a non-faulting probe.
    WalkerState probe(this, nullptr, nullptr, true);
    probe.initState(tc, BaseMMU::Read);
    probe.adjacent = true;
    unsigned bits;
    auto fault = probe.startFunctional(page, bits, nullptr, &ptes);
    if (fault != NoFault || !probe.leafReady || bits != 12)
        return false;
    tlb->insert(probe.entry.vaddr, probe.entry, probe.entry.pcid,
                true, BaseMMU::Read);
    tlb->insert(probe.entry.vaddr, probe.entry, probe.entry.pcid,
                false, BaseMMU::Write);
    return true;
}

void
Walker::queueLeader(WalkerState *walk)
{
    assert(walk->progress.queued());
    const auto &req = walk->req;
    if (walk->mode != BaseMMU::Execute && !req->isPrefetch()) {
        auto &stats = walk->mode == BaseMMU::Read ?
            dtlbLoadStats : dtlbStoreStats;
        walk->queuedAt = curCycle();
        ++stats.leadersQueued;
    }

    auto next = leaders.end();
    if (req->hasInstSeqNum()) {
        walk->admissionSeq = req->getReqInstSeqNum();
        next = std::find_if(leaders.begin(), leaders.end(),
            [&](const auto *other) {
                return walk->admissionSeq < other->admissionSeq;
            });
    }
    leaders.insert(next, walk);
    requestService(clockEdge());
}

void
Walker::confirmFault(ThreadContext *tc, InstSeqNum seq,
                     const std::shared_ptr<PendingDataFault> &owner)
{
    assert(!owner->issued && sys->isTimingMode());
    owner->issued = true;
    Request::Flags flags;
    if (owner->rmw)
        flags.set(Request::READ_MODIFY_WRITE);
    auto req = std::make_shared<Request>(owner->getAddress(), 1,
        flags, requestorId, 0, tc->contextId());
    req->setReqInstSeqNum(seq);
    auto *walk = new WalkerState(this, owner.get(), req);
    walk->faultOwner = owner;
    walk->initState(tc, owner->mode, true);
    queueLeader(walk);
}

void
Walker::startDirty(ThreadContext *tc,
                   const std::shared_ptr<DirtyPageReplay> &owner)
{
    assert(!owner->issued && sys->isTimingMode());
    owner->issued = true;
    ++pageTableStats.dirtyReplays;
    // Force a fresh leaf read without inventing an architectural INVLPG
    // or dropping unrelated paging-structure cache entries. Prevent pending
    // STLB responses from reinstalling an old clean translation.
    for (auto *bank = tlb; bank; bank = static_cast<TLB *>(bank->nextLevel())) {
        ++bank->invalidationGeneration;
        const Addr key = TLB::concAddrPcid(owner->va & ~Addr(4095), owner->pcid);
        for (auto mode : {BaseMMU::Read, BaseMMU::Write}) {
            if (auto *leaf = bank->lookup(key, false, mode))
                bank->removeEntry(leaf);
        }
    }
    auto req = std::make_shared<Request>(
        owner->va, 1, Request::Flags(), requestorId, 0, tc->contextId());
    auto *walk = new WalkerState(this, owner.get(), req);
    walk->dirtyOwner = owner;
    walk->initState(tc, BaseMMU::Write, true);
    queueLeader(walk);
}

void
Walker::arbitrateDataPair(WalkerState &walk)
{
    // Model competition between the two STLB demand ports before a
    // shared walk starts. An in-service request owns its slot to the end.
    if (walk.wasStarted() || walk.queuedAt != curCycle() ||
        walk.followers.size() != 1 || !walk.fromUser ||
        walk.dirtyOwner || walk.faultOwner)
        return;
    auto &other = walk.followers.front();
    const auto ordinary = [](const RequestPtr &request) {
        return request->hasInstSeqNum() && !request->isLockedRMW() &&
            !request->isAtomic() && !request->isLLSC() &&
            !request->isStrictlyOrdered() && !request->isUncacheable();
    };
    if (!ordinary(walk.req) || !ordinary(other.req) ||
        walk.translation->squashed() || other.translation->squashed())
        return;

    // The read side has priority on an idle walker, except that a store
    // arriving ahead of an independent read competes round-robin. Under
    // load, give the write side a turn when reads occupy the slots.
    const bool firstStore = walk.mode == BaseMMU::Write;
    const bool storeAhead = firstStore &&
        walk.req->getVaddr() != other.req->getVaddr();
    bool store;
    if (!activeDataLoads && !activeDataStores) {
        if (storeAhead)
            storeTurn = !storeTurn;
        store = storeAhead && storeTurn;
    } else {
        // A store already waiting in the walk queue also represents
        // write-side pressure. Let two independent read probes pass
        // before another write grant and bound write nominations when
        // all slots are busy. The current pair is already in leaders.
        store = !activeDataStores && activeDataLoads >= 2 &&
            queuedDataWalks(BaseMMU::Write) < 3u + unsigned(firstStore);
    }
    if (store == firstStore)
        return;

    // Keep the subpage's queue position and its single progress machine.
    // Permissions, fault addresses and callbacks travel with each request.
    std::swap(walk.req, other.req);
    std::swap(walk.translation, other.translation);
    std::swap(walk.mode, other.mode);
}

Fault
Walker::start(ThreadContext *tc, BaseMMU::Translation *translation,
              const RequestPtr &req, BaseMMU::Mode mode)
{
    if (!sys->isTimingMode()) {
        assert(leaders.empty());
        WalkerState walk(this, translation, req);
        walk.initState(tc, mode);
        return walk.startAtomic();
    }

    // Only join within a 4 KiB subpage, even for a later large-page leaf.
    // Simultaneous data demands arbitrate once, before slot allocation.
    const Addr page = req->getVaddr() >> 12;
    for (auto *walk : leaders) {
        if (walk->tc != tc || (walk->req->getVaddr() >> 12) != page)
            continue;
        if (walk->adjacent) {
            if (walk->withdrawProbeAt != MaxTick)
                continue;
            // Before admission a real demand takes priority and cancels
            // the probe. Once a slot owns the page, wait for its result.
            // Permission checks and fault handling remain per request.
            const HandyM5Reg m5reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
            if (!walk->currentContext() || !walk->fromUser || m5reg.cpl != 3 ||
                mode == BaseMMU::Execute || !req->hasInstSeqNum() ||
                req->isPrefetch() || req->isCacheMaintenance() ||
                req->isPTWalk() || req->isUncacheable() ||
                req->isStrictlyOrdered() || req->isReadModifyWrite() ||
                req->isLockedRMW() || req->isAtomic())
                continue;
            if (!walk->demandWaiting) {
                walk->demandWaiting = true;
            }
            if (!walk->wasStarted())
                continue;
        } else if (walk->req->isPrefetch() != req->isPrefetch()) {
            continue;
        }
        const bool opposite = walk->mode != mode;
        if (opposite && (!tlb->sprData() ||
                         walk->mode == BaseMMU::Execute ||
                         mode == BaseMMU::Execute || req->isPrefetch() ||
                         req->isCacheMaintenance() ||
                         walk->req->isCacheMaintenance()))
            continue;
        if (!walk->currentContext() || !walk->hasLiveUsers())
            continue;

        walk->followers.emplace_back(req, translation, mode, curCycle());
        if (opposite && !walk->adjacent)
            arbitrateDataPair(*walk);
        const auto &joined = walk->followers.back();
        if (auto facts = joined.req->getExtension<TranslationMissExtension>();
            facts && facts->stlbMiss) {
            facts->stlbWalkFollower = true;
        }
        DPRINTF(PageTableWalker, "Joining %s walk vaddr %#x leader %#x\n",
                walk->wasStarted() ? "active" : "queued",
                joined.req->getVaddr(), walk->req->getVaddr());
        if (mode == BaseMMU::Execute) {
            ++itlbStats.COALESCED_REQUESTS;
        } else {
            auto &stats = joined.mode == BaseMMU::Read ?
                dtlbLoadStats : dtlbStoreStats;
            ++stats.COALESCED_REQUESTS;
            if (opposite) {
                ++stats.oppositeModeJoins;
                if (!walk->wasStarted())
                    ++stats.oppositeModeQueued;
                if (walk->queuedAt == curCycle())
                    ++stats.oppositeModeSameCycle;
            }
        }
        return NoFault;
    }

    auto *leader = new WalkerState(this, translation, req);
    leader->initState(tc, mode, true);
    queueLeader(leader);
    return NoFault;
}

Fault
Walker::startFunctional(ThreadContext * _tc, Addr &addr, unsigned &logBytes,
              BaseMMU::Mode _mode, TlbEntry *leaf, std::vector<Addr> *warmPtes)
{
    funcState.initState(_tc, _mode);
    return funcState.startFunctional(addr, logBytes, leaf, warmPtes);
}

bool
Walker::WalkerPort::recvTimingResp(PacketPtr pkt)
{
    return walker->recvTimingResp(pkt);
}

bool
Walker::recvTimingResp(PacketPtr pkt)
{
    Cycles delay(0);
    if (pkt->isWrite()) {
        const auto *sender = pkt->findNextSenderState<WalkerSenderState>();
        const auto *walk = sender->senderWalk;
        if (walk->dirtyOwner && walk->leafReady)
            ++pageTableStats.dirtyReplies;
        else
            ++pageTableStats.accessedReplies;
    } else if (pkt->isRead()) {
        ++pageTableStats.replies;
        const auto *sender = pkt->findNextSenderState<WalkerSenderState>();
        assert(sender);
        const auto *walk = sender->senderWalk;
        delay = pteResponseLatency;
        // Prefix hits complete locally. A real PML4 reply is the first
        // processing point on a walk without any usable prefix.
        if (pagingStructureCache && walk->level == WalkerState::LongPML4)
            delay += rootResponseLatency;
        if (!walk->req->isPrefetch() &&
            walk->mode != BaseMMU::Execute) {
            auto &stats = walk->mode == BaseMMU::Read ?
                dtlbLoadStats : dtlbStoreStats;
            ++stats.pteReadResponses;
            stats.pteReadCycles += uint64_t(curCycle() - walk->readAcceptedAt);
            stats.responseDelayCycles += uint64_t(delay);
        }
    }
    queueResponse(pkt, clockEdge(delay));
    return true;
}

void
Walker::queueResponse(PacketPtr pkt, Tick when)
{
    // Accepted reads, writes and prefix hits retain their sender until the
    // configured processing edge, even after a squash or invalidation.
    responses[when].push_back(pkt);
    requestService(when);
}

void
Walker::consumeResponses()
{
    while (!responses.empty() && responses.begin()->first <= curTick()) {
        auto batch = std::move(responses.begin()->second);
        responses.erase(responses.begin());
        auto sender = [](PacketPtr pkt) {
            return pkt->findNextSenderState<WalkerSenderState>()->senderWalk;
        };
        std::stable_sort(batch.begin(), batch.end(), [&](PacketPtr a, PacketPtr b) {
            const auto &left = sender(a)->req;
            const auto &right = sender(b)->req;
            return left->hasInstSeqNum() && (!right->hasInstSeqNum() ||
                   left->getReqInstSeqNum() < right->getReqInstSeqNum());
        });
        for (auto *pkt : batch) {
            auto *walk = sender(pkt);
            delete pkt->popSenderState();
            walk->recvPacket(pkt);
        }
    }
}

void
Walker::releaseAssist(WalkerState *walk)
{
    if (accessedOwner == walk) {
        accessedOwner = nullptr;
        requestService(clockEdge(Cycles(1)));
    }
}

void
Walker::retireWalk(WalkerState *walk)
{
    releaseAssist(walk);
    if (walk->wasStarted()) {
        walk->serviceSlot->release(clockEdge(slotReuseLatency));
        if (walk->mode == BaseMMU::Execute) {
            accountInstructionWalks();
            assert(activeInstructionWalks);
            --activeInstructionWalks;
        } else if (!walk->req->isPrefetch()) {
            accountDataWalks();
            auto &active = walk->mode == BaseMMU::Read ?
                activeDataLoads : activeDataStores;
            auto &stats = walk->mode == BaseMMU::Read ?
                dtlbLoadStats : dtlbStoreStats;
            stats.slotReleaseCycles += uint64_t(slotReuseLatency);
            assert(active);
            --active;
        }
    }
    delete walk;
}

void
Walker::squashTiming(ThreadContext *tc, bool internal)
{
    // Only the service owner withdraws pending packets or retires a walk.
    // A squashed leader may still be needed by independent followers.
    if (!internal)
        tlb->cancelAdjacentFills(tc);
    bool pending = false;
    for (auto *walk : leaders) {
        if (walk->tc != tc)
            continue;
        pending = true;
        if (walk->adjacent && walk->withdrawProbeAt == MaxTick &&
            std::none_of(walk->followers.begin(), walk->followers.end(),
                [](const auto &f) { return !f.translation->squashed(); })) {
            // A change of micro-PC does not abandon the architectural
            // stream. Still service all squashed translation users below.
            if (internal) {
                continue;
            }
            // Stop issuing immediately. A terminal response already in
            // the final stage can still publish to the STLB next cycle.
            walk->withdrawProbeAt = clockEdge(Cycles(1));
        }
    }
    if (pending)
        requestService(clockEdge());
}

void
Walker::WalkerPort::recvReqRetry()
{
    walker->recvReqRetry();
}

void
Walker::recvReqRetry()
{
    portBlocked = false;
    if (!leaders.empty())
        requestService(clockEdge());
}

bool Walker::sendTiming(WalkerState* sendingState, PacketPtr pkt)
{
    if (portBlocked) return false;
    WalkerSenderState* walker_state = new WalkerSenderState(sendingState);
    pkt->pushSenderState(walker_state);
    if (port.sendTimingReq(pkt)) {
        if (pkt->isWrite()) {
            if (sendingState->dirtyOwner && sendingState->leafReady)
                ++pageTableStats.dirtyWrites;
            else
                ++pageTableStats.accessedWrites;
            return true;
        }
        ++pageTableStats.reads;
        if (sendingState->mode != BaseMMU::Execute &&
            !sendingState->req->isPrefetch()) {
            auto &stats = sendingState->mode == BaseMMU::Read ?
                dtlbLoadStats : dtlbStoreStats;
            ++stats.pteReadRequests;
            sendingState->readAcceptedAt = curCycle();
        }
        return true;
    } else {
        portBlocked = true;
        // undo the adding of the sender state and delete it, as we
        // will do it again the next time we attempt to send it
        pkt->popSenderState();
        delete walker_state;
        return false;
    }

}

Port &
Walker::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "port")
        return port;
    else
        return ClockedObject::getPort(if_name, idx);
}

void
Walker::WalkerState::initState(ThreadContext * _tc,
        BaseMMU::Mode _mode, bool _isTiming)
{
    assert(level == NoLevel);
    assert(!serviceSlot);
    tc = _tc;
    mode = _mode;
    timing = _isTiming;
    if (timing) {
        const HandyM5Reg m5reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
        fromUser = m5reg.cpl == 3;
        translationGeneration = walker->tlb->generation();
        walkCr3 = tc->readMiscRegNoEffect(misc_reg::Cr3);
        walkCr4 = tc->readMiscRegNoEffect(misc_reg::Cr4);
        walkEfer = tc->readMiscRegNoEffect(misc_reg::Efer);
    }
}

void
Walker::requestService(Tick when)
{
    if (!serviceEvent.scheduled())
        schedule(serviceEvent, when);
    else if (serviceEvent.when() > when)
        reschedule(serviceEvent, when);
}

void
Walker::beginPrivilegeEntry(bool page_fault)
{
    if (!entryCheckCycles)
        return;
    // #BP, #UD, #GP and #PF each expose four serialized 4K write
    // completions on 8457C, independent of the presence of an error code.
    // These are PMH service intervals, not architectural stack stores.
    auto &entry = entryService;
    panic_if(entry.remaining, "Overlapping user-to-kernel entries");
    entry.remaining = 4;
    entry.guard = page_fault ? pageFaultGuardCycles : Cycles(0);
    ++dtlbStoreStats.leadersQueued;
    requestService(clockEdge());
}

bool
Walker::advanceEntryService()
{
    auto &entry = entryService;
    if (!entry.remaining)
        return false;
    auto &stats = dtlbStoreStats;
    if (entry.slot) {
        if (curTick() < entry.due)
            return false;
        accountDataWalks();
        --activeDataStores;
        ++stats.entryChecks;
        ++stats.kernelCompleted;
        ++stats.WALK_COMPLETED;
        ++stats.WALK_COMPLETED_4K;
        if (!--entry.remaining) {
            entry.slot->release(clockEdge(slotReuseLatency));
            stats.slotReleaseCycles += uint64_t(slotReuseLatency);
            entry.slot = nullptr;
            entry.due = MaxTick;
            return false;
        }
        ++stats.leadersQueued;
    } else {
        auto slot = std::find_if(walkSlots.begin(), walkSlots.end(),
            [](const auto &s) { return s.nextReady() <= curTick(); });
        if (slot == walkSlots.end())
            return true;
        panic_if(!slot->tryAcquire(curTick()), "Walker slot already owned");
        entry.slot = &*slot;
        accountDataWalks();
    }
    ++stats.leadersStarted;
    ++activeDataStores;
    entry.due = clockEdge(entryCheckCycles + entry.guard);
    entry.guard = Cycles(0);
    return false;
}

void
Walker::serviceWalks()
{
    consumeResponses();
    if (squashEdge != curTick()) {
        squashEdge = curTick();
        squashedThisEdge = 0;
    }
    // Snapshot leaders only. A finish callback can issue a new translation,
    // and releasing followers can turn them into independent leaders.
    serviceBatch = leaders;
    bool waiting = advanceEntryService();
    for (auto *walk : serviceBatch) {
        if (!walk->progress.serving()) {
            if (!walk->currentContext())
                walk->releaseFollowers(false);
            if (!walk->hasLiveUsers()) {
                if (squashedThisEdge < numSquashable) {
                    ++squashedThisEdge;
                    walk->finishWithdrawn();
                    retireWalk(walk);
                } else {
                    requestService(clockEdge(Cycles(1)));
                }
                continue;
            }
            if (walk->adjacent) {
                const Cycles ready = walk->queuedAt + adjacentIssueCycles;
                if (curCycle() < ready) {
                    requestService(clockEdge(ready - curCycle()));
                    continue;
                }
            }
            auto slot = std::find_if(walkSlots.begin(), walkSlots.end(),
                [](const auto &entry) { return entry.nextReady() <= curTick(); });
            if (slot == walkSlots.end()) {
                waiting = true;
                continue;
            }
            panic_if(!slot->tryAcquire(curTick()), "Walker slot already owned");
            walk->beginTiming(*slot);
        }
        if (walk->advance())
            retireWalk(walk);
    }

    serviceBatch.clear();

    // Busy slots and a blocked port wait for an external notification.
    // A recovering slot or a buffered reply has a precise local deadline.
    Tick next = responses.empty() ? MaxTick : responses.begin()->first;
    next = std::min(next, entryService.due);
    if (waiting)
        for (const auto &slot : walkSlots)
            next = std::min(next, slot.nextReady());
    if (next != MaxTick)
        requestService(std::max(next, curTick()));
}

bool
Walker::WalkerState::currentContext() const
{
    return translationGeneration == walker->tlb->generation() &&
           walkCr3 == tc->readMiscRegNoEffect(misc_reg::Cr3) &&
           walkCr4 == tc->readMiscRegNoEffect(misc_reg::Cr4) &&
           walkEfer == tc->readMiscRegNoEffect(misc_reg::Efer);
}

void
Walker::WalkerState::beginTiming(sml::ServiceSlot &slot)
{
    assert(!serviceSlot && timing);
    progress.start();
    serviceSlot = &slot;
    if (!adjacent && mode == BaseMMU::Execute) {
        walker->accountInstructionWalks();
        ++walker->activeInstructionWalks;
        if (auto miss = req->getExtension<InstFetchMisses>())
            miss->bits |= InstFetchMisses::Stlb;
    } else if (!adjacent && !req->isPrefetch()) {
        walker->accountDataWalks();
        // The retired STLB miss belongs to the instruction that started
        // service. A detached follower may eventually become that leader.
        if (auto facts = req->getExtension<TranslationMissExtension>();
            facts && facts->stlbMiss) {
            facts->stlbWalkLeader = true;
        }
        const bool load = mode == BaseMMU::Read;
        auto &stats = load ? walker->dtlbLoadStats : walker->dtlbStoreStats;
        ++stats.leadersStarted;
        stats.queueCyclesToStart += uint64_t(walker->curCycle() - queuedAt);
        ++(load ? walker->activeDataLoads : walker->activeDataStores);
    }
    timingFault = NoFault;
    setupWalk(req->getVaddr());
}

Fault
Walker::WalkerState::startAtomic()
{
    assert(!timing && !serviceSlot);
    setupWalk(req->getVaddr());
    Fault fault = NoFault;
    do {
        walker->port.sendAtomic(read);
        PacketPtr write = nullptr;
        fault = stepWalk(write);
        assert(fault == NoFault || read == nullptr);
        level = nextLevel;
        nextLevel = NoLevel;
        if (write) {
            walker->port.sendAtomic(write);
            checkUpdate(write);
            delete write;
        }
    } while (read);
    if (leafReady && fault == NoFault)
        walker->tlb->insert(entry.vaddr, entry, entry.pcid, true, mode);
    return fault;
}

void
Walker::WalkerState::sendPrefixResponse()
{
    // A delayed prefix response owns no FB or PTE memory transaction. Reuse
    // walk completion so cancellation and context races have one owner.
    assert(prefixHit && read);
    PacketPtr cached = read;
    read = nullptr;
    cached->makeTimingResponse();
    cached->pushSenderState(new WalkerSenderState(this));
    ++inflight;
    Cycles delay = walker->prefixHitLatency;
    if (walker->prefixReplayWidth && mode != BaseMMU::Execute &&
        !adjacent && !req->isPrefetch()) {
        // Contention at a cached prefix belongs to translation service,
        // not to memory. A single leader needs no extra pass. Sample the
        // demand leaders sharing this port once, excluding merged requests
        // and adjacent probes. A cancellation still uses its granted turn.
        const unsigned population = walker->activeDataLoads +
            walker->activeDataStores + walker->queuedDataWalks(BaseMMU::Read) +
            walker->queuedDataWalks(BaseMMU::Write);
        assert(population);
        delay += Cycles((population - 1) / walker->prefixReplayWidth);
    }
    walker->queueResponse(cached, walker->clockEdge(delay));
}

Fault
Walker::WalkerState::startFunctional(Addr &addr, unsigned &logBytes,
                                     TlbEntry *leaf, std::vector<Addr> *warmPtes)
{
    Fault fault = NoFault;
    assert(!timing && !serviceSlot);
    // Only an explicit pre-START walk may consume or populate a prefix.
    // A prefix hit supplies the aggregate PTE without a data-cache access.
    setupWalk(addr, warmPtes != nullptr);

    do {
        if (!prefixHit) {
            walker->port.sendFunctional(read);
            if (warmPtes)
                warmPtes->push_back(read->getAddr());
        }
        // On a functional access (page table lookup), writes should
        // not happen so this pointer is ignored after stepWalk
        PacketPtr write = NULL;
        fault = stepWalk(write, warmPtes != nullptr);
        assert(fault == NoFault || read == NULL);
        // delete the write packet if it exists
        if (write) {
            delete write;
        }
        level = nextLevel;
        nextLevel = NoLevel;
    } while (read);
    logBytes = entry.logBytes;
    addr = entry.paddr;
    if (leaf && fault == NoFault)
        *leaf = entry;

    return fault;
}

Fault
Walker::WalkerState::stepWalk(PacketPtr &write, bool warm)
{
    assert(level != NoLevel);
    const bool fromPrefix = prefixHit;
    prefixHit = false;
    if (!fromPrefix)
        recordFunctionalTranslationPte(entry.functionalTranslation,
                                       read->getAddr());
    Fault fault = NoFault;
    write = NULL;
    PageTableEntry pte;
    if (dataSize == 8)
        pte = read->getLE<uint64_t>();
    else
        pte = read->getLE<uint32_t>();
    const uint64_t observed = uint64_t(pte);
    // A probe never sets A/D, follows an inaccessible subtree, or
    // raises an architectural exception. A missing terminal PTE is
    // provisional evidence only for an already waiting demand.
    if (adjacent && (!pte.p || !pte.u || !pte.a || pte.pcd ||
                     (level != LongPTE && pte.ps))) {
        absentLeaf = level == LongPTE && !pte.p;
        endWalk();
        return NoFault;
    }
    fatal_if(warm && (!pte.p || !pte.a || pte.pcd),
             "Unavailable KVM page-table entry at %#x", read->getAddr());
    VAddr vaddr = entry.vaddr;
    bool uncacheable = pte.pcd;
    Addr nextRead = 0;
    bool doWrite = false;
    if (level == LongPTE || level == PAEPTE || level == PTE)
        observedLeafLogBytes = 12;
    else if (pte.p && pte.ps) {
        if (level == LongPDP) observedLeafLogBytes = 30;
        if (level == LongPD || level == PAEPD) observedLeafLogBytes = 21;
        if (level == PSEPD) observedLeafLogBytes = 22;
    }
    bool doTLBInsert = false;
    bool doEndWalk = false;
    bool badNX = pte.nx && mode == BaseMMU::Execute && enableNX;
    if (dataSize == 8 && enableNX)
        entry.noExec = entry.noExec || pte.nx;
    if ((level == LongPML4 || level == LongPDP || level == LongPD || level == LongPTE) &&
        pte.p && ((pte.nx && !enableNX) ||
                  (level == LongPML4 && pte.ps) ||
                  (physicalAddressBits < 52 &&
                   bits(uint64_t(pte), 51, physicalAddressBits)))) {
        endWalk();
        return pageFault(true, true);
    }
    switch(level) {
      case LongPML4:
        DPRINTF(PageTableWalker, "Got long mode PML4 entry %#016x.\n", pte);
        nextRead = mbits(pte, 51, 12) + vaddr.longl3 * dataSize;
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = pte.w;
        entry.user = pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        nextLevel = LongPDP;
        break;
      case LongPDP:
        DPRINTF(PageTableWalker, "Got long mode PDP entry %#016x.\n", pte);
        nextRead = mbits(pte, 51, 12) + vaddr.longl2 * dataSize;
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = entry.writable && pte.w;
        entry.user = entry.user && pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        if (pte.ps) {
            CpuidResult features;
            auto *isa = static_cast<ISA *>(tc->getIsaPtr());
            isa->cpuid->doCpuid(tc, 0x80000001, 0, features);
            if (!(features.rdx & (1U << 26)) ||
                bits(uint64_t(pte), 29, 13) || bits(uint64_t(pte), 51, 48)) {
                doEndWalk = true;
                doWrite = false;
                fault = pageFault(true, true);
                break;
            }
            entry.logBytes = 30;
            entry.paddr = mbits(pte, 51, 30);
            entry.uncacheable = uncacheable;
            entry.global = enableGlobal && pte.g;
            entry.patBit = bits(pte, 12);
            entry.vaddr = mbits(entry.vaddr, 63, 30);
            doTLBInsert = true;
            doEndWalk = true;
            break;
        }
        nextLevel = LongPD;
        break;
      case LongPD:
        DPRINTF(PageTableWalker, "Got long mode PD entry %#016x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = entry.writable && pte.w;
        entry.user = entry.user && pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        if (!pte.ps) {
            // 4 KB page
            entry.logBytes = 12;
            nextRead = mbits(pte, 51, 12) + vaddr.longl1 * dataSize;
            nextLevel = LongPTE;
            break;
        } else {
            // 2 MB page
            entry.logBytes = 21;
            entry.paddr = mbits(pte, 51, 21);
            entry.uncacheable = uncacheable;
            entry.global = enableGlobal && pte.g;
            entry.patBit = bits(pte, 12);
            entry.vaddr = mbits(entry.vaddr, 63, 21);
            doTLBInsert = true;
            doEndWalk = true;
            break;
        }
      case LongPTE:
        DPRINTF(PageTableWalker, "Got long mode PTE entry %#016x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = entry.writable && pte.w;
        entry.user = entry.user && pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        entry.paddr = mbits(pte, 51, 12);
        entry.uncacheable = uncacheable;
        entry.global = enableGlobal && pte.g;
        entry.patBit = bits(pte, 12);
        entry.vaddr = mbits(entry.vaddr, 63, 12);
        doTLBInsert = true;
        doEndWalk = true;
        break;
      case PAEPDP:
        DPRINTF(PageTableWalker,
                "Got legacy mode PAE PDP entry %#08x.\n", pte);
        nextRead = mbits(pte, 51, 12) + vaddr.pael2 * dataSize;
        if (!pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        nextLevel = PAEPD;
        break;
      case PAEPD:
        DPRINTF(PageTableWalker, "Got legacy mode PAE PD entry %#08x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = pte.w;
        entry.user = pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        if (!pte.ps) {
            // 4 KB page
            entry.logBytes = 12;
            nextRead = mbits(pte, 51, 12) + vaddr.pael1 * dataSize;
            nextLevel = PAEPTE;
            break;
        } else {
            // 2 MB page
            entry.logBytes = 21;
            entry.paddr = mbits(pte, 51, 21);
            entry.uncacheable = uncacheable;
            entry.global = enableGlobal && pte.g;
            entry.patBit = bits(pte, 12);
            entry.vaddr = mbits(entry.vaddr, 63, 21);
            doTLBInsert = true;
            doEndWalk = true;
            break;
        }
      case PAEPTE:
        DPRINTF(PageTableWalker,
                "Got legacy mode PAE PTE entry %#08x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = entry.writable && pte.w;
        entry.user = entry.user && pte.u;
        if (badNX || !pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        entry.paddr = mbits(pte, 51, 12);
        entry.uncacheable = uncacheable;
        entry.global = enableGlobal && pte.g;
        entry.patBit = bits(pte, 7);
        entry.vaddr = mbits(entry.vaddr, 63, 12);
        doTLBInsert = true;
        doEndWalk = true;
        break;
      case PSEPD:
        DPRINTF(PageTableWalker, "Got legacy mode PSE PD entry %#08x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = pte.w;
        entry.user = pte.u;
        if (!pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        if (!pte.ps) {
            // 4 KB page
            entry.logBytes = 12;
            nextRead = mbits(pte, 31, 12) + vaddr.norml2 * dataSize;
            nextLevel = PTE;
            break;
        } else {
            // 4 MB page
            entry.logBytes = 22;
            entry.paddr = bits(pte, 20, 13) << 32 | mbits(pte, 31, 22);
            entry.uncacheable = uncacheable;
            entry.global = enableGlobal && pte.g;
            entry.patBit = bits(pte, 12);
            entry.vaddr = mbits(entry.vaddr, 63, 22);
            doTLBInsert = true;
            doEndWalk = true;
            break;
        }
      case PD:
        DPRINTF(PageTableWalker, "Got legacy mode PD entry %#08x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = pte.w;
        entry.user = pte.u;
        if (!pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        // 4 KB page
        entry.logBytes = 12;
        nextRead = mbits(pte, 31, 12) + vaddr.norml1 * dataSize;
        nextLevel = PTE;
        break;
      case PTE:
        DPRINTF(PageTableWalker, "Got legacy mode PTE entry %#08x.\n", pte);
        doWrite = !pte.a;
        pte.a = 1;
        entry.writable = pte.w;
        entry.user = pte.u;
        if (!pte.p) {
            doEndWalk = true;
            fault = pageFault(pte.p);
            break;
        }
        entry.paddr = mbits(pte, 31, 12);
        entry.uncacheable = uncacheable;
        entry.global = enableGlobal && pte.g;
        entry.patBit = bits(pte, 7);
        entry.vaddr = mbits(entry.vaddr, 31, 12);
        doTLBInsert = true;
        doEndWalk = true;
        break;
      default:
        panic("Unknown page table walker level %d!\n");
    }
    if (level == LongPML4 || level == LongPDP || level == LongPD) {
        // SDM 5.10.3 requires every relevant upper Accessed flag to be set in
        // memory before caching. An outstanding A-bit write keeps this walk
        // uncached; later walks can fill after that write has completed.
        cacheablePrefix &= !doWrite;
        if (!fromPrefix && (timing || warm) && walker->pagingStructureCache &&
            cacheablePrefix && !doEndWalk && fault == NoFault &&
            translationGeneration == walker->tlb->generation()) {
            const unsigned depth = level == LongPML4 ? 0 : level == LongPDP ? 1 : 2;
            PageTableEntry aggregate = pte;
            aggregate.w = entry.writable;
            aggregate.u = entry.user;
            aggregate.nx = entry.noExec;
            walker->pagingStructureCache->insert({depth, walkCr3, walkCr4, walkEfer,
                entry.pcid, (entry.vaddr & mask(48)) >> PagingStructureCache::shift(depth),
                read->getAddr(), uint64_t(aggregate), entry.functionalTranslation});
        }
    }
    if (doTLBInsert) {
        leafReady = true;
        entry.pwt = pte.pwt;
        // Only an authorized walk may dirty a PTE. A changed mapping or
        // changed permissions must go through normal translation again.
        if (dirtyOwner && !pte.d && entry.writable &&
            (!dirtyOwner->user || entry.user) && entry.pcid == dirtyOwner->pcid &&
            (entry.paddr | (dirtyOwner->va & mask(entry.logBytes))) ==
                dirtyOwner->pa) {
            pte.d = 1;
            doWrite = true;
        }
        entry.dirty = pte.d;
        completeFunctionalTranslationLeaf(entry.functionalTranslation,
            entry.vaddr, entry.paddr, entry.logBytes, entry.global);
    }
    // Intel SDM Vol. 3A 5.8, 5.10.2.3. A translation may only be
    // cached after setting A on the entire path, including the leaf.
    // Never overwrite a concurrent OS remap or another walker's update.
    if (doWrite && fault == NoFault && !functional && !adjacent) {
        Request::Flags flags = read->req->getFlags();
        flags.set(Request::MEM_SWAP_COND);
        auto change = std::make_shared<Request>(
            read->getAddr(), dataSize, flags, walker->requestorId);
        change->setExtraData(observed);
        write = new Packet(change, MemCmd::SwapReq);
        write->allocate();
        if (dataSize == 8)
            write->setLE<uint64_t>(pte);
        else
            write->setLE<uint32_t>(pte);
    }
    if (doEndWalk) {
        endWalk();
    } else {
        PacketPtr oldRead = read;
        //If we didn't return, we're setting up another read.
        Request::Flags flags = oldRead->req->getFlags();
        flags.set(Request::UNCACHEABLE, uncacheable);
        RequestPtr request = std::make_shared<Request>(
            nextRead, oldRead->getSize(), flags, walker->requestorId);
        read = new Packet(request, MemCmd::ReadReq);
        read->allocate();
        delete oldRead;
    }
    return fault;
}

void
Walker::WalkerState::checkUpdate(PacketPtr pkt)
{
    const uint64_t actual = pkt->getSize() == 8 ?
        pkt->getLE<uint64_t>() : pkt->getLE<uint32_t>();
    if (actual == pkt->req->getExtraData())
        return;
    if (timing)
        ++walker->pageTableStats.updateRestarts;
    discardUnsent();
    entry = TlbEntry();
    timingFault = NoFault;
    setupWalk(req->getVaddr());
}

void
Walker::WalkerState::endWalk()
{
    nextLevel = NoLevel;
    delete read;
    read = NULL;
}

void
Walker::WalkerState::setupWalk(Addr vaddr, bool warm)
{
    leafReady = false;
    observedLeafLogBytes = 0;
    prefixHit = false;
    cacheablePrefix = true;
    if (timing || warm) translationGeneration = walker->tlb->generation();
    VAddr addr = vaddr;
    CR3 cr3 = tc->readMiscRegNoEffect(misc_reg::Cr3);
    walkCr3 = uint64_t(cr3);
    CR4 cr4 = tc->readMiscRegNoEffect(misc_reg::Cr4);
    walkCr4 = uint64_t(cr4);
    entry.pcid = cr4.pcide ? uint64_t(cr3.pcid) : 0;
    enableGlobal = cr4.pge;
    // Check if we're in long mode or not
    Efer efer = tc->readMiscRegNoEffect(misc_reg::Efer);
    walkEfer = uint64_t(efer);
    CpuidResult width;
    auto *isa = static_cast<ISA *>(tc->getIsaPtr());
    if (isa->cpuid->doCpuid(tc, 0x80000008, 0, width))
        physicalAddressBits = bits(width.rax, 7, 0);
    fatal_if(physicalAddressBits < 32 || physicalAddressBits > 52,
             "Unsupported x86 physical address width for paging");
    dataSize = 8;
    Addr topAddr;
    if (efer.lma) {
        // Do long mode.
        level = LongPML4;
        topAddr = (cr3.longPdtb << 12) + addr.longl4 * dataSize;
        enableNX = efer.nxe;
    } else {
        // We're in some flavor of legacy mode.
        if (cr4.pae) {
            // Do legacy PAE.
            level = PAEPDP;
            topAddr = (cr3.paePdtb << 5) + addr.pael3 * dataSize;
            enableNX = efer.nxe;
        } else {
            dataSize = 4;
            topAddr = (cr3.pdtb << 12) + addr.norml2 * dataSize;
            if (cr4.pse) {
                // Do legacy PSE.
                level = PSEPD;
            } else {
                // Do legacy non PSE.
                level = PD;
            }
            enableNX = false;
        }
    }

    nextLevel = NoLevel;
    entry.vaddr = vaddr;
    entry.noExec = false;
    entry.writable = entry.user = true;

    const Addr root = efer.lma ? Addr(cr3.longPdtb) << 12 :
        (cr4.pae ? Addr(cr3.paePdtb) << 5 : Addr(cr3.pdtb) << 12);
    beginFunctionalTranslationWalk(entry.functionalTranslation, root);

    PagingStructureCache::Prefix prefix;
    if ((timing || warm) && efer.lma && walker->pagingStructureCache &&
        walker->pagingStructureCache->lookup(walkCr3, walkCr4, walkEfer,
                                            entry.pcid, vaddr, prefix)) {
        prefixHit = true;
        level = prefix.level == 0 ? LongPML4 : prefix.level == 1 ? LongPDP : LongPD;
        topAddr = prefix.pteAddress;
        entry.functionalTranslation = prefix.provenance;
    }

    Request::Flags flags = Request::PHYSICAL;
    flags.set(Request::PT_WALK);

    // PCD can't be used if CR4.PCIDE=1 [sec 2.5
    // of Intel's Software Developer's manual]
    if (!cr4.pcide && cr3.pcd)
        flags.set(Request::UNCACHEABLE);

    RequestPtr request = std::make_shared<Request>(
        topAddr, dataSize, flags, walker->requestorId);

    read = new Packet(request, MemCmd::ReadReq);
    read->allocate();
    if (prefixHit)
        read->setLE<uint64_t>(prefix.pte);
}

void
Walker::WalkerState::recvPacket(PacketPtr pkt)
{
    panic_if(!progress.serving() || !inflight || !pkt->isResponse(),
             "Walker response without an admission");
    --inflight;
    // A completed physical access is independent of the requester.
    // Consume it in the original context even if all translations left.
    // advance() discards any new read or A/D update before admission.
    if (!currentContext()) {
        delete pkt;
        return;
    }
    if (pkt->isWrite()) {
        checkUpdate(pkt);
        delete pkt;
        return;
    }
    assert(!read && !update && pkt->isRead());
    pkt->headerDelay = pkt->payloadDelay = 0;
    read = pkt;
    timingFault = stepWalk(update);
    level = nextLevel;
    nextLevel = NoLevel;
    assert(!timingFault || !read);
}

void
Walker::WalkerState::discardUnsent()
{
    walker->releaseAssist(this);
    // A rejected attempt has already lost its sender state. Only accepted
    // packets carry a reference to this walk and owe a response.
    delete read;
    read = nullptr;
    delete update;
    update = nullptr;
}

void
Walker::WalkerState::finishWithdrawn(bool completed)
{
    panic_if(inflight || read || update || hasLiveUsers(),
             "Releasing a live walk");
    progress.cancel();
    std::erase(walker->leaders, this);
    if (adjacent) {
        if (completed && withdrawProbeAt != MaxTick &&
            curTick() <= withdrawProbeAt && leafReady &&
            timingFault == NoFault && entry.logBytes == 12) {
            auto *shared = static_cast<TLB *>(walker->tlb->nextLevel());
            shared->insert(entry.vaddr, entry, entry.pcid);
        }
        releaseFollowers(false);
        return;
    }
    if (completed) {
        // WALK_COMPLETED describes the walker, not delivery or retirement.
        // The last physical reply can resolve a leaf or a fault after a
        // squash. Never issue another access or deliver the result here.
        countCompleted();
        if (timingFault == NoFault)
            walker->tlb->insert(entry.vaddr, entry, entry.pcid, true, mode);
    } else if (mode != BaseMMU::Execute && !req->isPrefetch()) {
        auto &stats = mode == BaseMMU::Read ?
            walker->dtlbLoadStats : walker->dtlbStoreStats;
        if (wasStarted())
            ++stats.cancelledStarted;
        else
            ++stats.cancelledQueued;
    }
    releaseFollowers(true);
    translation->finish(std::make_shared<UnimpFault>("Squashed Inst"), req, tc, mode);
}

bool
Walker::WalkerState::advance()
{
    if (!hasLiveUsers() || !currentContext()) {
        // Check before discarding unsent packets. A pending read or A/D
        // update means this walk has not reached a terminal result.
        const bool completed = !inflight && !read && !update &&
            currentContext() && (leafReady || timingFault != NoFault);
        discardUnsent();
        if (inflight)
            return false;
        if (hasLiveUsers())
            releaseFollowers(false);
        if (!hasLiveUsers()) {
            finishWithdrawn(completed);
            return true;
        }
        entry = TlbEntry();
        timingFault = NoFault;
        setupWalk(req->getVaddr());
    }
    // The next physical address and the leaf mapping are provisional
    // until the compare-and-swap confirms the entry used to derive them.
    if (inflight)
        return false;
    if (update) {
        // For a clean writable leaf the store pays for one assist at
        // commit, even if the speculative translation also sets A.
        const bool needsDirty = mode == BaseMMU::Write &&
            entry.writable && !entry.dirty;
        if (leafReady && walker->accessedAssistCycles &&
            mode != BaseMMU::Execute && !req->isPrefetch() &&
            (dirtyOwner || (req->hasInstSeqNum() && !needsDirty))) {
            if (!walker->accessedOwner) {
                walker->accessedOwner = this;
                walker->accessedReady =
                    walker->clockEdge(walker->accessedAssistCycles);
            }
            if (walker->accessedOwner != this)
                return false;
            if (curTick() < walker->accessedReady) {
                walker->requestService(walker->accessedReady);
                return false;
            }
        }
        if (walker->portBlocked || !walker->sendTiming(this, update))
            return false;
        ++inflight;
        update = nullptr;
        return false;
    }
    if (prefixHit && read) {
        sendPrefixResponse();
        return false;
    }
    if (read) {
        if (walker->portBlocked || !walker->sendTiming(this, read))
            return false;
        ++inflight;
        read = nullptr;
    }
    if (inflight)
        return false;

    // No new follower may join from inside a finish callback.
    progress.reply();
    std::erase(walker->leaders, this);
    if (adjacent) {
        if (leafReady && timingFault == NoFault && entry.logBytes == 12) {
            const Addr key = TLB::concAddrPcid(entry.vaddr, entry.pcid);
            if (!walker->tlb->lookup(key, false, BaseMMU::Read)) {
                // A late demand can see the shared translation before
                // it arrives at L1. The probe owns no demand callback.
                auto *shared = static_cast<TLB *>(walker->tlb->nextLevel());
                shared->insert(entry.vaddr, entry, entry.pcid);
                walker->tlb->scheduleResponse(req, tc, nullptr, mode,
                    &entry, entry.pcid, walker->adjacentFillCycles, false);
            }
            releaseFollowers(true);
        } else {
            // A joined demand can still use the mandatory retirement
            // check. Do not cache absence or infer an upper-level fault.
            releaseFollowers(false, absentLeaf && walker->confirmDataFault);
        }
        return true;
    }
    countCompleted();
    if (timingFault != NoFault)
        finishFault();
    else
        finishLeaf();
    return true;
}

void
Walker::WalkerState::countCompleted()
{
    if (timingFault != NoFault && timing) {
        if (mode == BaseMMU::Execute)
            ++walker->itlbStats.faultCompleted;
        else if (!req->isPrefetch())
            ++(mode == BaseMMU::Read ? walker->dtlbLoadStats :
                walker->dtlbStoreStats).faultCompleted;
    }
    if (mode == BaseMMU::Execute)
        ++walker->itlbStats.WALK_COMPLETED;
    if (mode == BaseMMU::Read && timing && !req->isPrefetch()) {
        ++walker->dtlbLoadStats.WALK_COMPLETED;
        auto &outcome = walker->dtlbLoadWalkOutcomeStats;
        const bool leader_squashed = translation->squashed();
        if (leader_squashed && hasLiveUsers())
            ++outcome.squashedLeaderWithLiveFollower;
        if (timingFault != NoFault) {
            if (leader_squashed) ++outcome.faultSquashed;
            else ++outcome.faultNotSquashed;
        } else {
            if (leader_squashed) ++outcome.noFaultSquashed;
            else ++outcome.noFaultNotSquashed;
        }
    }
    if (mode == BaseMMU::Write && timing && !req->isPrefetch())
        ++walker->dtlbStoreStats.WALK_COMPLETED;
    {
        if (mode == BaseMMU::Execute && observedLeafLogBytes == 12)
            ++walker->itlbStats.WALK_COMPLETED_4K;
        if (mode == BaseMMU::Execute &&
            (observedLeafLogBytes == 21 || observedLeafLogBytes == 22))
            ++walker->itlbStats.WALK_COMPLETED_2M_4M;
        if (mode == BaseMMU::Execute && observedLeafLogBytes == 30)
            ++walker->itlbStats.WALK_COMPLETED_1G;
        if (mode == BaseMMU::Execute && !observedLeafLogBytes)
            ++walker->itlbStats.unclassifiedCompleted;
        if (mode != BaseMMU::Execute && timing && !req->isPrefetch()) {
            auto &stats = mode == BaseMMU::Read ?
                walker->dtlbLoadStats : walker->dtlbStoreStats;
            ++(fromUser ? stats.userCompleted : stats.kernelCompleted);
            if (faultOwner) ++stats.faultRechecks;
            if (dirtyOwner) ++stats.dirtyCompleted;
            if (observedLeafLogBytes == 12) ++stats.WALK_COMPLETED_4K;
            if (observedLeafLogBytes == 21 || observedLeafLogBytes == 22)
                ++stats.WALK_COMPLETED_2M_4M;
            if (observedLeafLogBytes == 30) ++stats.WALK_COMPLETED_1G;
            if (!observedLeafLogBytes) ++stats.unclassifiedCompleted;
        }
    }
}

void
Walker::WalkerState::finishLeaf()
{
    // Install only once all walk packets have completed, then perform
    // the permission check before another walk can evict this leaf.
    walker->tlb->insert(entry.vaddr, entry, entry.pcid,
                        true, mode);
    bool delayedResponse;
    Fault fault = walker->tlb->translate(req, tc, NULL, mode,
                                         delayedResponse, true);
    assert(!delayedResponse);
    const bool fill_load = walker->tlb->sprData() &&
        mode == BaseMMU::Write && entry.logBytes == 12 &&
        !req->isPrefetch() && !req->isCacheMaintenance() &&
        !translation->squashed() && fault == NoFault;
    releaseFollowers(true, false, fill_load);
    // The retry now sees the completed translation. Use the CPU's precise
    // recovery path so younger work is squashed only if the assist survives.
    if (!dirtyOwner && walker->accessedOwner == this && fault == NoFault &&
        !translation->squashed()) {
        ++walker->pageTableStats.accessedReplays;
        fault = std::make_shared<ReExec>();
    }
    // Let the CPU continue.
    translation->finish(fault, req, tc, mode);
}

void
Walker::WalkerState::finishFault()
{
    // Each follower gets its own fault address, access type and privilege.
    releaseFollowers(false, walker->tlb->sprData());
    if (walker->confirmDataFault && !faultOwner && !dirtyOwner &&
        mode != BaseMMU::Execute && fromUser && !faultPresent &&
        !faultReserved && !req->isPrefetch() && req->hasInstSeqNum() &&
        !translation->squashed()) {
        timingFault = std::make_shared<PendingDataFault>(
            walker, req->getVaddr(), mode, req->isReadModifyWrite());
    }
    translation->finish(timingFault, req, tc, mode);
}

void
Walker::WalkerState::releaseFollowers(bool completed, bool shared_fault,
                                      bool fill_load)
{
    auto waiting = std::move(followers);
    followers.clear();
    if (!completed && !shared_fault) {
        // A new context or an unshareable fault requires a fresh walk.
        // Time spent coalesced belongs to the previous leader.
        for (auto &follower : waiting) {
            follower.progress.separate();
            auto *walk = new WalkerState(walker, follower.translation,
                                         follower.req);
            walk->initState(tc, follower.mode, true);
            walk->progress = std::move(follower.progress);
            walker->queueLeader(walk);
        }
        return;
    }

    // Resolve direct responses before callbacks can evict the new leaf.
    bool oppositeSupplied = false;
    for (auto &follower : waiting) {
        if (follower.translation->squashed()) {
            follower.progress.cancel();
            follower.fault = std::make_shared<UnimpFault>("Squashed Inst");
            continue;
        }

        follower.progress.reply();
        if (shared_fault) {
            if (adjacent) {
                assert(absentLeaf && walker->confirmDataFault && fromUser);
                follower.fault = std::make_shared<PendingDataFault>(
                    walker, follower.req->getVaddr(), follower.mode,
                    follower.req->isReadModifyWrite());
                continue;
            }
            HandyM5Reg m5reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
            follower.fault = std::make_shared<PageFault>(
                follower.req->getVaddr(), faultPresent,
                pageFaultMode(follower.mode, follower.req),
                m5reg.cpl == 3, faultReserved);
            if (follower.mode != BaseMMU::Execute &&
                !follower.req->isPrefetch()) {
                auto &stats = follower.mode == BaseMMU::Read ?
                    walker->dtlbLoadStats : walker->dtlbStoreStats;
                ++stats.sharedFaultRequests;
            }
            continue;
        }

        if (adjacent) {
            // The original probe acquired the slot and populated the
            // STLB. Revalidate the context and each access at delivery.
            // Do not charge a second shared probe or a demand walk.
            walker->tlb->scheduleResponse(follower.req, tc,
                follower.translation, follower.mode, &entry, entry.pcid,
                walker->adjacentFillCycles, false);
            follower.translation = nullptr;
            continue;
        }
        if (mode == BaseMMU::Read && follower.mode == mode &&
            entry.logBytes == 12 &&
            walker->tlb->resumeReadProbe(follower.req, tc,
                follower.translation, entry.pcid,
                walker->curCycle() - follower.queuedAt)) {
            // The scheduled STLB response owns the callback now.
            follower.translation = nullptr;
            continue;
        }
        if (mode == BaseMMU::Read && follower.mode == BaseMMU::Write &&
            fromUser && !dirtyOwner && !faultOwner &&
            walker->tlb->resumeStoreProbe(follower.req, tc,
                follower.translation, entry)) {
            follower.translation = nullptr;
            continue;
        }
        if (follower.mode != mode && !oppositeSupplied) {
            // Install in the other L1 bank once. Each translation still
            // checks its own permissions without training the STLB twice.
            assert(completed && timingFault == NoFault);
            walker->tlb->insert(entry.vaddr, entry, entry.pcid, false,
                                follower.mode);
            auto &stats = follower.mode == BaseMMU::Read ?
                walker->dtlbLoadStats : walker->dtlbStoreStats;
            ++stats.oppositeModeResponses;
            oppositeSupplied = true;
        }
        if (fill_load && follower.mode == BaseMMU::Read && fromUser &&
            entry.user && !entry.uncacheable && !dirtyOwner && !faultOwner &&
            !follower.req->isLockedRMW() && !follower.req->isAtomic() &&
            !follower.req->isReadModifyWrite() &&
            !follower.req->isStrictlyOrdered() &&
            !follower.req->isCacheMaintenance() && !follower.req->isPrefetch()) {
            // A store walk populates both banks. Wake the waiting read
            // through the load bank after the store address is ready.
            // This path takes no second STLB probe. The normal delayed
            // response rechecks permissions, context and invalidations.
            walker->tlb->scheduleResponse(follower.req, tc,
                follower.translation, BaseMMU::Read, &entry, entry.pcid,
                Cycles(2), false);
            follower.translation = nullptr;
            continue;
        }
        bool delayed = false;
        follower.fault = walker->tlb->translate(follower.req, tc, nullptr,
                                               follower.mode, delayed, true);
        assert(!delayed);
    }
    // A live read follower already caused the load fill above. A later
    // demand load can also find the leaf when no read was in flight.
    // Never refresh the shared TLB twice for the same completed walk.
    if (fill_load && !oppositeSupplied) {
        walker->tlb->insert(entry.vaddr, entry, entry.pcid, false,
                            BaseMMU::Read);
        ++walker->dtlbStoreStats.unrequestedLoadFills;
    }
    for (auto &follower : waiting) {
        if (follower.translation) {
            follower.translation->finish(follower.fault, follower.req,
                                         tc, follower.mode);
        }
    }
}

bool
Walker::WalkerState::hasLiveUsers() const
{
    if (adjacent)
        return withdrawProbeAt == MaxTick && currentContext() &&
            (wasStarted() || !demandWaiting);
    if (!translation->squashed()) return true;
    for (const auto &follower : followers)
        if (!follower.translation->squashed()) return true;
    return false;
}

BaseMMU::Mode
Walker::WalkerState::pageFaultMode(
    BaseMMU::Mode access_mode, const RequestPtr &request) const
{
    // The read half of a memory-destination RMW may start the walk, but the
    // architectural fault describes a write. Keep the request's timing mode.
    if (access_mode == BaseMMU::Read && request &&
        request->isReadModifyWrite())
        return BaseMMU::Write;
    if (access_mode == BaseMMU::Execute && !enableNX)
        return BaseMMU::Read;
    return access_mode;
}

Fault
Walker::WalkerState::pageFault(bool present, bool reserved)
{
    faultPresent = present;
    faultReserved = reserved;
    DPRINTF(PageTableWalker, "Raising page fault.\n");
    HandyM5Reg m5reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
    return std::make_shared<PageFault>(entry.vaddr, present,
        pageFaultMode(mode, req), m5reg.cpl == 3, reserved);
}

} // namespace X86ISA
} // namespace gem5
