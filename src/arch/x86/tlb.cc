/*
 * Copyright (c) 2007-2008 The Hewlett-Packard Development Company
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

#include "mem/functional_mmu_controls.hh"
#include "arch/x86/tlb.hh"

#include <cstring>
#include <algorithm>
#include <memory>

#include "arch/x86/faults.hh"
#include "mem/functional_translation.hh"
#include "mem/inst_fetch_misses.hh"
#include "arch/x86/insts/microldstop.hh"
#include "arch/x86/pagetable_walker.hh"
#include "arch/x86/pseudo_inst_abi.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/regs/msr.hh"
#include "arch/x86/spr_tlb_tree.hh"
#include "arch/x86/x86_traits.hh"
#include "base/trace.hh"
#include "cpu/base.hh"
#include "cpu/thread_context.hh"
#include "debug/TLB.hh"
#include "mem/l1_data_access.hh"
#include "mem/packet_access.hh"
#include "mem/page_table.hh"
#include "mem/request.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"
#include "sim/pseudo_inst.hh"

namespace gem5
{

namespace X86ISA {

static TranslationMissExtension &
translationFacts(const RequestPtr &req)
{
    auto facts = req->getExtension<TranslationMissExtension>();
    if (!facts) {
        facts = std::make_shared<TranslationMissExtension>();
        req->setExtension(facts);
    }
    return *facts;
}

TLB::TLB(const Params &p)
    : BaseTLB(p), configAddress(0),
      size(p.size + (p.split_l1 ?
           (p.dtlb_4k_ways ? 56 : 32) : 0)), baseSize(p.size),
      smallPageWays(p.dtlb_4k_ways ? p.dtlb_4k_ways : p.itlb_4k_ways),
      sharedDomains(p.shared_domains),
      splitL1(p.split_l1),
      sprItlb(splitL1 && type() == TypeTLB::instruction &&
              p.itlb_4k_ways == SprItlbSet::Ways &&
              baseSize == SprItlbSet::Ways * SprItlbSet::Sets),
      itlb4kReuseCycles(p.itlb_4k_reuse_cycles),
      store4kExtraCycles(p.store_4k_extra_cycles),
      store4kForwardCycles(p.store_4k_forward_cycles),
      adjacentPage(p.adjacent_entries, p.adjacent_observations,
                   uint64_t(p.adjacent_pair_cycles)),
      loadWalkTail(p.load_walk_tail),
      readProbes(p.stlb_read_probes),
      storeIssueEvent([this] { serviceStoreLookups(); },
                      name() + ".storeIssue", false, Event::Default_Pri + 1),
      nextLevelHitLatency(p.next_level_hit_latency),
      nextLevelMissLatency(p.next_level_miss_latency),
      nextLevelResponseEvent([this] { serviceNextLevelResponses(); },
                             name() + ".nextLevelResponses"),
      tlb(size), lruSeq(0), m5opRange(p.system->m5opRange()), stats(this)
{
    if (!size)
        fatal("TLBs must have a non-zero size.\n");
    fatal_if(p.itlb_4k_ways && p.dtlb_4k_ways,
             "Select either instruction or data 4K TLB ways");
    fatal_if(p.dtlb_4k_ways && type() != TypeTLB::data,
             "Data 4K associativity applies only to a data TLB");
    fatal_if(smallPageWays && (baseSize % smallPageWays),
             "TLB size must be divisible by its number of 4K ways");
    fatal_if(sharedDomains && (splitL1 || size != 2048),
             "SPR shared TLB proxy requires 2048 entries");
    fatal_if(itlb4kReuseCycles &&
             (!sprItlb || !nextLevel() || nextLevelHitLatency == 0),
             "ITLB reuse latency requires the timed 256-entry SPR ITLB");
    fatal_if((sprData() || store4kExtraCycles || store4kForwardCycles) &&
             (!sprData() || !p.dtlb_4k_ways ||
              sharedDomains || !nextLevel() || nextLevelHitLatency == 0),
             "Store timing requires a split data TLB with timed STLB hits");
    fatal_if(sprData() &&
             store4kForwardCycles >= nextLevelHitLatency + store4kExtraCycles,
             "Forwarded store translations need a positive response delay");
    fatal_if(sprData() && (baseSize != 96 || smallPageWays != 6),
             "DTLB pair replacement requires the 96-entry, six-way SPR data TLB");
    fatal_if(adjacentPage.enabled() && (!sprData() || !nextLevel()),
             "Adjacent page probes need a split SPR data TLB and STLB");
    fatal_if((loadWalkTail || readProbes) && !sprData(),
             "Read probes require the split data TLB");
    if (nextLevel() && type() == TypeTLB::instruction)
        itlbMissStats = std::make_unique<ItlbMissStats>(this);
    if (type() == TypeTLB::data) {
        dtlbLoadMissStats = std::make_unique<DtlbLoadMissStats>(this);
        dtlbStoreMissStats = std::make_unique<DtlbStoreMissStats>(this);
    }

    for (int x = 0; x < size; x++) {
        tlb[x].trieHandle = NULL;
        if (!sharedDomains)
            freeList.push_back(&tlb[x]);
    }

    walker = p.walker;
    walker->setTLB(this);
}

static bool
olderRequest(const RequestPtr &a, const RequestPtr &b)
{
    return a->hasInstSeqNum() &&
        (!b->hasInstSeqNum() || a->getReqInstSeqNum() < b->getReqInstSeqNum());
}

static bool
demandReadProbe(const RequestPtr &req)
{
    return !req->isPrefetch() && !req->isCacheMaintenance() &&
           !req->isPTWalk();
}

bool
TLB::validResponse(const StlbResponse &item) const
{
    const auto *shared = static_cast<const TLB *>(nextLevel());
    auto *tc = item.tc;
    return !item.cancelled && item.localGeneration == invalidationGeneration &&
           item.sharedGeneration == shared->invalidationGeneration &&
           item.cr3 == tc->readMiscRegNoEffect(misc_reg::Cr3) &&
           item.cr4 == tc->readMiscRegNoEffect(misc_reg::Cr4) &&
           item.efer == tc->readMiscRegNoEffect(misc_reg::Efer);
}

void
TLB::cancelAdjacentFills(ThreadContext *tc)
{
    // A walk may have already populated the STLB. Cancel only the
    // remaining L1 transfer. An STLB hit (dataProbe) survives recovery.
    for (auto &[when, items] : nextLevelResponses) {
        for (auto &item : items) {
            if (item.tc == tc && item.adjacent() && !item.dataProbe)
                item.cancelled = true;
        }
    }
}

const TlbEntry *
TLB::pendingRead(ThreadContext *tc, Addr key, Cycles latency) const
{
    // Read hits from a common issue edge have a common due edge, even
    // for probes that overlapped a walk. Sharing a response skips a
    // replacement update, never the requesting access's permission check.
    if (!readProbes || nextLevelResponses.empty())
        return nullptr;
    const Tick when = tc->getCpuPtr()->clockEdge(latency);
    const auto slot = nextLevelResponses.find(when);
    if (slot == nextLevelResponses.end())
        return nullptr;
    // For two probe paths, the first two read lanes share a page
    // comparator. A third read can probe independently. A simultaneous
    // store neither uses that comparator nor displaces an earlier read.
    unsigned lanes = 0;
    unsigned probes = 0;
    const TlbEntry *first = nullptr;
    const auto &bucket = slot->second;
    for (auto it = bucket.rbegin(); it != bucket.rend(); ++it) {
        const auto &hit = *it;
        if (hit.tc != tc || hit.mode != BaseMMU::Read ||
            !demandReadProbe(hit.req) || !hit.leaf ||
            hit.leaf->logBytes != 12 || !validResponse(hit))
            continue;
        ++lanes;
        if (concAddrPcid(hit.leaf->vaddr, hit.pcid) != key)
            continue;
        if (lanes == 1)
            first = &*hit.leaf;
        if (hit.dataProbe && ++probes == readProbes)
            return &*hit.leaf;
    }
    return readProbes == 2 && lanes == 1 ? first : nullptr;
}

bool
TLB::resumeStoreProbe(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, const TlbEntry &walked)
{
    // A load walk installs the read leaf and updates the shared TLB.
    // A waiting store still needs its own write-side lookup. In
    // particular, never count an STLB hit just because two requests
    // shared a walker. Only an actual resident leaf supplies the probe.
    if (!sprData() || walked.logBytes != 12 || !walked.user ||
        !walked.writable || !walked.dirty || walked.uncacheable ||
        req->isPrefetch() || req->isCacheMaintenance() || req->isPTWalk() ||
        req->isLockedRMW() || req->isLLSC() || req->isAtomic() ||
        req->isStrictlyOrdered())
        return false;
    const Addr key = concAddrPcid(walked.vaddr, walked.pcid);
    const auto *leaf = static_cast<TLB *>(nextLevel())->lookup(key);
    if (!leaf || leaf->logBytes != 12 || leaf->paddr != walked.paddr)
        return false;
    dtlbStoreMissStats->countHit(tc);
    ++dtlbStoreMissStats->followerHits;
    scheduleResponse(req, tc, translation, BaseMMU::Write, leaf,
                     walked.pcid, nextLevelHitLatency);
    return true;
}

bool
TLB::resumeReadProbe(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, uint64_t pcid, Cycles waited)
{
    // An early follower consumes the walk result directly. A late one
    // can still find the new leaf during its original shared lookup.
    // Charge only the remaining probe time from the issue edge.
    const Cycles elapsed = nextLevelMissLatency + waited;
    if (elapsed >= loadWalkTail || elapsed >= nextLevelHitLatency ||
        !demandReadProbe(req))
        return false;

    const auto remaining = nextLevelHitLatency - elapsed;
    const Addr page = req->getVaddr() & ~mask(X86ISA::PageShift);
    const Addr key = concAddrPcid(page, pcid);
    const TlbEntry *leaf = pendingRead(tc, key, remaining);
    const bool joined = leaf != nullptr;
    if (leaf) {
        ++dtlbLoadMissStats->joinedHits;
        if (recordReadHits)
            translationFacts(req).stlbJoinedHit = true;
    } else {
        leaf = static_cast<TLB *>(nextLevel())->lookup(key);
        if (!leaf || leaf->logBytes != 12)
            return false;
        dtlbLoadMissStats->countHit(tc);
        ++dtlbLoadMissStats->followerHits;
        if (recordReadHits)
            translationFacts(req).stlbHit = true;
    }
    scheduleResponse(req, tc, translation, BaseMMU::Read, leaf, pcid,
                     remaining, !joined);
    return true;
}

void
TLB::scheduleResponse(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, BaseMMU::Mode mode,
    const TlbEntry *leaf, uint64_t pcid, Cycles latency, bool sharedProbe)
{
    auto *cpu = tc->getCpuPtr();
    auto *shared = static_cast<TLB *>(nextLevel());
    Tick store_ready = 0;
    if (sharedProbe && leaf && mode == BaseMMU::Write && !req->isPrefetch() &&
        leaf->logBytes == 12) {
        latency += store4kExtraCycles;
        // Only the leading request of an idle write port receives the
        // translation early. Consecutive probes still use the pipelined
        // return, including two writes to the same page.
        if (store4kForwardCycles && nextStoreIssue < curTick()) {
            store_ready = cpu->clockEdge(latency);
            latency = latency - store4kForwardCycles;
        }
        if (sprData())
            nextStoreIssue = cpu->nextCycle();
    }
    queueNextLevelResponse(cpu, cpu->clockEdge(latency),
        {req, tc, translation, mode,
         leaf ? std::optional<TlbEntry>(*leaf) : std::nullopt,
         pcid, invalidationGeneration, shared->invalidationGeneration,
         tc->readMiscRegNoEffect(misc_reg::Cr3),
         tc->readMiscRegNoEffect(misc_reg::Cr4),
         tc->readMiscRegNoEffect(misc_reg::Efer), store_ready,
         sprData() && sharedProbe && leaf && leaf->logBytes == 12 &&
             (!translation || !req->isPrefetch()) &&
             !req->isCacheMaintenance()});
}

void
TLB::queueNextLevelResponse(BaseCPU *cpu, Tick when, StlbResponse item)
{
    // An L1 TLB belongs to a CPU event queue. Do not silently combine events
    // from different queues if a configuration shares it across CPUs.
    panic_if(nextLevelResponseCpu &&
             nextLevelResponseCpu->eventQueue() != cpu->eventQueue(),
             "Delayed TLB responses cannot span CPU event queues");
    nextLevelResponseCpu = cpu;
    auto &bucket = nextLevelResponses[when];
    // The oldest request is at the back. Insert before equal ages to
    // keep issue order for fragments and requests without a sequence.
    auto at = std::lower_bound(bucket.begin(), bucket.end(), item,
        [](const auto &a, const auto &b) {
            return olderRequest(b.req, a.req);
        });
    bucket.insert(at, std::move(item));
    if (servingNextLevelResponses)
        return;
    // An older response may already be queued behind the data port.
    // Only the newly inserted deadline can move the event earlier.
    if (!nextLevelResponseEvent.scheduled())
        cpu->schedule(nextLevelResponseEvent, when);
    else if (when < nextLevelResponseEvent.when())
        cpu->reschedule(nextLevelResponseEvent, when);
}

void
TLB::serviceNextLevelResponses()
{
    servingNextLevelResponses = true;
    bool dataReturned = false;
    bool storeReturned = false;
    while (!nextLevelResponses.empty() &&
           nextLevelResponses.begin()->first <= curTick()) {
        auto it = nextLevelResponses.begin();
        // The split DTLBs share a pipelined 4 KiB STLB response port.
        // Preserve original deadlines so same-edge lookups still join.
        // A joined read or direct walk relay needs no second grant.
        const auto &head = it->second.back();
        if (head.dataProbe &&
            (head.adjacent() || !head.translation->squashed()) &&
            validResponse(head)) {
            if (dataReturned)
                break;
            dataReturned = true;
            storeReturned = head.mode == BaseMMU::Write;
        }
        auto response = std::move(it->second.back());
        it->second.pop_back();
        if (it->second.empty())
            nextLevelResponses.erase(it);
        deliverNextLevel(response);
    }
    servingNextLevelResponses = false;
    if (!nextLevelResponses.empty()) {
        const auto &[when, pending] = *nextLevelResponses.begin();
        // A backlogged read that has missed its response deadline
        // retries on the load port after a write grant. A newly due
        // read can flow into the next cycle without replay.
        const bool turnaround = storeReturned && when < curTick() &&
            pending.back().dataProbe && pending.back().mode == BaseMMU::Read;
        const Tick next = nextLevelResponseCpu->clockEdge(
            Cycles(turnaround ? 2 : 1));
        nextLevelResponseCpu->schedule(nextLevelResponseEvent,
            std::max(when, next));
    } else {
        nextLevelResponseCpu = nullptr;
    }
}

void
TLB::deliverNextLevel(StlbResponse &item)
{
    const auto &req = item.req;
    const auto mode = item.mode;
    auto *tc = item.tc;
    auto *translation = item.translation;
    if (item.adjacent()) {
        assert(req->isPrefetch() && item.leaf && mode == BaseMMU::Read);
        if (!validResponse(item)) {
            return;
        }
        const auto &leaf = *item.leaf;
        const Addr key = concAddrPcid(leaf.vaddr, item.pcid);
        if (!lookup(key, false, mode)) {
            insert(leaf.vaddr, leaf, item.pcid, false, mode);
        }
        // Adjacent probes feed both data banks. An ordinary demand
        // read does not seed the write bank. A later store still checks
        // permissions and handles a clean leaf through the dirty replay.
        if (!lookup(key, false, BaseMMU::Write)) {
            insert(leaf.vaddr, leaf, item.pcid, false, BaseMMU::Write);
        }
        return;
    }
    const bool squashed = translation->squashed();
    if (squashed || !validResponse(item)) {
        if (mode == BaseMMU::Read) {
            auto lookup = req->getExtension<L1IndexPreparation>();
            if (lookup && lookup->retainedAcrossStlbHit)
                lookup->invalidate();
        }
        if (squashed) {
            if (mode == BaseMMU::Execute)
                ++stats.stlbSquashes;
            translation->finish(std::make_shared<UnimpFault>("Squashed Inst"),
                                req, tc, mode);
        } else {
            if (mode == BaseMMU::Execute)
                ++stats.stlbRestarts;
            translateTiming(req, tc, translation, mode);
        }
        return;
    }

    if (!item.leaf) {
        // A concurrent fill can satisfy the miss before a walk is needed.
        bool delayed = false;
        auto fault = translate(req, tc, translation, mode, delayed,
                               true, true);
        if (!delayed)
            translation->finish(fault, req, tc, mode);
        return;
    }

    const auto &leaf = *item.leaf;
    insert(leaf.vaddr, leaf, item.pcid, false, mode, item.storeReadyAt);
    if (item.dataProbe && mode == BaseMMU::Write && leaf.logBytes == 12 &&
        !req->isPrefetch() && leaf.writable && !req->isCacheMaintenance()) {
        ++dtlbStoreMissStats->stlbLoadFills;
        if (offerStoreHitToLoad(leaf, item.pcid))
            ++dtlbStoreMissStats->stlbLoadRefreshes;
    }
    if (mode == BaseMMU::Execute)
        ++stats.stlbResponses;
    // Recheck permissions without consuming another store issue slot.
    issueTiming(req, tc, translation, mode, true);
}

TLB::ItlbMissStats::ItlbMissStats(statistics::Group *parent)
    : statistics::Group(parent, "ITLB_MISSES"),
      ADD_STAT(STLB_HIT, statistics::units::Count::get(),
               "Instruction TLB misses satisfied by the modeled shared TLB"),
      ADD_STAT(protectionReleases, statistics::units::Count::get(),
               "4 KiB instruction fills that released way protection")
{}

TLB::DtlbMissStats::DtlbMissStats(statistics::Group *parent, const char *name)
    : statistics::Group(parent, name),
      ADD_STAT(STLB_HIT, statistics::units::Count::get(),
               "Demand DTLB misses hitting STLB, including speculation"),
      ADD_STAT(userHits, statistics::units::Count::get(),
               "Demand STLB hits at CPL 3"),
      ADD_STAT(kernelHits, statistics::units::Count::get(),
               "Demand STLB hits below CPL 3"),
      ADD_STAT(followerHits, statistics::units::Count::get(),
               "Demand probes hitting STLB on a concurrent page fill")
{}

void
TLB::DtlbMissStats::countHit(ThreadContext *tc)
{
    const HandyM5Reg m5reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
    ++STLB_HIT;
    ++(m5reg.cpl == 3 ? userHits : kernelHits);
}

TLB::DtlbLoadMissStats::DtlbLoadMissStats(statistics::Group *parent)
    : DtlbMissStats(parent, "DTLB_LOAD_MISSES"),
      ADD_STAT(joinedHits, statistics::units::Count::get(),
               "Same-edge reads sharing a pending STLB hit")
{}

TLB::DtlbStoreMissStats::DtlbStoreMissStats(statistics::Group *parent)
    : DtlbMissStats(parent, "DTLB_STORE_MISSES"),
      ADD_STAT(stlbLoadFills, statistics::units::Count::get(),
               "Live writable store STLB responses offering a load leaf"),
      ADD_STAT(stlbLoadRefreshes, statistics::units::Count::get(),
               "Offers touching replacement state of a resident load entry"),
      ADD_STAT(queuedLookups, statistics::units::Count::get(),
               "Timing writes queued before looking up the store DTLB"),
      ADD_STAT(cancelledLookups, statistics::units::Count::get(),
               "Queued write translations squashed before lookup"),
      ADD_STAT(lookupWaitCycles, statistics::units::Cycle::get(),
               "Core cycles waiting to issue, summed over live queued writes")
{}

unsigned
TLB::sharedSet(Addr vpn, unsigned log_bytes) const
{
    const Addr page = vpn >> log_bytes;
    if (log_bytes == 12)
        return SprTlbTree::foldedSet(page);
    const unsigned domain = log_bytes == 30 ? 1 : 0;
    return domain * 128 + unsigned(page & 127);
}

unsigned
TLB::sharedTreeSlot(Addr vpn, unsigned log_bytes) const
{
    const unsigned group = sharedSet(vpn, log_bytes);
    const unsigned set = group % sharedTreeState.size();
    const unsigned start = set * SharedWays;
    if (log_bytes == 12)
        return start + SprTlbTree::victim(sharedTreeState[set]);

    // Large pages use LRU within the corresponding eight-way half.
    // They may displace a small page without training the 4 KiB tree.
    const unsigned first = start +
        (group / sharedTreeState.size()) * (SharedWays / 2);
    unsigned oldest = first;
    for (unsigned i = first; i < first + SharedWays / 2; ++i) {
        if (!tlb[i].trieHandle)
            return i;
        if (tlb[i].lruSeq < tlb[oldest].lruSeq)
            oldest = i;
    }
    return oldest;
}

void
TLB::removeEntry(TlbEntry *entry)
{
    assert(entry->trieHandle);
    TlbEntryTrie &owner = splitL1 && type() == TypeTLB::data &&
        unsigned(entry - tlb.data()) >= baseSize + 40 ? storeTrie : trie;
    owner.remove(entry->trieHandle);
    entry->trieHandle = nullptr;
    if (!sharedDomains)
        freeList.push_back(entry);
}

void
TLB::replaceEntry(TlbEntry *victim)
{
    // Demap and context changes use their own invalidation path.
    if (codeReplacement)
        codeReplacement(victim->vaddr, victim->logBytes);
    removeEntry(victim);
}

void
TLB::evictLRU()
{
    // Find the entry with the lowest (and hence least recently updated)
    // sequence number.

    unsigned lru = 0;
    for (unsigned i = 1; i < size; i++) {
        if (tlb[i].lruSeq < tlb[lru].lruSeq)
            lru = i;
    }

    replaceEntry(&tlb[lru]);
}

TlbEntry *
TLB::insert(Addr vpn, const TlbEntry &entry, uint64_t pcid, bool fillNextLevel,
            BaseMMU::Mode mode, Tick store_ready)
{
    const Addr key = entry.global && FullSystem ?
        (vpn & mask(48)) | (Addr(1) << 60) : concAddrPcid(vpn, pcid);

    if (splitL1) {
        const bool data = type() == TypeTLB::data;
        const bool store = data && mode == BaseMMU::Write;
        TlbEntryTrie &index = store ? storeTrie : trie;
        if (auto *existing = index.lookup(key)) return existing;

        if (sprData() && !store && entry.logBytes == 12) {
            // Place each set in six fixed slots: two ways per pair.
            // A hit or insertion selects the following pair for replacement;
            // within that pair, select the less recently used entry.
            const unsigned set = (vpn >> 12) % smallPageNextPair.size();
            const unsigned first_slot = set * 6;
            unsigned pair = smallPageNextPair[set];
            auto has_free_way = [&](unsigned p) {
                return !tlb[first_slot + p].trieHandle ||
                       !tlb[first_slot + p + 3].trieHandle;
            };
            // Keep an empty way before evicting a live entry after invalidation.
            if (!has_free_way(pair)) {
                for (unsigned offset = 1; offset < 3; ++offset) {
                    const unsigned candidate = (pair + offset) % 3;
                    if (has_free_way(candidate)) {
                        pair = candidate;
                        break;
                    }
                }
            }
            auto *a = &tlb[first_slot + pair];
            auto *b = &tlb[first_slot + pair + 3];
            TlbEntry *chosen = !a->trieHandle ? a : !b->trieHandle ? b :
                a->lruSeq < b->lruSeq ? a : b;
            if (chosen->trieHandle) {
                // The fixed pair immediately reuses this slot. Only an
                // initially free or invalidated way is on the free list.
                index.remove(chosen->trieHandle);
            } else {
                auto free = std::find(freeList.begin(), freeList.end(),
                                      chosen);
                panic_if(free == freeList.end(),
                         "DTLB pair entry missing from free list");
                freeList.erase(free);
            }
            *chosen = entry;
            chosen->vaddr = vpn;
            chosen->pcid = pcid;
            chosen->lruSeq = nextSeq();
            chosen->trieHandle = index.insert(key, FullSystem ?
                TlbEntryTrie::MaxBits - entry.logBytes : TlbEntryTrie::MaxBits, chosen);
            smallPageNextPair[set] = (pair + 1) % 3;
            if (fillNextLevel && nextLevel())
                static_cast<TLB *>(nextLevel())->insert(entry.vaddr, entry, pcid);
            return chosen;
        }

        unsigned first = 0, last = baseSize;
        const bool large = entry.logBytes == 21 || entry.logBytes == 22;
        const bool tree_store = store && usesStoreTree(entry.logBytes);
        unsigned set = 0, ways = 0;
        if (store) {
            first = baseSize + 40;
            last = first + 16;
            if (tree_store) {
                // Direct both allocation and replacement to the selected
                // leaf. An unused leaf outside that path stays available
                // for a later access with different history.
                first += SprTlbTree::victim(storeTreeState);
                last = first + 1;
            }
        } else if (large) {
            ways = data ? 4 : 8;
            set = data ? ((vpn >> 22) & 7) :
                         ((vpn >> entry.logBytes) & 3);
            first = baseSize + set * ways;
            last = first + ways;
        } else if (data && entry.logBytes == 30) {
            first = baseSize + 32;
            last = first + 8;
        }
        if (sprItlb && entry.logBytes == 12) {
            const unsigned start = SprItlbSet::first(vpn);
            const auto choice = SprItlbSet::choose(
                &tlb[start], itlbProtectedSince, lruSeq);
            if (choice.release) {
                itlbProtectedSince = lruSeq;
                if (itlbMissStats)
                    ++itlbMissStats->protectionReleases;
            }
            first = start + choice.way;
            last = first + 1;
        } else if (first == 0 && entry.logBytes == 12) {
            const unsigned target = (vpn >> 12) % (baseSize / smallPageWays);
            unsigned used = 0;
            TlbEntry *victim = nullptr;
            for (unsigned i = 0; i < baseSize; ++i) {
                auto &candidate = tlb[i];
                if (candidate.trieHandle && candidate.logBytes == 12 &&
                    (candidate.vaddr >> 12) % (baseSize / smallPageWays) == target) {
                    ++used;
                    if (!victim || candidate.lruSeq < victim->lruSeq)
                        victim = &candidate;
                }
            }
            if (used >= smallPageWays)
                replaceEntry(victim);
        }
        auto free = std::find_if(freeList.begin(), freeList.end(),
            [&](TlbEntry *candidate) {
                const auto position = unsigned(candidate - tlb.data());
                return position >= first && position < last;
            });
        if (free == freeList.end()) {
            TlbEntry *victim = nullptr;
            if (data && !store && large) {
                const unsigned bits = largePageTree[set];
                const unsigned half = bits & 1;
                const unsigned leaf = (bits >> (half ? 2 : 1)) & 1;
                victim = &tlb[first + 2 * half + leaf];
            } else {
                for (unsigned i = first; i < last; ++i)
                    if (!victim || tlb[i].lruSeq < victim->lruSeq)
                        victim = &tlb[i];
            }
            replaceEntry(victim);
            free = std::prev(freeList.end());
        }
        TlbEntry *chosen = *free;
        freeList.erase(free);
        const unsigned way = unsigned(chosen - tlb.data()) - first;
        *chosen = entry;
        chosen->vaddr = vpn;
        chosen->pcid = pcid;
        chosen->lruSeq = nextSeq();
        chosen->trieHandle = index.insert(key, FullSystem ?
            TlbEntryTrie::MaxBits - entry.logBytes : TlbEntryTrie::MaxBits, chosen);
        if (tree_store) {
            storeReady[first - (baseSize + 40)] = store_ready;
            SprTlbTree::touch(storeTreeState, first - (baseSize + 40));
        } else if (data && !store && large) {
            auto &bits = largePageTree[set];
            const unsigned half = way / 2, leaf = way % 2;
            bits = (bits & ~1U) | (1U - half);
            const unsigned bit = half ? 2 : 1;
            bits = (bits & ~(1U << bit)) | ((1U - leaf) << bit);
        }
        if (fillNextLevel && nextLevel())
            static_cast<TLB *>(nextLevel())->insert(entry.vaddr, entry, pcid);
        return chosen;
    }

    // If somebody beat us to it, just use that existing entry.
    TlbEntry *newEntry = trie.lookup(key);
    if (newEntry) {
        return newEntry;
    }

    if (sharedDomains) {
        // Cold starts include KVM handoffs with all tree bits zero.
        // Once a translation has been inserted, even a full invalidation
        // or an empty checkpoint must preserve the evolved directions.
        if (!lruSeq) {
            for (unsigned i = 0; i < sharedTreeState.size(); ++i)
                sharedTreeState[i] = SprTlbTree::coldSharedState(i);
        }
        const unsigned pos = sharedTreeSlot(vpn, entry.logBytes);
        newEntry = &tlb[pos];
        if (sharedFill)
            sharedFill(vpn, entry.logBytes, pos,
                       newEntry->trieHandle ? newEntry->vaddr : MaxAddr, pcid);
        if (newEntry->trieHandle)
            removeEntry(newEntry);
        if (entry.logBytes == 12)
            SprTlbTree::touch(sharedTreeState[pos / SharedWays],
                              pos % SharedWays);
    } else if (smallPageWays && entry.logBytes == 12) {
        const auto set = (vpn >> 12) % (size / smallPageWays);
        unsigned used = 0;
        TlbEntry *victim = nullptr;
        for (auto &candidate : tlb) {
            if (candidate.trieHandle && candidate.logBytes == 12 &&
                (candidate.vaddr >> 12) % (size / smallPageWays) == set) {
                ++used;
                if (!victim || candidate.lruSeq < victim->lruSeq)
                    victim = &candidate;
            }
        }
        if (used >= smallPageWays) {
            replaceEntry(victim);
        }
    }
    if (!sharedDomains) {
        if (freeList.empty())
            evictLRU();
        newEntry = freeList.front();
        freeList.pop_front();
    }

    *newEntry = entry;
    newEntry->lruSeq = nextSeq();
    newEntry->vaddr = vpn;
    newEntry->pcid = pcid;
    if (FullSystem) {
        newEntry->trieHandle =
        trie.insert(key, TlbEntryTrie::MaxBits-entry.logBytes, newEntry);
    }
    else {
        newEntry->trieHandle =
        trie.insert(key, TlbEntryTrie::MaxBits, newEntry);
    }
    if (fillNextLevel && nextLevel())
        static_cast<TLB *>(nextLevel())->insert(entry.vaddr, entry, pcid);
    return newEntry;
}

bool
TLB::usesWriteBack(ThreadContext *tc, const TlbEntry &leaf)
{
    const unsigned index = (unsigned(leaf.patBit) << 2) |
        (unsigned(leaf.uncacheable) << 1) | unsigned(leaf.pwt);
    const RegVal pat = tc->readMiscRegNoEffect(misc_reg::Pat);
    return ((pat >> (8 * index)) & 0xff) == 6;
}

std::optional<TLB::AdjacentTarget>
TLB::adjacentTarget(ThreadContext *tc, Addr va, uint64_t pcid,
                    std::optional<uint64_t> cycle, const RepCopyAccess *source)
{
    auto next = adjacentPage.observe(va, pcid, invalidationGeneration, cycle,
                                     source ? source->instance : 0,
                                     source ? std::optional(source->grant) : std::nullopt);
    if (!next)
        return {};
    const Addr key = concAddrPcid(*next, pcid);
    if (lookup(key, false, BaseMMU::Read))
        return {};
    auto *shared = static_cast<TLB *>(nextLevel());
    auto *leaf = shared->lookup(key, true, BaseMMU::Read);
    if (leaf && (leaf->logBytes != 12 || !leaf->user || leaf->uncacheable ||
                 !usesWriteBack(tc, *leaf)))
        return {};
    return AdjacentTarget{*next, leaf};
}

void
TLB::scheduleAdjacentHit(ThreadContext *tc, const RequestPtr &source,
                         const AdjacentTarget &target, uint64_t pcid)
{
    // Repeated pairs can target a page awaiting its response. Do not
    // allocate another port turn, or let a probe serve a demand early.
    for (const auto &slot : nextLevelResponses) {
        for (const auto &item : slot.second) {
            if (item.adjacent() && item.tc == tc && item.pcid == pcid &&
                item.leaf->vaddr == target.page && validResponse(item))
                return;
        }
    }
    auto probe = std::make_shared<Request>(
        target.page, 1, Request::PREFETCH, source->requestorId(), 0,
        tc->contextId());
    scheduleResponse(probe, tc, nullptr, BaseMMU::Read, target.resident,
                     pcid, walker->adjacentIssueDelay() + nextLevelHitLatency,
                     true);
}

std::optional<Addr>
TLB::warmupAdjacentRead(ThreadContext *tc, Addr va, const TlbEntry &leaf,
                        std::vector<Addr> &ptes)
{
    ptes.clear();
    if (!adjacentPage.enabled() || leaf.logBytes != 12 || !leaf.user ||
        leaf.uncacheable || !usesWriteBack(tc, leaf))
        return {};
    auto target = adjacentTarget(tc, va, leaf.pcid);
    if (!target)
        return {};
    if (target->resident) {
        insert(target->page, *target->resident, leaf.pcid,
               false, BaseMMU::Read);
        insert(target->page, *target->resident, leaf.pcid,
               false, BaseMMU::Write);
        return target->page;
    }
    if (walker->warmupProbe(tc, target->page, ptes))
        return target->page;
    return {};
}

std::map<Addr, Addr>
TLB::readPages4K(uint16_t pcid) const
{
    // A boundary observation must not update a trie, replacement policy
    // or miss counter. Store-only slots follow the split read bank.
    std::map<Addr, Addr> pages;
    for (unsigned i = 0; i < baseSize; ++i) {
        const auto &leaf = tlb[i];
        if (leaf.trieHandle && leaf.user && leaf.logBytes == 12 &&
            (leaf.global || leaf.pcid == pcid))
            pages.emplace(leaf.vaddr >> 12, leaf.paddr >> 12);
    }
    return pages;
}

TLB::WarmupResult
TLB::warmupAccess(ThreadContext *tc, Addr va, const TlbEntry &leaf,
                  BaseMMU::Mode mode, std::vector<Addr> &ptes)
{
    ptes.clear();
    const Addr key = concAddrPcid(va & ~Addr(4095), leaf.pcid);
    if (lookup(key, true, mode))
        return {WarmupSource::L1};

    auto *shared = static_cast<TLB *>(nextLevel());
    const bool hit = shared && shared->lookup(key, true, mode);
    if (!hit) {
        Addr pa = va;
        unsigned bits;
        auto fault = getWalker()->startFunctional(
            tc, pa, bits, mode, nullptr, &ptes);
        fatal_if(fault != NoFault || pa != leaf.paddr || bits != leaf.logBytes,
                 "Unstable warmup walk at %#x", va);
    }
    insert(leaf.vaddr, leaf, leaf.pcid, !hit, mode);
    WarmupResult result{hit ? WarmupSource::Shared : WarmupSource::Walk};
    if (sprData() && mode == BaseMMU::Write && leaf.logBytes == 12 &&
        leaf.writable) {
        // Prefix writes are completed stores. A shared response trains
        // the read bank on a resident hit. A walk only offers an insert
        // (see WalkerState::releaseFollowers). Neither path reaches the
        // shared tree twice or counts a demand in the timing statistics.
        result.offeredRead = true;
        if (hit)
            result.refreshedRead = offerStoreHitToLoad(leaf, leaf.pcid);
        else
            insert(leaf.vaddr, leaf, leaf.pcid, false, BaseMMU::Read);
    }
    return result;
}

size_t
TLB::supplementReads(const std::vector<ReadCandidate> &rows)
{
    if (rows.empty() || (!sprData() && !sharedDomains))
        return 0;
    std::map<unsigned, std::vector<size_t>> sets;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto &entry = *rows[i].first;
        const Addr vpn = entry.vaddr;
        if (entry.logBytes == 12 &&
            !lookup(concAddrPcid(vpn, entry.pcid), false)) {
            const unsigned set = sprData() ?
                (vpn >> 12) % smallPageNextPair.size() : sharedSet(vpn, 12);
            sets[set].push_back(i);
        }
    }
    std::vector<bool> keep(rows.size());
    for (auto &[set, indices] : sets) {
        size_t room = 0;
        if (sprData()) {
            for (unsigned i = 0; i < 6; ++i)
                room += !tlb[set * 6 + i].trieHandle;
        } else {
            // Preview the actual PLRU path. Stop at the first live leaf.
            auto tree = lruSeq ? sharedTreeState[set] :
                SprTlbTree::coldSharedState(set);
            unsigned used = 0;
            while (room < indices.size()) {
                const unsigned way = SprTlbTree::victim(tree);
                if ((used & (1u << way)) || tlb[set * SharedWays + way].trieHandle)
                    break;
                used |= 1u << way;
                SprTlbTree::touch(tree, way);
                ++room;
            }
        }
        if (room < indices.size()) {
            std::stable_sort(indices.begin(), indices.end(),
                [&](size_t a, size_t b) { return rows[a].second < rows[b].second; });
            indices.resize(room);
        }
        for (auto i : indices)
            keep[i] = true;
    }
    size_t added = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!keep[i])
            continue;
        const auto &entry = *rows[i].first;
        insert(entry.vaddr, entry, entry.pcid, false, BaseMMU::Read);
        ++added;
    }
    return added;
}

TlbEntry *
TLB::lookup(Addr va, bool update_lru, BaseMMU::Mode mode, bool timed_issue)
{
    TlbEntryTrie &index = splitL1 && type() == TypeTLB::data &&
        mode == BaseMMU::Write ? storeTrie : trie;
    TlbEntry *entry = index.lookup(va);
    if (!entry && FullSystem)
        entry = index.lookup((va & mask(48)) | (Addr(1) << 60));
    if (entry && timed_issue && mode == BaseMMU::Write &&
        store4kForwardCycles && entry->logBytes == 12) {
        const auto way = unsigned(entry - tlb.data()) - (baseSize + 40);
        assert(way < storeReady.size());
        if (curTick() < storeReady[way])
            return nullptr;
    }
    if (entry && update_lru) {
        entry->lruSeq = nextSeq();
        const unsigned pos = unsigned(entry - tlb.data());
        if (sharedDomains && entry->logBytes == 12)
            SprTlbTree::touch(sharedTreeState[pos / SharedWays],
                              pos % SharedWays);
        if (sprData() && entry->logBytes == 12 &&
            pos < baseSize) {
            const unsigned set = pos / 6;
            smallPageNextPair[set] = ((pos % 6) % 3 + 1) % 3;
        }
        if (pos >= baseSize + 40 && usesStoreTree(entry->logBytes))
            SprTlbTree::touch(storeTreeState, pos - (baseSize + 40));
        if (splitL1 && type() == TypeTLB::data &&
            pos >= baseSize && pos < baseSize + 32) {
            const unsigned set = (pos - baseSize) / 4, way = (pos - baseSize) % 4;
            auto &bits = largePageTree[set];
            const unsigned half = way / 2, bit = half ? 2 : 1;
            bits = (bits & ~1U) | (1U - half);
            bits = (bits & ~(1U << bit)) | ((1U - way % 2) << bit);
        }
    }
    return entry;
}

bool
TLB::offerStoreHitToLoad(const TlbEntry &leaf, uint64_t pcid)
{
    // The lookup trains replacement without a demand translation.
    const bool resident = lookup(concAddrPcid(leaf.vaddr, pcid), true,
                                 BaseMMU::Read);
    insert(leaf.vaddr, leaf, pcid, false, BaseMMU::Read);
    return resident;
}

void
TLB::flushAll()
{
    functional_mmu::CommandScope mmu_command(this, fastsim::fst::mmuctl::CommandKind::FlushAll, 0, 0, true);
    ++invalidationGeneration;
    if (walker->pagingStructureCache)
        walker->pagingStructureCache->invalidate();
    if (codeInvalidation) codeInvalidation();
    if (nextLevel()) {
        functional_mmu::EdgeScope mmu_edge(mmu_command, this, nextLevel());
        static_cast<TLB *>(nextLevel())->flushAll();
    }
    DPRINTF(TLB, "Invalidating all entries.\n");
    for (unsigned i = 0; i < size; i++) {
        if (tlb[i].trieHandle) {
            removeEntry(&tlb[i]);
        }
    }
}

bool
TLB::knownWriteBackAccess(ThreadContext *tc, Addr address, unsigned bytes,
                         BaseMMU::Mode mode)
{
    // Reuse resident confirmed leaf metadata without a translation request,
    // fill, replacement update or translation service/statistics charge.
    if (!FullSystem || !bytes || bytes > 4096 - (address & 4095) ||
        bits(address, 63, 48) != (bits(address, 47) ? 0xffff : 0)) return false;
    const HandyM5Reg mode_reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);
    if (!mode_reg.prot || !mode_reg.paging || mode_reg.mode != LongMode ||
        mode_reg.cpl != 3) return false;
    const CR4 cr4 = tc->readMiscRegNoEffect(misc_reg::Cr4);
    const CR3 cr3 = tc->readMiscRegNoEffect(misc_reg::Cr3);
    const auto key = concAddrPcid(address & ~Addr(4095), cr4.pcide ? cr3.pcid : 0);
    auto entry = lookup(key, false, mode);
    // The read bank also retains leaf write permission and memory type.
    // It can establish qualification while a store-bank translation waits.
    if (!entry && mode == BaseMMU::Write) entry = lookup(key, false, BaseMMU::Read);
    if (!entry || !entry->user || entry->uncacheable ||
        (mode == BaseMMU::Write && !entry->writable)) return false;
    const unsigned pat_index = (unsigned(entry->patBit) << 2) |
        (unsigned(entry->uncacheable) << 1) | unsigned(entry->pwt);
    const RegVal pat = tc->readMiscRegNoEffect(misc_reg::Pat);
    const Addr physical = entry->paddr | (address & mask(entry->logBytes));
    return ((pat >> (8 * pat_index)) & 0xff) == 6 &&
        tc->getSystemPtr()->isMemAddr(physical) &&
        tc->getSystemPtr()->isMemAddr(physical + bytes - 1);
}

void
TLB::setConfigAddress(uint32_t addr)
{
    configAddress = addr;
}

void
TLB::flushNonGlobal(int pcid)
{
    functional_mmu::CommandScope mmu_command(this, fastsim::fst::mmuctl::CommandKind::FlushNonGlobal, 0, 0, true);
    ++invalidationGeneration;
    if (walker->pagingStructureCache)
        walker->pagingStructureCache->invalidate(pcid);
    if (codeInvalidation) codeInvalidation();
    if (nextLevel()) {
        functional_mmu::EdgeScope mmu_edge(mmu_command, this, nextLevel());
        static_cast<TLB *>(nextLevel())->flushNonGlobal(pcid);
    }
    DPRINTF(TLB, "Invalidating all non global entries.\n");
    for (unsigned i = 0; i < size; i++) {
        if (tlb[i].trieHandle && !tlb[i].global &&
            (pcid < 0 || tlb[i].pcid == pcid)) {
            removeEntry(&tlb[i]);
        }
    }
}

void
TLB::demapPage(Addr va, uint64_t asn)
{
    invalidatePage(va, asn, true);
}

void
TLB::contextChanged()
{
    ++invalidationGeneration;
    if (codeInvalidation) codeInvalidation();
    if (nextLevel()) static_cast<TLB *>(nextLevel())->contextChanged();
}

void
TLB::invalidatePage(Addr va, uint16_t pcid, bool include_global,
                    bool page_fault)
{
    functional_mmu::CommandScope mmu_command(this, fastsim::fst::mmuctl::CommandKind::DemapPage, va, pcid, true);
    ++invalidationGeneration;
    // SDM Vol. 3A 5.10.4.1. A page fault needs only the prefixes on
    // its own path. INVLPG still clears every prefix for this PCID.
    if (walker->pagingStructureCache)
        walker->pagingStructureCache->invalidate(
            pcid, page_fault ? std::optional<Addr>(va) : std::nullopt);
    bool removed = false;
    if (nextLevel()) {
        functional_mmu::EdgeScope mmu_edge(mmu_command, this, nextLevel());
        static_cast<TLB *>(nextLevel())->invalidatePage(
            va, pcid, include_global, page_fault);
    }
    // Scan both load and store banks, including overlapping large pages.
    for (unsigned i = 0; i < size; ++i) {
        auto &entry = tlb[i];
        if (entry.trieHandle &&
            ((entry.global && include_global) ||
             (!entry.global && entry.pcid == pcid)) &&
            (va & ~mask(entry.logBytes)) == entry.vaddr) {
            removed = true;
            removeEntry(&entry);
        }
    }
    // A data page fault with no corresponding instruction translation
    // cannot evict an ITLB entry. In-flight walks still see the generation.
    if (codeInvalidation && (removed || !page_fault))
        codeInvalidation();
}

namespace
{

Cycles
localMiscRegAccess(bool read, RegIndex regNum,
                   ThreadContext *tc, PacketPtr pkt)
{
    if (read) {
        RegVal data = htole(tc->readMiscReg(regNum));
        assert(pkt->getSize() <= sizeof(RegVal));
        pkt->setData((uint8_t *)&data);
    } else {
        RegVal data = htole(tc->readMiscRegNoEffect(regNum));
        assert(pkt->getSize() <= sizeof(RegVal));
        pkt->writeData((uint8_t *)&data);
        tc->setMiscReg(regNum, letoh(data));
    }
    return Cycles(1);
}

} // anonymous namespace

Fault
TLB::translateInt(bool read, RequestPtr req, ThreadContext *tc)
{
    DPRINTF(TLB, "Addresses references internal memory.\n");
    Addr vaddr = req->getVaddr();
    Addr prefix = (vaddr >> 3) & IntAddrPrefixMask;
    if (prefix == IntAddrPrefixCPUID) {
        panic("CPUID memory space not yet implemented!\n");
    } else if (prefix == IntAddrPrefixMSR) {
        vaddr = (vaddr >> 3) & ~IntAddrPrefixMask;

        RegIndex regNum;
        if (!msrAddrToIndex(regNum, vaddr))
            return std::make_shared<GeneralProtection>(0);
        // IA32_PRED_CMD is a write-only command, not readable MSR state.
        if (read && regNum == misc_reg::PredCmd)
            return std::make_shared<GeneralProtection>(0);

        req->setPaddr(req->getVaddr());
        req->setLocalAccessor(
            [read,regNum](ThreadContext *tc, PacketPtr pkt)
            {
                return localMiscRegAccess(read, regNum, tc, pkt);
            }
        );

        recordFunctionalSpecialTranslation(req, fastsim::fst::TranslationKind::kMsr,
            tc->readMiscRegNoEffect(misc_reg::Cr3) & ~uint64_t(0xfff));
        return NoFault;
    } else if (prefix == IntAddrPrefixIO) {
        // TODO If CPL > IOPL or in virtual mode, check the I/O permission
        // bitmap in the TSS.

        auto functionalKind = fastsim::fst::TranslationKind::kIo;
        Addr IOPort = vaddr & ~IntAddrPrefixMask;
        // Make sure the address fits in the expected 16 bit IO address
        // space.
        assert(!(IOPort & ~0xFFFF));
        if (IOPort == 0xCF8 && req->getSize() == 4) {
            functionalKind = fastsim::fst::TranslationKind::kPciConfig;
            req->setPaddr(req->getVaddr());
            req->setLocalAccessor(
                [read](ThreadContext *tc, PacketPtr pkt)
                {
                    return localMiscRegAccess(
                            read, misc_reg::PciConfigAddress, tc, pkt);
                }
            );
        } else if ((IOPort & ~mask(2)) == 0xCFC) {
            req->setFlags(Request::UNCACHEABLE | Request::STRICT_ORDER);
            Addr configAddress =
                tc->readMiscRegNoEffect(misc_reg::PciConfigAddress);
            if (bits(configAddress, 31, 31)) {
                functionalKind = fastsim::fst::TranslationKind::kPciConfig;
                req->setPaddr(PhysAddrPrefixPciConfig |
                        mbits(configAddress, 30, 2) |
                        (IOPort & mask(2)));
            } else {
                req->setPaddr(PhysAddrPrefixIO | IOPort);
            }
        } else {
            req->setFlags(Request::UNCACHEABLE | Request::STRICT_ORDER);
            req->setPaddr(PhysAddrPrefixIO | IOPort);
        }
        recordFunctionalSpecialTranslation(req, functionalKind,
            tc->readMiscRegNoEffect(misc_reg::Cr3) & ~uint64_t(0xfff));
        return NoFault;
    } else {
        panic("Access to unrecognized internal address space %#x.\n",
                prefix);
    }
}

Fault
TLB::finalizePhysical(const RequestPtr &req,
                      ThreadContext *tc, BaseMMU::Mode mode) const
{
    Addr paddr = req->getPaddr();

    if (m5opRange.contains(paddr)) {
        req->setFlags(Request::STRICT_ORDER);
        uint8_t func;
        pseudo_inst::decodeAddrOffset(paddr - m5opRange.start(), func);
        // These address-ABI loads leave the architectural registers to
        // KVM, including the RuntimeReady hypercall. HANDOFF also requests
        // a halt after the load completes.
        const bool context_unchanged = mode == BaseMMU::Read &&
            (func == M5OP_QUIESCE_TIME || func == M5OP_RPNS ||
             func == M5OP_SUM || func == M5OP_INIT_PARAM ||
             func == M5OP_READ_FILE || func == M5OP_WRITE_FILE ||
             func == M5OP_HYPERCALL);
        req->setLocalAccessor(
            [func, mode](ThreadContext *tc, PacketPtr pkt) -> Cycles
            {
                uint64_t ret;
                // The address ABI returns through the load destination; it
                // does not also modify RAX for arbitrary memory accesses.
                pseudo_inst::pseudoInst<X86PseudoInstABI, false>(tc, func, ret);
                if (mode == BaseMMU::Read) {
                    if (pkt->getSize() < sizeof(ret))
                        pkt->setUintX(ret, ByteOrder::little);
                    else
                        pkt->setLE(ret);
                }
                return Cycles(1);
            }
        , !context_unchanged);
        recordFunctionalSpecialTranslation(req, fastsim::fst::TranslationKind::kM5,
            tc->readMiscRegNoEffect(misc_reg::Cr3) & ~uint64_t(0xfff));
    } else if (FullSystem) {
        // Check for an access to the local APIC
        LocalApicBase localApicBase =
            tc->readMiscRegNoEffect(misc_reg::ApicBase);
        AddrRange apicRange(localApicBase.base * PageBytes,
                            (localApicBase.base + 1) * PageBytes);

        if (apicRange.contains(paddr)) {
            // The Intel developer's manuals say the below restrictions apply,
            // but the linux kernel, because of a compiler optimization, breaks
            // them.
            /*
            // Check alignment
            if (paddr & ((32/8) - 1))
                return new GeneralProtection(0);
            // Check access size
            if (req->getSize() != (32/8))
                return new GeneralProtection(0);
            */
            // Force the access to be uncacheable.
            req->setFlags(Request::UNCACHEABLE | Request::STRICT_ORDER);
            req->setPaddr(x86LocalAPICAddress(tc->contextId(),
                                              paddr - apicRange.start()));
            recordFunctionalSpecialTranslation(req, fastsim::fst::TranslationKind::kLocalApic,
                tc->readMiscRegNoEffect(misc_reg::Cr3) & ~uint64_t(0xfff));
        }
    }

    return NoFault;
}

