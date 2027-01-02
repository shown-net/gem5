/*
 * Copyright (c) 2012 ARM Limited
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

#include "cpu/o3/rob.hh"

#include <algorithm>
#include <list>

#include "base/stats/group.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/limits.hh"
#include "debug/Fetch.hh"
#include "debug/ROB.hh"
#include "params/BaseO3CPU.hh"

namespace gem5
{

namespace o3
{

ROB::ROB(CPU *_cpu, const BaseO3CPUParams &params)
    : robDelay(params.rob->params().fromRename),
      dispatchDelay(params.iew->params().fromRename), cpu(_cpu),
      numEntries(params.rob->params().numEntries),
      squashWidth(params.squashWidth),
      numInstsInROB(0),
      numThreads(params.numThreads),
      stats(params.rob)
{
    fatal_if(!numEntries,
             "SPR requires positive ROB capacity");
    assert(!squashWidth.has_value() || (squashWidth > 0));
    stats.occupiedSlots.functor([this] {
        return numInstsInROB + reservedEntries;
    });
    resetState();
}

void
ROB::resetState()
{
    assert(reservations.empty());
    trackingEntries.clear();
    reservedEntries = 0;
    for (ThreadID tid = 0; tid  < MaxThreads; tid++) {
        reservedByThread[tid] = 0;
        threadEntries[tid] = 0;
        cleanupRemaining[tid] = 0;
        cleanupBudget[tid] = EdgeBudget{squashWidth.value_or(0)};
    }
    numInstsInROB = 0;

}

std::string
ROB::name() const
{
    return cpu->name() + ".rob";
}

void
ROB::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    DPRINTF(ROB, "Setting active threads list pointer.\n");
    activeThreads = at_ptr;
}

void
ROB::drainSanityCheck() const
{
    for (ThreadID tid = 0; tid  < numThreads; tid++) {
        assert(instList[tid].empty());
        assert(!cleanupRemaining[tid] && !reservedByThread[tid]);
    }
    assert(!reservedEntries && !numInstsInROB);
    assert(isEmpty());
    assert(trackingEntries.empty());
    assert(reservations.empty());
}

void
ROB::takeOverFrom()
{
    resetState();
}

int
ROB::countInsts()
{
    int total = 0;

    for (ThreadID tid = 0; tid < numThreads; tid++)
        total += countInsts(tid);

    return total;
}

size_t
ROB::countInsts(ThreadID tid)
{
    return instList[tid].size();
}

void
ROB::insertInst(const DynInstPtr &inst)
{
    assert(inst);

    stats.writes++;

    DPRINTF(ROB, "Adding inst PC %s to the ROB.\n", inst->pcState());

    assert(inst->robClaim.reserved());
    const ThreadID tid = inst->threadNumber;
    unsigned slots = inst->robClaim.slots();
    if (inst->stageDemand.robGroup) {
        auto &entry = trackingEntries.at(inst->robKey());
        assert(entry.reserved && entry.thread == tid);
        --entry.reserved;
        ++entry.resident;
        slots = 0;
        if (!entry.arrived) {
            entry.arrived = true;
            slots = entry.slots;
        }
    }
    inst->robClaim.arrive();
    assert(numInstsInROB + slots <= numEntries);
    assert(reservedEntries >= slots && reservedByThread[tid] >= slots);
    reservedEntries -= slots;
    reservedByThread[tid] -= slots;
    instList[tid].push_back(inst);

    numInstsInROB += slots;
    threadEntries[tid] += slots;

    assert(instList[tid].back() == inst);

    DPRINTF(ROB, "[tid:%i] Now has %d instructions.\n", tid,
            threadEntries[tid]);
}

void
ROB::retireHead(ThreadID tid)
{
    stats.writes++;

    assert(!instList[tid].empty());

    DynInstPtr head_inst = std::move(instList[tid].front());
    instList[tid].pop_front();

    assert(head_inst->readyToCommit());

    DPRINTF(ROB, "[tid:%i] Retiring head instruction, "
            "instruction PC %s, [sn:%llu]\n", tid, head_inst->pcState(),
            head_inst->seqNum);

    releaseTrackingEntry(head_inst);

    head_inst->robClaim.release();
    head_inst->setCommitted();
}

bool
ROB::isHeadReady(ThreadID tid)
{
    countHeadChecks(1);
    if (!instList[tid].empty()) {
        return instList[tid].front()->readyToCommit();
    }

    return false;
}

bool
ROB::canCommit()
{
    //@todo: set ActiveThreads through ROB or CPU
    for (ThreadID tid : *activeThreads) {
        if (isHeadReady(tid)) {
            return true;
        }
    }

    return false;
}

unsigned
ROB::numFreeEntries()
{
    return numEntries - numInstsInROB - reservedEntries;
}

unsigned
ROB::numFreeEntries(ThreadID tid)
{
    return std::min(numFreeEntries(),
        numEntries - threadEntries[tid] - reservedByThread[tid]);
}

bool
ROB::hasReservation(const DynInstPtr &inst) const
{
    return inst->robClaim.reserved();
}

bool
ROB::canReserve(const std::vector<DynInstPtr> &insts) const
{
    unsigned need = 0;
    assert(insts.size() <= MaxWidth);
    std::array<InstSeqNum, MaxWidth> seen;
    unsigned seen_count = 0;
    for (const auto &inst : insts) {
        if (inst->robClaim.held())
            continue;
        if (const auto key = inst->stageDemand.robGroup) {
            const auto end = seen.begin() + seen_count;
            if (trackingEntries.contains(key) ||
                std::find(seen.begin(), end, key) != end)
                continue;
            seen[seen_count++] = key;
        }
        need += inst->backendSlots();
    }
    return need <= numEntries - numInstsInROB - reservedEntries;
}

void
ROB::reserve(const DynInstPtr &inst)
{
    if (inst->robClaim.reserved())
        return;
    const auto tid = inst->threadNumber;
    unsigned slots = inst->backendSlots();
    if (inst->stageDemand.robGroup) {
        auto [owner, created] = trackingEntries.try_emplace(
            inst->robKey(), tid, slots);
        assert(owner->second.thread == tid);
        ++owner->second.reserved;
        if (!created)
            slots = 0;
    }
    panic_if(numFreeEntries(tid) < slots,
             "ROB reservation without tracking-entry credits");
    reservations.push_back({inst});
    inst->robClaim.reserve(slots);
    reservedEntries += slots;
    reservedByThread[tid] += slots;
}

void
ROB::releaseTrackingEntry(const DynInstPtr &inst)
{
    const auto tid = inst->threadNumber;
    unsigned slots = inst->robClaim.slots();
    bool arrived = inst->robClaim.resident();
    if (inst->stageDemand.robGroup) {
        auto owner = trackingEntries.find(inst->robKey());
        assert(owner != trackingEntries.end());
        auto &entry = owner->second;
        auto &members = arrived ? entry.resident : entry.reserved;
        panic_if(!members, "ROB member has no live tracking entry");
        --members;
        if (entry.reserved || entry.resident)
            return;
        // The last member can be withdrawn after a sibling has retired.
        // Release on the side holding the group, independent of this member.
        arrived = entry.arrived;
        slots = entry.slots;
        trackingEntries.erase(owner);
    }
    if (arrived) {
        assert(numInstsInROB >= slots && threadEntries[tid] >= slots);
        numInstsInROB -= slots;
        threadEntries[tid] -= slots;
    } else {
        assert(reservedEntries >= slots && reservedByThread[tid] >= slots);
        reservedEntries -= slots;
        reservedByThread[tid] -= slots;
    }
}

void
ROB::cancelReservation(const DynInstPtr &inst)
{
    // The same member may have reached the ROB but not Dispatch. A
    // resident IQ action remains the scheduler's responsibility.
    if (inst->iqClaim.reserved())
        inst->scheduler()->cancelReservation(inst);
    if (inst->robClaim.reserved()) {
        releaseTrackingEntry(inst);
        inst->robClaim.withdraw();
        ++stats.cancelledReservations;
    }
}

void
ROB::cancelReservations(ThreadID tid, InstSeqNum through)
{
    for (auto it = reservations.rbegin(); it != reservations.rend(); ++it) {
        auto &inst = it->member;
        if (inst->seqNum <= through)
            break;
        assert(inst->threadNumber == tid);
        inst->setSquashed();
        cancelReservation(inst);
    }
    // Unbound followers have no deadline. Bound cancellations remain
    // visible until both cursors have crossed them.
    while (reservations.size() > bound &&
           reservations.back().member->isSquashed())
        reservations.pop_back();
}

void
ROB::bind(const DynInstPtr &inst)
{
    assert(bound < reservations.size() && inst->robClaim.reserved());
    auto &entry = reservations[bound];
    if (entry.member != inst) {
        // A stack synchronization may precede an already reserved follower.
        auto first = reservations.begin() + bound;
        auto pos = std::find_if(first, reservations.end(),
            [&](const auto &slot) { return slot.member == inst; });
        panic_if(pos == reservations.end(), "Binding an unreserved member");
        std::rotate(first, pos, pos + 1);
    }
    entry.boundAt = cpu->curCycle();
    ++bound;
}

uint64_t
ROB::nextAllocation() const
{
    const auto due = [&](size_t cursor, Cycles delay) {
        return cursor == bound ? MaxTick :
            reservations[cursor].boundAt + uint64_t(delay);
    };
    return std::min(due(arrived, robDelay), due(dispatched, dispatchDelay));
}

void
ROB::releaseObserved()
{
    if (arrived && dispatched) {
        reservations.pop_front();
        --bound;
        --arrived;
        --dispatched;
    }
}

DynInstPtr
ROB::takeArrival()
{
    if (arrived == bound)
        return nullptr;
    const auto &entry = reservations[arrived];
    if (entry.boundAt + uint64_t(robDelay) > cpu->curCycle())
        return nullptr;
    auto member = entry.member;
    ++arrived;
    releaseObserved();
    return member;
}

const DynInstPtr &
ROB::dispatchHead() const
{
    if (dispatched == bound)
        return dummyInst;
    const auto &entry = reservations[dispatched];
    return entry.boundAt + uint64_t(dispatchDelay) <= cpu->curCycle() ?
        entry.member : dummyInst;
}

void
ROB::finishDispatch()
{
    assert(dispatched < bound);
    ++dispatched;
    releaseObserved();
}

void
ROB::doSquash(ThreadID tid)
{
    ++stats.writes;
    auto &remaining = cleanupRemaining[tid];
    const size_t work = squashWidth && !cpu->isThreadExiting(tid) ?
        cleanupBudget[tid].take(cpu->curCycle(), remaining) : remaining;
    remaining -= work;
    DPRINTF(ROB, "[tid:%i] Cleanup consumed %u members, %u remaining.\n",
            tid, work, remaining);
}

unsigned
ROB::squash(InstSeqNum through, ThreadID tid)
{
    unsigned groups = 0;
    InstSeqNum previous = 0;
    auto revoke = [&](const DynInst &inst) {
        // Reservation alone does not imply that this member was accepted.
        if (inst.ratAccepted())
            cpu->recoveryStats.revoked(tid, inst.allocationSlots());
        if (inst.allocationKey() != previous) {
            ++groups;
            previous = inst.allocationKey();
        }
    };

    // Members still in IDQ belong to the frontend. Only bound members
    // between the arrival cursor and the allocation tail are in transit
    // to the ROB. Arrived members may still be waiting for dispatch.
    for (auto i = bound; i > arrived; --i) {
        const auto &inst = reservations[i - 1].member;
        if (inst->seqNum <= through)
            break;
        if (inst->robClaim.reserved() && !inst->isSquashed())
            revoke(*inst);
        inst->setCanCommit();
    }
    cancelReservations(tid, through);

    // The cutoff is immediately visible to every old result. Count the
    // actual resident members while marking them, so later cleanup cycles
    // need no second walk. An older redirect may arrive during cleanup.
    // Retain unfinished work and charge each resident only once. Only
    // retiring or cancelling the final owner releases a tracking entry.
    auto &remaining = cleanupRemaining[tid];
    size_t revoked = 0;
    auto &residents = instList[tid];
    for (auto it = residents.rbegin(); it != residents.rend() &&
         (*it)->seqNum > through; ++it) {
        if ((*it)->isSquashedInROB())
            continue;
        revoke(**it);
        (*it)->setSquashedInROB();
        (*it)->setSquashed();
        (*it)->setCanCommit();
        ++revoked;
    }
    remaining += revoked;
    if (remaining)
        doSquash(tid);
    return groups;
}

const DynInstPtr&
ROB::readHeadInst(ThreadID tid)
{
    if (!instList[tid].empty()) {
        InstIt head_thread = instList[tid].begin();

        assert((*head_thread)->isInROB());

        return *head_thread;
    } else {
        return dummyInst;
    }
}

DynInstPtr
ROB::readTailInst(ThreadID tid)
{
    InstIt tail_thread = instList[tid].end();
    tail_thread--;

    return *tail_thread;
}

ROB::ROBStats::ROBStats(statistics::Group *parent)
  : statistics::Group(parent),
    ADD_STAT(reads, statistics::units::Count::get(),
        "The number of ROB reads"),
    ADD_STAT(writes, statistics::units::Count::get(),
        "The number of ROB writes"),
    ADD_STAT(cancelledReservations, statistics::units::Count::get(),
        "Member reservations cancelled before ROB insertion"),
    ADD_STAT(occupiedSlots, statistics::units::Count::get(),
        "Reserved plus resident tracking slots at the endpoint")
{
}

DynInstPtr
ROB::findAllocated(InstSeqNum sequence) const
{
    // Late targets normally refer to a recent allocation. No separate
    // index or owning list is needed for this sparse lookup.
    for (auto i = bound; i > arrived; --i) {
        const auto &inst = reservations[i - 1].member;
        if (inst->seqNum == sequence)
            return inst;
        if (inst->seqNum < sequence)
            return nullptr;
    }
    const auto &live = instList[0];
    for (auto it = live.rbegin(); it != live.rend(); ++it) {
        if ((*it)->seqNum == sequence)
            return *it;
        if ((*it)->seqNum < sequence)
            break;
    }
    return nullptr;
}

bool
ROB::markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
{
    bool matched = false;
    for (auto i = bound; i > arrived; --i) {
        const auto &inst = reservations[i - 1].member;
        if (inst->seqNum <= after)
            return matched;
        matched |= inst->markCodeWrite(tid, after, block);
    }
    const auto &live = instList[tid];
    for (auto it = live.rbegin(); it != live.rend() && (*it)->seqNum > after; ++it)
        matched |= (*it)->markCodeWrite(tid, after, block);
    return matched;
}

DynInstPtr
ROB::findInst(ThreadID tid, InstSeqNum squash_inst)
{
    for (InstIt it = instList[tid].begin(); it != instList[tid].end(); it++) {
        if ((*it)->seqNum == squash_inst) {
            return *it;
        }
    }
    return NULL;
}

bool
ROB::retirementGroupReady(const DynInstPtr &head_inst, bool &fault_ready) const
{
    const auto &insts = instList[head_inst->threadNumber];
    auto member = insts.begin();
    assert(member != insts.end() && *member == head_inst);

    bool group_ready = true;
    fault_ready = false;
    const bool stack_sync_gaps = cpu->instSeqStride() == 2;
    // ROB insertion preserves sequence order. Walk only this group's records;
    // absent odd sequences reserve space for optional StackSync instructions.
    for (InstSeqNum sn = head_inst->seqNum;
         sn <= head_inst->retirementEnd(); ++sn) {
        if (member == insts.end() || (*member)->seqNum != sn) {
            if (!stack_sync_gaps || !(sn & 1))
                group_ready = false;
            continue;
        }
        const bool ready = (*member)->readyToCommit();
        group_ready &= ready;
        fault_ready |= ready && (*member)->getFault() != NoFault;
        ++member;
    }
    return group_ready;
}

} // namespace o3
} // namespace gem5
