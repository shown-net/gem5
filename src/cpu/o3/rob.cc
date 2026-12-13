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
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/limits.hh"
#include "debug/Fetch.hh"
#include "debug/ROB.hh"
#include "enums/SMTQueuePolicy.hh"
#include "params/BaseO3CPU.hh"

namespace gem5
{

namespace o3
{

ROB::ROB(CPU *_cpu, const BaseO3CPUParams &params)
    : robPolicy(params.smtROBPolicy),
      cpu(_cpu),
      numEntries(params.numROBEntries),
      squashWidth(params.squashWidth),
      numInstsInROB(0),
      numThreads(params.numThreads),
      stats(_cpu)
{
    assert(!squashWidth.has_value() || (squashWidth > 0));
    stats.reservedSlotsLive.functor([this] { return reservedEntries; });
    stats.residentSlotsLive.functor([this] { return numInstsInROB; });
    stats.cleanupLive.functor([this] {
        size_t pending = 0;
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            pending += cleanupRemaining[tid];
        return pending;
    });
    //Figure out rob policy
    if (robPolicy == SMTQueuePolicy::Dynamic) {
        //Set Max Entries to Total ROB Capacity
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = numEntries;
        }

    } else if (robPolicy == SMTQueuePolicy::Partitioned) {
        DPRINTF(Fetch, "ROB sharing policy set to Partitioned\n");

        //@todo:make work if part_amt doesnt divide evenly.
        int part_amt = numEntries / numThreads;

        //Divide ROB up evenly
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = part_amt;
        }

    } else if (robPolicy == SMTQueuePolicy::Threshold) {
        DPRINTF(Fetch, "ROB sharing policy set to Threshold\n");

        int threshold =  params.smtROBThreshold;;

        //Divide up by threshold amount
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = threshold;
        }
    }

    for (ThreadID tid = numThreads; tid < MaxThreads; tid++) {
        maxEntries[tid] = 0;
    }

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

void
ROB::resetEntries()
{
    if (robPolicy != SMTQueuePolicy::Dynamic || numThreads > 1) {
        auto active_threads = activeThreads->size();

        for (ThreadID tid : *activeThreads) {
            if (robPolicy == SMTQueuePolicy::Partitioned) {
                maxEntries[tid] = numEntries / active_threads;
            } else if (robPolicy == SMTQueuePolicy::Threshold &&
                       active_threads == 1) {
                maxEntries[tid] = numEntries;
            }
        }
    }
}

int
ROB::entryAmount(ThreadID num_threads)
{
    if (robPolicy == SMTQueuePolicy::Partitioned) {
        return numEntries / num_threads;
    } else {
        return 0;
    }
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

    if (!inst->robClaim.reserved())
        reserve(inst);
    const ThreadID tid = inst->threadNumber;
    unsigned slots = inst->robClaim.slots();
    if (inst->stageDemand.robGroup) {
        auto &entry = trackingEntries.at(inst->robKey());
        assert(entry.reserved && entry.thread == tid);
        --entry.reserved;
        ++entry.resident;
        slots = 0;
        if (entry.firstArrival.waiting()) {
            entry.firstArrival.resumed();
            slots = entry.slots;
        }
    }
    reservations.arrive(inst->robClaim);
    assert(numInstsInROB + slots <= numEntries);
    assert(reservedEntries >= slots && reservedByThread[tid] >= slots);
    stats.slotsArrived += slots;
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

    const unsigned released = releaseTrackingEntry(head_inst);
    if (cpu->collectRobRetirementDiagnostics && !head_inst->isSquashed())
        retiredTrackingSlots += released;

    head_inst->robClaim.release();
    head_inst->setCommitted();

    cpu->removeFrontInst(head_inst);
}

bool
ROB::isHeadReady(ThreadID tid)
{
    stats.reads++;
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
        maxEntries[tid] - threadEntries[tid] - reservedByThread[tid]);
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
    std::array<unsigned, MaxThreads> per_thread{};
    assert(insts.size() <= MaxWidth);
    std::array<InstSeqNum, MaxWidth> seen;
    unsigned seen_count = 0;
    for (const auto &inst : insts) {
        if (inst->robClaim.held())
            continue;
        if (const auto key = inst->stageDemand.robGroup) {
            const auto end = seen.begin() + seen_count;
            if (trackingEntries.count(key) ||
                std::find(seen.begin(), end, key) != end)
                continue;
            seen[seen_count++] = key;
        }
        need += inst->backendSlots();
        per_thread[inst->threadNumber] += inst->backendSlots();
    }
    if (need > numEntries - numInstsInROB - reservedEntries)
        return false;
    for (ThreadID tid = 0; tid < MaxThreads; ++tid)
        if (per_thread[tid] > maxEntries[tid] - threadEntries[tid] -
                              reservedByThread[tid])
            return false;
    return true;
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
    reservations.reserve(inst, inst->robClaim, slots);
    reservedEntries += slots;
    reservedByThread[tid] += slots;
    stats.slotsReserved += slots;
}