Fault
TLB::resolveLookup(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, BaseMMU::Mode mode, Addr key,
    uint64_t pcid, bool timing, bool returned, TlbEntry *&entry, bool &delayed)
{
    entry = lookup(key, true, mode, timing && !returned);
    bool copyHead = false;
    if (timing && translation && !returned && sprData()) {
        if (auto copy = req->getExtension<RepCopyAccess>()) {
            auto &last = mode == BaseMMU::Read ?
                lastCopySource : lastCopyDestination;
            if (last < copy->instance) {
                last = copy->instance;
                const HandyM5Reg m5reg =
                    tc->readMiscRegNoEffect(misc_reg::M5Reg);
                copyHead = m5reg.cpl == 3 && m5reg.submode == SixtyFourBitMode;
            }
        }
    }
    if (!returned) {
        switch (mode) {
          case BaseMMU::Read:
            ++stats.rdAccesses;
            if (!entry) ++stats.rdMisses;
            break;
          case BaseMMU::Write:
            ++stats.wrAccesses;
            if (!entry) ++stats.wrMisses;
            break;
          case BaseMMU::Execute:
            ++stats.exAccesses;
            if (!entry) {
                ++stats.exMisses;
                if (auto miss = req->getExtension<InstFetchMisses>())
                    miss->bits |= InstFetchMisses::Itlb;
            }
            break;
          default:
            panic("Invalid translation mode");
        }
    }
    if (entry)
        return NoFault;

    // A returned miss rechecks the current L1 and STLB without paying
    // for a second delayed response. Each access still checks permissions.
    auto *shared = FullSystem ? static_cast<TLB *>(nextLevel()) : nullptr;
    const bool timed = timing && translation && !returned;
    const TlbEntry *leaf = nullptr;
    if (shared && timed && mode == BaseMMU::Read && demandReadProbe(req))
        leaf = pendingRead(tc, key, nextLevelHitLatency);
    const bool joined = leaf != nullptr;
    if (!joined && shared)
        leaf = shared->lookup(key);

    if (timing && (mode == BaseMMU::Read || mode == BaseMMU::Execute)) {
        auto early = req->getExtension<L1IndexPreparation>();
        if (early && early->speculative) {
            if (leaf && timed && mode == BaseMMU::Read &&
                !req->isReadModifyWrite() && !req->isPrefetch() &&
                !req->isMasked() && !req->isPTWalk() && !req->isSwap() &&
                !req->isCacheMaintenance() &&
                !(req->getFlags() & Request::REP_BULK) && !leaf->uncacheable)
                early->retainedAcrossStlbHit = true;
            else
                early->invalidate();
        }
    }

    const bool demand = timing && translation && !req->isPrefetch();
    if (leaf) {
        if (mode == BaseMMU::Execute && itlbMissStats)
            ++itlbMissStats->STLB_HIT;
        if (demand && mode == BaseMMU::Read && dtlbLoadMissStats) {
            if (joined)
                ++dtlbLoadMissStats->joinedHits;
            else
                dtlbLoadMissStats->countHit(tc);
            if (recordReadHits) {
                auto &facts = translationFacts(req);
                facts.stlbHit |= !joined;
                facts.stlbJoinedHit |= joined;
            }
        }
        if (demand && mode == BaseMMU::Write && dtlbStoreMissStats)
            dtlbStoreMissStats->countHit(tc);
    }

    Cycles latency = leaf ? nextLevelHitLatency : nextLevelMissLatency;
    if (shared && timed && latency > Cycles(0)) {
        if (sprItlb && leaf && leaf->logBytes == 12 && itlb4kReuseCycles &&
            SprItlbSet::choose(&tlb[SprItlbSet::first(key)],
                               itlbProtectedSince, lruSeq).release)
            latency += itlb4kReuseCycles;
        scheduleResponse(req, tc, translation, mode, leaf, pcid, latency,
                         !joined);
        delayed = true;
        return NoFault;
    }
    if (leaf) {
        entry = insert(leaf->vaddr, *leaf, pcid, false, mode);
        return NoFault;
    }
    if (!FullSystem)
        return NoFault;

    if (shared && demand && copyHead) {
        // Check the starting addresses of the string on the read side.
        // This translation-only probe never accesses data. The original
        // memory operation rechecks its own address and permissions,
        // including any outstanding write fault, after the probe retires.
        struct HeadCheck : public BaseMMU::Translation
        {
            TLB &owner;
            RequestPtr original;
            BaseMMU::Translation *consumer;
            BaseMMU::Mode access;
            uint64_t pcid;

            HeadCheck(TLB &tlb, const RequestPtr &r,
                      BaseMMU::Translation *t, BaseMMU::Mode m, uint64_t id)
                : owner(tlb), original(r), consumer(t), access(m), pcid(id)
            {}
            bool squashed() const override { return consumer->squashed(); }
            void markDelayed() override {}
            void
            finish(const Fault &, const RequestPtr &, ThreadContext *tc,
                   BaseMMU::Mode) override
            {
                // The old leader is still on the walker's list during
                // this callback. Retry no earlier than the next cycle.
                owner.scheduleResponse(original, tc, consumer, access,
                                       nullptr, pcid, Cycles(1), false);
                delete this;
            }
        };
        auto check = std::make_shared<Request>(req->getVaddr(), 1,
            req->getFlags(), req->requestorId(), req->getPC(), tc->contextId());
        check->setReqInstSeqNum(req->getReqInstSeqNum());
        delayed = true;
        return walker->start(tc, new HeadCheck(*this, req, translation, mode,
                                               pcid), check, BaseMMU::Read);
    }
    if (shared && demand && mode != BaseMMU::Execute)
        translationFacts(req).stlbMiss = true;
    auto fault = walker->start(tc, translation, req, mode);
    delayed = timing || fault != NoFault;
    if (!delayed) {
        entry = lookup(key, true, mode);
        panic_if(!entry, "Completed atomic walk has no leaf");
    }
    return fault;
}

