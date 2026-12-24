/*
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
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

#include "cpu/o3/mem_dep_unit.hh"

#include "base/cprintf.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/inst_queue.hh"
#include "debug/MemDepUnit.hh"
#include "params/BaseO3CPU.hh"

namespace gem5
{

namespace o3
{

MemDepUnit::MemDepUnit() : iqPtr(nullptr), stats(nullptr) {}

MemDepUnit::MemDepEntry::MemDepEntry(const DynInstPtr &operation)
    : inst(operation)
{
}

void
MemDepUnit::init(const BaseO3CPUParams &params, ThreadID tid, CPU *cpu)
{
    _name = csprintf("%s.memDep%d", params.name, tid);
    lockedPrepareBarrierLimit = params.checker ? 0 :
        params.lsq->params().lockedPrepareBarrierLimit;
    lockedReadBarrierLimit = params.checker ? 0 :
        params.lsq->params().lockedReadBarrierLimit;
    lockedStoreBarrierLimit = params.checker ? 0 :
        params.lsq->params().lockedStoreBarrierLimit;

    DPRINTF(MemDepUnit, "Creating MemDepUnit %i object.\n",tid);

    std::string stats_group_name = csprintf("MemDepUnit__%i", tid);
    cpu->addStatGroup(stats_group_name.c_str(), &stats);
}

MemDepUnit::MemDepUnitStats::MemDepUnitStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(insertedLoads, statistics::units::Count::get(),
               "Number of loads inserted to the mem dependence unit."),
      ADD_STAT(insertedStores, statistics::units::Count::get(),
               "Number of stores inserted to the mem dependence unit."),
      ADD_STAT(conflictingLoads, statistics::units::Count::get(),
               "Number of conflicting loads."),
      ADD_STAT(conflictingStores, statistics::units::Count::get(),
               "Number of conflicting stores."),
      ADD_STAT(addressWaits, statistics::units::Count::get(),
               "Loads waiting for older store address resolution"),
      ADD_STAT(earlyStoreAddresses, statistics::units::Count::get(),
               "Store address completions with a pending locked barrier")
{
}

bool
MemDepUnit::isDrained() const
{
    return entries.empty() && instsToReplay.empty() &&
        loadBarrierSNs.empty() && storeBarrierSNs.empty();
}

void
MemDepUnit::drainSanityCheck() const
{
    assert(isDrained());
}


void
MemDepUnit::takeOverFrom()
{
    // Be sure to reset all state.
    loadBarrierSNs.clear();
    storeBarrierSNs.clear();
}

void
MemDepUnit::setIQ(InstructionQueue *iq_ptr)
{
    iqPtr = iq_ptr;
}

void
MemDepUnit::insertBarrierSN(const DynInstPtr &barr_inst)
{
    InstSeqNum barr_sn = barr_inst->seqNum;

    if (barr_inst->isReadBarrier() || barr_inst->isHtmCmd())
        loadBarrierSNs.insert(barr_sn);
    if (barr_inst->isWriteBarrier() || barr_inst->isHtmCmd())
        storeBarrierSNs.insert(barr_sn);

    if (debug::MemDepUnit) {
        const char *barrier_type = nullptr;
        if (barr_inst->isReadBarrier() && barr_inst->isWriteBarrier())
            barrier_type = "memory";
        else if (barr_inst->isReadBarrier())
            barrier_type = "read";
        else if (barr_inst->isWriteBarrier())
            barrier_type = "write";

        if (barrier_type) {
            DPRINTF(MemDepUnit, "Inserted a %s barrier %s SN:%lli\n",
                    barrier_type, barr_inst->pcState(), barr_sn);
        }

        if (loadBarrierSNs.size() || storeBarrierSNs.size()) {
            DPRINTF(MemDepUnit, "Outstanding load barriers = %d; "
                                "store barriers = %d\n",
                    loadBarrierSNs.size(), storeBarrierSNs.size());
        }
    }
}

bool
MemDepUnit::canProbeLockedAddress(const DynInstPtr &inst) const
{
    return lockedPrepareBarrierLimit && inst->isLoad() &&
        inst->isNonSpeculative() && !inst->isAtomic() &&
        !inst->inHtmTransactionalState() && inst->macroop &&
        inst->macroop->isArchitecturalLockedMemory();
}

bool
MemDepUnit::canStartAddress(const MemDepEntry &entry) const
{
    return entry.remaining == entry.lockedBarriers &&
           entry.lockedBarriers <= entry.lockedLimit;
}

void
MemDepUnit::subscribe(MemDepEntry &entry, InstSeqNum producer)
{
    auto barrier = entries.find(producer);
    assert(barrier != entries.end() && producer < entry.inst->seqNum);
    barrier->second.dependents.push_back(entry.inst->seqNum);
    ++entry.remaining;
    if (entry.lockedLimit &&
        barrier->second.inst->isInternalLockedBarrier())
        ++entry.lockedBarriers;
}

void
MemDepUnit::insert(const DynInstPtr &inst)
{
    const bool ordinary = (inst->isLoad() || inst->isStore()) &&
        !inst->isAtomic() && !inst->isReadBarrier() &&
        !inst->isWriteBarrier() && !inst->isHtmCmd() &&
        !inst->inHtmTransactionalState() &&
        (!inst->isLoad() || !hasLoadBarrier()) &&
        (!inst->isStore() || !hasStoreBarrier());
    if (ordinary) {
        inst->bypassedMemDep = true;
        if (inst->readyToIssue())
            iqPtr->addReadyMemInst(inst);
    } else {
        auto [where, added] = entries.try_emplace(inst->seqNum, inst);
        panic_if(!added, "Duplicate memory dependency for [sn:%llu]",
                 inst->seqNum);
        auto &entry = where->second;
        // Only ordinary loads can ask for an early read. Explicit
        // fences are counted in remaining but never in lockedBarriers.
        inst->lockedReadProbe = lockedReadBarrierLimit && hasLoadBarrier() &&
            inst->isLoad() && !inst->isStore() && !inst->isAtomic() &&
            !inst->isNonSpeculative() && !inst->isDataPrefetch() &&
            !inst->isInstPrefetch() && !inst->isHtmCmd() &&
            !inst->isReadBarrier() && !inst->isWriteBarrier() &&
            !inst->inHtmTransactionalState() &&
            !(inst->macroop && inst->macroop->isArchitecturalLockedMemory());
        // Only the separated ordinary address member writes its range
        // to the SQ. Ownership scans still stop at a locked entry and
        // stores still need retirement permission to publish their data.
        if (inst->lockedAddressProbe) {
            entry.lockedLimit = lockedPrepareBarrierLimit;
        } else if (inst->lockedReadProbe) {
            entry.lockedLimit = lockedReadBarrierLimit;
        } else if (lockedStoreBarrierLimit && inst->isStoreAddress() &&
                   !inst->isNonSpeculative() && !inst->isAtomic() &&
                   !inst->isStoreConditional() &&
                   !inst->isReadBarrier() && !inst->isWriteBarrier() &&
                   !inst->inHtmTransactionalState() &&
                   !(inst->macroop &&
                     inst->macroop->isArchitecturalLockedMemory())) {
            entry.lockedLimit = lockedStoreBarrierLimit;
        }
        // A full fence is in both sets. An atomic awaits it only once.
        const bool reads = inst->isLoad() || inst->isAtomic();
        if (reads) {
            for (auto producer : loadBarrierSNs)
                subscribe(entry, producer);
        }
        if (inst->isStore() || inst->isAtomic()) {
            for (auto producer : storeBarrierSNs)
                if (!reads || !loadBarrierSNs.count(producer))
                    subscribe(entry, producer);
        }
        insertBarrierSN(inst);

        // Register readiness and permission to start the address are
        // independent. Only an internal locked barrier allows early work.
        if (inst->readyToIssue())
            entry.readiness.arrive(Registers{});
        if (canStartAddress(entry)) {
            entry.readiness.arrive(Ordering{});
            if (entry.readiness.ready())
                iqPtr->addReadyMemInst(inst);
        } else {
            inst->clearCanIssue();
            if (inst->isLoad())
                ++stats.conflictingLoads;
            else
                ++stats.conflictingStores;
        }
    }

    if (inst->isStore() || inst->isAtomic()) {
        DPRINTF(MemDepUnit, "Inserting store/atomic PC %s [sn:%lli].\n",
                inst->pcState(), inst->seqNum);

        ++stats.insertedStores;
    } else if (inst->isLoad()) {
        ++stats.insertedLoads;
    } else {
        panic("Unknown type! (most likely a barrier).");
    }
}

void
MemDepUnit::insertNonSpec(const DynInstPtr &inst)
{
    insertBarrier(inst);

    if (inst->isStore() || inst->isAtomic()) {
        DPRINTF(MemDepUnit, "Inserting store/atomic PC %s [sn:%lli].\n",
                inst->pcState(), inst->seqNum);

        ++stats.insertedStores;
    } else if (inst->isLoad()) {
        ++stats.insertedLoads;
    } else {
        panic("Unknown type! (most likely a barrier).");
    }
}

void
MemDepUnit::insertBarrier(const DynInstPtr &barr_inst)
{
    // The IQ can route a non-speculative memory barrier through both
    // insertBarrier and insertNonSpec. It is a single producer in either case.
    const auto [where, inserted] = entries.try_emplace(barr_inst->seqNum,
                                                        barr_inst);
    panic_if(where->second.inst != barr_inst,
             "Barrier identity mismatch [sn:%llu]", barr_inst->seqNum);
    if (inserted)
        insertBarrierSN(barr_inst);
}

void
MemDepUnit::regsReady(const DynInstPtr &inst)
{
    if (inst->bypassedMemDep ||
        entries.at(inst->seqNum).readiness.arrive(Registers{}))
        iqPtr->addReadyMemInst(inst);
}

void
MemDepUnit::nonSpecInstReady(const DynInstPtr &inst)
{
    // Commit is the grant for a non-speculative access.
    assert(entries.at(inst->seqNum).inst == inst);
    iqPtr->addReadyMemInst(inst);
}

void
MemDepUnit::reschedule(const DynInstPtr &inst)
{
    panic_if(!instsToReplay.emplace(inst->seqNum, inst).second,
             "Duplicate replay wait for [sn:%llu]", inst->seqNum);
}

bool
MemDepUnit::replayOne(const DynInstPtr &inst)
{
    auto found = instsToReplay.find(inst->seqNum);
    if (found == instsToReplay.end() || found->second != inst)
        return false;

    // Erase before publishing. The IQ may have to wait independently for
    // a scheduler allocation and the next eligible address-port grant.
    instsToReplay.erase(found);
    iqPtr->addReadyMemInst(inst);
    return true;
}

void
MemDepUnit::completeInst(const DynInstPtr &inst)
{
    if (inst->bypassedMemDep)
        return;

    auto producer = entries.find(inst->seqNum);
    panic_if(producer == entries.end() || producer->second.inst != inst,
             "Missing memory producer [sn:%llu]", inst->seqNum);
    if (producer->second.remaining && inst->isStoreAddress()) {
        assert(canStartAddress(producer->second));
        ++stats.earlyStoreAddresses;
    }
    for (const auto sequence : producer->second.dependents) {
        auto target = entries.find(sequence);
        if (target == entries.end())
            continue; // Squashed while the barrier was outstanding.
        auto &entry = target->second;
        assert(entry.remaining);
        const bool could_start = canStartAddress(entry);
        --entry.remaining;
        if (entry.lockedBarriers && inst->isInternalLockedBarrier())
            --entry.lockedBarriers;
        if (entry.inst->lockedReadProbe && !entry.remaining) {
            entry.inst->lockedReadProbe = false;
            // Only a completed probe registered a replay. A load still
            // waiting for its operands, AGU or translation now continues
            // through the normal path without a second scheduler grant.
            if (could_start)
                replayOne(entry.inst);
        }
        if (!could_start && canStartAddress(entry) &&
            entry.readiness.arrive(Ordering{}))
            iqPtr->addReadyMemInst(entry.inst);
    }

    if (inst->isWriteBarrier() || inst->isHtmCmd())
        storeBarrierSNs.erase(inst->seqNum);
    if (inst->isReadBarrier() || inst->isHtmCmd())
        loadBarrierSNs.erase(inst->seqNum);
    entries.erase(producer);
}

void
MemDepUnit::squash(const InstSeqNum &squashed_num, ThreadID tid)
{
    instsToReplay.erase(instsToReplay.upper_bound(squashed_num),
                        instsToReplay.end());
    auto first = entries.upper_bound(squashed_num);
    for (auto it = first; it != entries.end(); ++it) {
        assert(it->second.inst->threadNumber == tid);
        loadBarrierSNs.erase(it->first);
        storeBarrierSNs.erase(it->first);
    }
    entries.erase(first, entries.end());
}

void
MemDepUnit::noteAddressWait()
{
    ++stats.addressWaits;
}

void
MemDepUnit::dumpLists()
{
    cprintf("Memory dependencies: %u, waiting for replay: %u\n",
            entries.size(), instsToReplay.size());
    for (const auto &[sequence, entry] : entries) {
        cprintf("[tid:%u] [sn:%llu] PC:%s registers:%d barriers:%u "
                "subscribers:%u\n", entry.inst->threadNumber, sequence,
                entry.inst->pcState(), entry.readiness.has<Registers>(),
                entry.remaining, entry.dependents.size());
    }
}

} // namespace o3
} // namespace gem5