unsigned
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
            return 0;
        // The last member can be withdrawn after a sibling has retired.
        // Release on the side holding the group, independent of this member.
        arrived = entry.firstArrival.done();
        if (!arrived)
            entry.firstArrival.cancel();
        slots = entry.slots;
        trackingEntries.erase(owner);
    }
    if (arrived) {
        assert(numInstsInROB >= slots && threadEntries[tid] >= slots);
        numInstsInROB -= slots;
        threadEntries[tid] -= slots;
        stats.slotsReleased += slots;
    } else {
        assert(reservedEntries >= slots && reservedByThread[tid] >= slots);
        reservedEntries -= slots;
        reservedByThread[tid] -= slots;
        stats.slotsCancelled += slots;
    }
    return slots;
}

void
ROB::cancelReservation(const DynInstPtr &inst)
{
    if (inst->robClaim.reserved()) {
        releaseTrackingEntry(inst);
        reservations.withdraw(inst->robClaim);
        ++stats.cancelledReservations;
    }
}

void
ROB::cancelReservations(ThreadID tid, InstSeqNum through)
{
    reservations.cancelAfter(tid, through,
        [this](const DynInstPtr &inst) { cancelReservation(inst); });
}

void
ROB::doSquash(ThreadID tid)
{
    ++stats.writes;
    auto &remaining = cleanupRemaining[tid];
    const size_t work = squashWidth && !cpu->isThreadExiting(tid) ?
        cleanupBudget[tid].take(cpu->curCycle(), remaining) : remaining;
    remaining -= work;
    stats.cleanupMembers += work;
    DPRINTF(ROB, "[tid:%i] Cleanup consumed %u members, %u remaining.\n",
            tid, work, remaining);
}

void
ROB::squash(InstSeqNum through, ThreadID tid)
{
    cancelReservations(tid, through);

    // Insertion is in program order. Invalidate the younger suffix still
    // between Fetch, Rename and the ROB before accepting any new arrivals.
    for (auto *inst = cpu->flightTail; inst && inst->seqNum > through;
         inst = inst->flightPrev) {
        if (inst->threadNumber != tid) continue;
        if (inst->isInROB()) break;
        inst->setSquashed();
        inst->setCanCommit();
    }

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
        (*it)->setSquashedInROB();
        (*it)->setSquashed();
        (*it)->setCanCommit();
        ++revoked;
    }
    remaining += revoked;
    stats.revokedMembers += revoked;
    if (remaining)
        doSquash(tid);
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
  : statistics::Group(parent, "rob"),
    ADD_STAT(reads, statistics::units::Count::get(),
        "The number of ROB reads"),
    ADD_STAT(writes, statistics::units::Count::get(),
        "The number of ROB writes"),
    ADD_STAT(cleanupMembers, statistics::units::Count::get(),
        "Resident functional members charged to the ROB cleanup width"),
    ADD_STAT(revokedMembers, statistics::units::Count::get(),
        "Resident functional members invalidated at a ROB cutoff"),
    ADD_STAT(cleanupLive, statistics::units::Count::get(),
        "Revoked ROB members awaiting cleanup service"),
    ADD_STAT(cancelledReservations, statistics::units::Count::get(),
        "Member reservations cancelled before ROB insertion"),
    ADD_STAT(slotsReserved, statistics::units::Count::get(),
        "New tracking slots reserved once per group"),
    ADD_STAT(slotsArrived, statistics::units::Count::get(),
        "Tracking slots transferred to the ROB by first arrival"),
    ADD_STAT(slotsCancelled, statistics::units::Count::get(),
        "Tracking slots returned before any member arrived"),
    ADD_STAT(slotsReleased, statistics::units::Count::get(),
        "Resident tracking slots returned by the last member"),
    ADD_STAT(reservedSlotsLive, statistics::units::Count::get(),
        "Tracking slots still awaiting their first arrival"),
    ADD_STAT(residentSlotsLive, statistics::units::Count::get(),
        "Tracking slots held after first arrival")
{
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