Fault
TLB::translate(const RequestPtr &req,
        ThreadContext *tc, BaseMMU::Translation *translation,
        BaseMMU::Mode mode, bool &delayedResponse, bool timing,
        bool nextLevelLookupCompleted)
{
    // Retries and failed translations cannot expose an older Request's facts.
    req->removeExtension<FunctionalTranslationExtension>();
    fastsim::fst::TranslationMapping functionalMapping;
    bool functionalLeaf = false;
    bool write_back = false;
    Request::Flags flags = req->getFlags();
    int seg = flags & SegmentFlagMask;
    const bool storeCheck = req->isReadModifyWrite();
    const auto fault_mode = mode == BaseMMU::Read && storeCheck ?
        BaseMMU::Write : mode;

    delayedResponse = false;

    // If this is true, we're dealing with a request to a non-memory address
    // space.
    if (seg == segment_idx::Ms) {
        return translateInt(mode == BaseMMU::Read, req, tc);
    }

    Addr vaddr = req->getVaddr();
    DPRINTF(TLB, "Translating vaddr %#x.\n", vaddr);

    HandyM5Reg m5Reg = tc->readMiscRegNoEffect(misc_reg::M5Reg);

    const Addr logAddrSize = (flags >> AddrSizeFlagShift) & AddrSizeFlagMask;
    const int addrSize = 8 << logAddrSize;
    const Addr addrMask = mask(addrSize);

    // If protected mode has been enabled...
    if (m5Reg.prot) {
        DPRINTF(TLB, "In protected mode.\n");
        if (m5Reg.submode == SixtyFourBitMode && !req->isPrefetch() &&
            !canonicalRange(vaddr, req->getSize())) {
            if (mode != BaseMMU::Execute && seg == segment_idx::Ss)
                return std::make_shared<StackFault>(0);
            return std::make_shared<GeneralProtection>(0);
        }
        // If we're not in 64-bit mode, do protection/limit checks
        if (m5Reg.mode != LongMode) {
            DPRINTF(TLB, "Not in long mode. Checking segment protection.\n");

            // CPUs won't know to use CS when building fetch requests, so we
            // need to override the value of "seg" here if this is a fetch.
            if (mode == BaseMMU::Execute)
                seg = segment_idx::Cs;

            SegAttr attr = tc->readMiscRegNoEffect(misc_reg::segAttr(seg));
            // Check for an unusable segment.
            if (attr.unusable) {
                DPRINTF(TLB, "Unusable segment.\n");
                return std::make_shared<GeneralProtection>(0);
            }
            bool expandDown = false;
            if (seg >= segment_idx::Es && seg <= segment_idx::Hs) {
                if (!attr.writable && (mode == BaseMMU::Write || storeCheck)) {
                    DPRINTF(TLB, "Tried to write to unwritable segment.\n");
                    return std::make_shared<GeneralProtection>(0);
                }
                if (!attr.readable && mode == BaseMMU::Read) {
                    DPRINTF(TLB, "Tried to read from unreadble segment.\n");
                    return std::make_shared<GeneralProtection>(0);
                }
                expandDown = attr.expandDown;

            }
            Addr base = tc->readMiscRegNoEffect(misc_reg::segBase(seg));
            Addr limit = tc->readMiscRegNoEffect(misc_reg::segLimit(seg));
            Addr offset;
            if (mode == BaseMMU::Execute)
                offset = vaddr - base;
            else
                offset = (vaddr - base) & addrMask;
            Addr endOffset = offset + req->getSize() - 1;
            if (expandDown) {
                DPRINTF(TLB, "Checking an expand down segment.\n");
                warn_once("Expand down segments are untested.\n");
                if (offset <= limit || endOffset <= limit)
                    return std::make_shared<GeneralProtection>(0);
            } else {
                if (offset > limit || endOffset > limit) {
                    DPRINTF(TLB, "Segment limit check failed, "
                            "offset = %#x limit = %#x.\n", offset, limit);
                    return std::make_shared<GeneralProtection>(0);
                }
            }
        }
        if (m5Reg.submode != SixtyFourBitMode && addrSize != 64)
            vaddr &= mask(32);
        // SPR reports #AC for unaligned user data accesses even when either
        // page is inaccessible. The flag describes the unsplit operand, so
        // neither fragment can write before the exception is delivered.
        if ((flags & MisalignedOperand) && m5Reg.cpl == 3) {
            const CR0 cr0 = tc->readMiscRegNoEffect(misc_reg::Cr0);
            const RFLAGS rflags = tc->readMiscRegNoEffect(misc_reg::Rflags);
            if (cr0.am && rflags.ac)
                return std::make_shared<AlignmentCheck>();
        }
        // If paging is enabled, do the translation.
        if (m5Reg.paging) {
            DPRINTF(TLB, "Paging enabled.\n");
            // The vaddr already has the segment base applied.

            //Appending the pcid (last 12 bits of CR3) to the
            //page aligned vaddr if pcide is set
            CR4 cr4 = tc->readMiscRegNoEffect(misc_reg::Cr4);
            Addr pageAlignedVaddr = vaddr & (~mask(X86ISA::PageShift));
            CR3 cr3 = tc->readMiscRegNoEffect(misc_reg::Cr3);
            uint64_t pcid;

            if (cr4.pcide)
                pcid = cr3.pcid;
            else
                pcid = 0x000;

            pageAlignedVaddr = concAddrPcid(pageAlignedVaddr, pcid);
            TlbEntry *entry = nullptr;
            auto fault = resolveLookup(req, tc, translation, mode,
                pageAlignedVaddr, pcid, timing, nextLevelLookupCompleted,
                entry, delayedResponse);
            if (delayedResponse || fault)
                return fault;
            if (!entry) {
                Process *p = tc->getProcessPtr();
                const EmulationPageTable::Entry *pte =
                    p->pTable->lookup(vaddr);
                if (!pte) {
                    return std::make_shared<PageFault>(
                        vaddr, true, fault_mode, true, false);
                } else {
                    Addr alignedVaddr = p->pTable->pageAlign(vaddr);
                    DPRINTF(TLB, "Mapping %#x to %#x\n", alignedVaddr,
                            pte->paddr);
                    entry = insert(alignedVaddr, TlbEntry(
                            p->pTable->pid(), alignedVaddr, pte->paddr,
                            pte->flags & EmulationPageTable::Uncacheable,
                            pte->flags & EmulationPageTable::ReadOnly),
                            pcid, true, mode);
                }
                DPRINTF(TLB, "Miss was serviced.\n");
            }

            DPRINTF(TLB, "Entry found with paddr %#x, "
                    "doing protection checks.\n", entry->paddr);
            // Do paging protection checks.
            bool inUser = m5Reg.cpl == 3 && !(flags & CPL0FlagBit);
            CR0 cr0 = tc->readMiscRegNoEffect(misc_reg::Cr0);
            Efer efer = tc->readMiscRegNoEffect(misc_reg::Efer);
            bool badWrite = (!entry->writable && (inUser || cr0.wp));
            // SDM Vol. 3A, 5.6. Check AC on every access, including
            // hits and delayed responses. Implicit system accesses
            // (e.g. descriptor reads) never get the explicit AC override.
            const bool smapFault = cr4.smap && !inUser && entry->user &&
                mode != BaseMMU::Execute && ((flags & CPL0FlagBit) ||
                    !(tc->readMiscRegNoEffect(misc_reg::Rflags) & ACBit));
            if (smapFault || (inUser && !entry->user) ||
                (fault_mode == BaseMMU::Write && badWrite) ||
                (nextLevel() && mode == BaseMMU::Execute &&
                 efer.nxe && entry->noExec)) {
                // The page must have been present to get into the TLB in
                // the first place. We'll assume the reserved bits are
                // fine even though we're not checking them.
                return std::make_shared<PageFault>(vaddr, true, fault_mode,
                                                   inUser, false);
            }

            Addr paddr = entry->paddr | (vaddr & mask(entry->logBytes));
            if (FullSystem && timing && sprData() && mode == BaseMMU::Write &&
                entry->writable && !entry->dirty && req->hasInstSeqNum() &&
                !req->isCacheMaintenance() && !req->isPrefetch()) {
                return std::make_shared<DirtyPageReplay>(
                    walker, vaddr, paddr, pcid, inUser);
            }
            DPRINTF(TLB, "Translated %#x -> %#x.\n", vaddr, paddr);
            req->setPaddr(paddr);
            if (FullSystem) {
                functionalMapping = entry->functionalTranslation;
                // A restored entry still proves leaf geometry, but no path.
                completeFunctionalTranslationLeaf(functionalMapping,
                    vaddr & ~mask(entry->logBytes), entry->paddr,
                    entry->logBytes, entry->global);
                Efer efer = tc->readMiscRegNoEffect(misc_reg::Efer);
                functionalMapping.address_space_id = efer.lma ?
                    Addr(cr3.longPdtb) << 12 : (cr4.pae ?
                    Addr(cr3.paePdtb) << 5 : Addr(cr3.pdtb) << 12);
                functionalMapping.pcid = pcid;
                functionalLeaf = true;
            }
            if (entry->uncacheable)
                req->setFlags(Request::UNCACHEABLE | Request::STRICT_ORDER);
            if (FullSystem)
                write_back = usesWriteBack(tc, *entry);
            if ((req->getFlags() & Request::REP_BULK) &&
                !(FullSystem ? write_back : usesWriteBack(tc, *entry)))
                return std::make_shared<RepRestart>();
        } else {
            //Use the address which already has segmentation applied.
            DPRINTF(TLB, "Paging disabled.\n");
            DPRINTF(TLB, "Translated %#x -> %#x.\n", vaddr, vaddr);
            req->setPaddr(vaddr);
        }
    } else {
        // Real mode
        DPRINTF(TLB, "In real mode.\n");
        DPRINTF(TLB, "Translated %#x -> %#x.\n", vaddr, vaddr);
        req->setPaddr(vaddr);
    }

    if (functionalLeaf) {
        auto extension = std::make_shared<FunctionalTranslationExtension>();
        extension->fragment.virtual_address = req->getVaddr();
        extension->fragment.physical_address = req->getPaddr();
        extension->fragment.size = req->getSize();
        extension->fragment.mapping = functionalMapping;
        req->setExtension(extension);
    }
    Fault finalFault = finalizePhysical(req, tc, mode);
    if (finalFault == NoFault && (req->getFlags() & Request::REP_BULK)) {
        const Addr paddr = req->getPaddr();
        if (req->isUncacheable() || req->isStrictlyOrdered() ||
            req->isLocalAccess() || !tc->getSystemPtr()->isMemAddr(paddr) ||
            !tc->getSystemPtr()->isMemAddr(paddr + req->getSize() - 1))
            finalFault = std::make_shared<RepRestart>();
    }
    if (finalFault != NoFault)
        req->removeExtension<FunctionalTranslationExtension>();
    else if (auto facts = req->getExtension<FunctionalTranslationExtension>()) {
        const Addr paddr = req->getPaddr();
        facts->ordinaryWriteBack = write_back && req->getSize() &&
            !req->isUncacheable() && !req->isStrictlyOrdered() &&
            !req->isLocalAccess() && tc->getSystemPtr()->isMemAddr(paddr) &&
            tc->getSystemPtr()->isMemAddr(paddr + req->getSize() - 1);
        // A bulk MOVS source still presents translated read fragments.
        // Observe their actual lines, never the destination or future RCX.
        if (adjacentPage.enabled() && timing && mode == BaseMMU::Read &&
            facts->ordinaryWriteBack && functionalMapping.page_bits == 12 &&
            m5Reg.cpl == 3 && m5Reg.submode == SixtyFourBitMode &&
            !req->isPrefetch() && !req->isCacheMaintenance() &&
            !req->isPTWalk()) {
            const auto pcid = functionalMapping.pcid;
            const auto cycle = uint64_t(tc->getCpuPtr()->curCycle());
            const auto copy = req->getExtension<RepCopyAccess>();
            auto target = adjacentTarget(tc, vaddr, pcid, cycle, copy.get());
            if (target && target->resident)
                scheduleAdjacentHit(tc, req, *target, pcid);
            else if (target)
                walker->probePage(tc, target->page);
        }
    }
    return finalFault;
}

Fault
TLB::translateAtomic(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Mode mode)
{
    bool delayedResponse;
    // CLFLUSHOPT/WB/FLUSH should be treated as read for protection checks
    if (req->isCacheClean())
        mode = BaseMMU::Read;
    return TLB::translate(req, tc, NULL, mode, delayedResponse, false);
}

Fault
TLB::translateFunctional(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Mode mode)
{
    // CLFLUSHOPT/WB/FLUSH should be treated as read for protection checks
    if (req->isCacheClean())
        mode = BaseMMU::Read;
    unsigned logBytes;
    const Addr vaddr = req->getVaddr();
    Addr addr = vaddr;
    Addr paddr = 0;
    if (FullSystem) {
        Fault fault = walker->startFunctional(tc, addr, logBytes, mode);
        if (fault != NoFault)
            return fault;
        paddr = insertBits(addr, logBytes - 1, 0, vaddr);
    } else {
        Process *process = tc->getProcessPtr();
        const auto *pte = process->pTable->lookup(vaddr);

        if (!pte && mode != BaseMMU::Execute) {
            // Check if we just need to grow the stack.
            if (process->fixupFault(vaddr)) {
                // If we did, lookup the entry for the new page.
                pte = process->pTable->lookup(vaddr);
            }
        }

        if (!pte)
            return std::make_shared<PageFault>(vaddr, true, mode, true, false);

        paddr = pte->paddr | process->pTable->pageOffset(vaddr);
    }
    DPRINTF(TLB, "Translated (functional) %#x -> %#x.\n", vaddr, paddr);
    req->setPaddr(paddr);
    return NoFault;
}

void
TLB::translateTiming(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, BaseMMU::Mode mode)
{
    if (!sprData() || mode != BaseMMU::Write ||
        req->isCacheClean() || req->isPrefetch()) {
        issueTiming(req, tc, translation, mode);
        return;
    }
    if (pendingStores.empty() && nextStoreIssue <= curTick()) {
        issueStore(req, tc, translation);
        return;
    }
    // Sample CR3, replacement state and TLB generations at admission.
    auto *cpu = tc->getCpuPtr();
    if (pendingStores.empty() && !storeIssueEvent.scheduled())
        cpu->schedule(storeIssueEvent, cpu->nextCycle());
    auto position = std::find_if(pendingStores.begin(), pendingStores.end(),
        [&](const auto &other) { return olderRequest(req, other.req); });
    pendingStores.insert(position, {req, tc, translation, curTick()});
    ++dtlbStoreMissStats->queuedLookups;
    translation->markDelayed();
}

void
TLB::issueStore(const RequestPtr &req, ThreadContext *tc,
                BaseMMU::Translation *translation)
{
    if (lastStoreIssue == curTick())
        nextStoreIssue = tc->getCpuPtr()->nextCycle();
    lastStoreIssue = curTick();
    issueTiming(req, tc, translation, BaseMMU::Write);
}

void
TLB::serviceStoreLookups()
{
    // After this edge's STLB returns and before the next O3 issue group.
    // Two write addresses can proceed, but a 4 KiB STLB hit ends the group.
    if (pendingStores.empty())
        return;
    auto *cpu = pendingStores.front().tc->getCpuPtr();
    while (!pendingStores.empty()) {
        const bool cancel = pendingStores.front().translation->squashed();
        if (!cancel && nextStoreIssue > curTick()) {
            if (!storeIssueEvent.scheduled())
                cpu->schedule(storeIssueEvent, cpu->nextCycle());
            break;
        }
        auto item = std::move(pendingStores.front());
        pendingStores.pop_front();
        if (cancel) {
            ++dtlbStoreMissStats->cancelledLookups;
            auto fault = std::make_shared<UnimpFault>("Squashed Inst");
            item.translation->finish(fault, item.req, item.tc, BaseMMU::Write);
        } else {
            dtlbStoreMissStats->lookupWaitCycles +=
                cpu->ticksToCycles(curTick() - item.since);
            issueStore(item.req, item.tc, item.translation);
        }
    }
}

void
TLB::issueTiming(const RequestPtr &req, ThreadContext *tc,
    BaseMMU::Translation *translation, BaseMMU::Mode mode, bool returned)
{
    bool delayedResponse;
    assert(translation);
    // CLFLUSHOPT/WB/FLUSH should be treated as read for protection checks
    BaseMMU::Mode orig_mode = mode;
    if (req->isCacheClean())
        mode = BaseMMU::Read;
    Fault fault =
        TLB::translate(req, tc, translation, mode, delayedResponse, true,
                       returned);
    if (!delayedResponse) {
        if (mode == BaseMMU::Read &&
            (fault != NoFault || !req->hasPaddr() || req->isUncacheable() ||
             req->isStrictlyOrdered() || req->isLocalAccess())) {
            if (auto lookup = req->getExtension<L1IndexPreparation>();
                lookup && lookup->retainedAcrossStlbHit) {
                lookup->invalidate();
            }
        }
        translation->finish(fault, req, tc, orig_mode);
    } else {
        translation->markDelayed();
    }
}

Walker *
TLB::getWalker()
{
    return walker;
}

TLB::TlbStats::TlbStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(rdAccesses, statistics::units::Count::get(),
               "TLB accesses on read requests"),
      ADD_STAT(wrAccesses, statistics::units::Count::get(),
               "TLB accesses on write requests"),
      ADD_STAT(exAccesses, statistics::units::Count::get(),
               "TLB accesses on execute (instr) requests"),
      ADD_STAT(rdMisses, statistics::units::Count::get(),
               "TLB misses on read requests"),
      ADD_STAT(wrMisses, statistics::units::Count::get(),
               "TLB misses on write requests"),
      ADD_STAT(exMisses, statistics::units::Count::get(),
               "TLB misses on execute (instr) requests"),
      ADD_STAT(stlbResponses, statistics::units::Count::get(),
               "Delayed instruction STLB responses delivered to the first-level TLB"),
      ADD_STAT(stlbSquashes, statistics::units::Count::get(),
               "Delayed instruction STLB responses cancelled after squash"),
      ADD_STAT(stlbRestarts, statistics::units::Count::get(),
               "Delayed instruction STLB responses restarted after invalidation or context change")
{
}

void
TLB::serialize(CheckpointOut &cp) const
{
    // Only store the entries in use.
    uint32_t _size = sharedDomains ?
        std::count_if(tlb.begin(), tlb.end(),
            [](const auto &e) { return e.trieHandle != nullptr; }) :
        size - freeList.size();
    SERIALIZE_SCALAR(_size);
    SERIALIZE_SCALAR(lruSeq);
    if (sprItlb)
        SERIALIZE_SCALAR(itlbProtectedSince);

    uint32_t _count = 0;
    // Parent parameters must precede nested entry sections: popping the
    // section scope does not emit a new parent header in the checkpoint file.
    if (splitL1 || sharedDomains)
        for (uint32_t x = 0; x < size; x++)
            if (tlb[x].trieHandle != NULL)
                paramOut(cp, csprintf("slot%d", _count++), x);
    if (sharedDomains)
        arrayParamOut(cp, "sharedTreeState", sharedTreeState);
    if (splitL1)
        for (unsigned i = 0; i < largePageTree.size(); ++i)
            paramOut(cp, csprintf("largePageTree%d", i), largePageTree[i]);
    if (sprData()) {
        paramOut(cp, "storeTreeState", storeTreeState);
        if (store4kForwardCycles)
            arrayParamOut(cp, "storeReady", storeReady);
        paramOut(cp, "dtlb4kPairVersion", 1);
        for (unsigned i = 0; i < smallPageNextPair.size(); ++i)
            paramOut(cp, csprintf("smallPageNextPair%d", i),
                     smallPageNextPair[i]);
    }
    _count = 0;
    for (uint32_t x = 0; x < size; x++)
        if (tlb[x].trieHandle != NULL)
            tlb[x].serializeSection(cp, csprintf("Entry%d", _count++));
}

void
TLB::unserialize(CheckpointIn &cp)
{
    functional_mmu::lifecycle(this);
    // Do not allow to restore with a smaller tlb.
    uint32_t _size;
    UNSERIALIZE_SCALAR(_size);
    if (_size > size) {
        fatal("TLB size less than the one in checkpoint!");
    }

    UNSERIALIZE_SCALAR(lruSeq);
    if (sprItlb) {
        const bool saved = optParamIn(cp, "itlbProtectedSince",
                                      itlbProtectedSince);
        fatal_if((_size && !saved) || itlbProtectedSince > lruSeq,
                 "Instruction TLB replacement differs from checkpoint");
    }
    if (sharedDomains) {
        const bool saved = cp.entryExists(Serializable::currentSection(),
                                          "sharedTreeState");
        fatal_if(_size && !saved,
                 "Shared TLB replacement policy differs from checkpoint");
        if (saved) {
            arrayParamIn(cp, "sharedTreeState", sharedTreeState.data(),
                         sharedTreeState.size());
            for (const auto state : sharedTreeState)
                fatal_if(state >= SprTlbTree::States,
                         "Invalid shared TLB replacement state");
        }
    }
    if (splitL1 && type() == TypeTLB::data) {
        // A KVM HANDOFF has an empty, unused O3 TLB. A populated TLB
        // must restore the policy that assigned its physical slots.
        unsigned state = 0;
        const bool saved = optParamIn(cp, "storeTreeState", state);
        fatal_if(_size && !saved,
                 "Store TLB replacement policy differs from checkpoint");
        fatal_if(state >= SprTlbTree::States,
                 "Invalid store TLB replacement state");
        storeTreeState = state;
        if (store4kForwardCycles && _size) {
            arrayParamIn(cp, "storeReady", storeReady.data(),
                         storeReady.size());
        }
    }
    for (uint32_t x = 0; x < _size; x++) {
        TlbEntry restored;
        restored.unserializeSection(cp, csprintf("Entry%d", x));
        unsigned slot = 0;
        if (splitL1 || sharedDomains)
            paramIn(cp, csprintf("slot%d", x), slot);
        if (sprItlb && restored.logBytes == 12) {
            const auto first = SprItlbSet::first(restored.vaddr);
            fatal_if(slot < first || slot >= first + SprItlbSet::Ways ||
                     tlb[slot].trieHandle,
                     "Invalid 4 KiB instruction TLB checkpoint slot");
        }
        fatal_if(splitL1 && slot >= baseSize + 40 &&
                 usesStoreTree(restored.logBytes) &&
                 slot >= baseSize + 40 + SprTlbTree::Ways,
                 "Invalid store tree checkpoint slot");
        if (sharedDomains) {
            const auto group = sharedSet(restored.vaddr, restored.logBytes);
            const auto way = slot % SharedWays;
            fatal_if(slot >= size || tlb[slot].trieHandle ||
                     slot / SharedWays != group % sharedTreeState.size() ||
                     (restored.logBytes == 12 ? way >= SprTlbTree::Ways :
                      way / (SharedWays / 2) != group / sharedTreeState.size()),
                     "Invalid shared TLB checkpoint slot");
        }
        TlbEntry *newEntry = (splitL1 || sharedDomains) ?
            &tlb.at(slot) : freeList.front();
        if (!sharedDomains)
            freeList.remove(newEntry);
        *newEntry = restored;
        TlbEntryTrie &index = splitL1 && type() == TypeTLB::data &&
            slot >= baseSize + 40 ? storeTrie : trie;
        const Addr key = newEntry->global && FullSystem ?
            (newEntry->vaddr & mask(48)) | (Addr(1) << 60) :
            concAddrPcid(newEntry->vaddr, newEntry->pcid);
        newEntry->trieHandle = index.insert(key, FullSystem ?
            TlbEntryTrie::MaxBits - newEntry->logBytes :
            TlbEntryTrie::MaxBits, newEntry);
    }
    if (splitL1)
        for (unsigned i = 0; i < largePageTree.size(); ++i)
            paramIn(cp, csprintf("largePageTree%d", i), largePageTree[i]);
    if (sprData()) {
        unsigned version = 0;
        fatal_if(!optParamIn(cp, "dtlb4kPairVersion", version) || version != 1,
                 "DTLB pair replacement requires a checkpoint made with this policy");
        for (unsigned i = 0; i < smallPageNextPair.size(); ++i) {
            paramIn(cp, csprintf("smallPageNextPair%d", i), smallPageNextPair[i]);
            fatal_if(smallPageNextPair[i] >= 3,
                     "Invalid DTLB pair replacement checkpoint state");
        }
    }
}

Port *
TLB::getTableWalkerPort()
{
    return &walker->getPort("port");
}

} // namespace X86ISA
} // namespace gem5
