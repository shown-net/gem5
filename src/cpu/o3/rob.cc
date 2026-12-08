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
    trackingEntries.clear();
    reservations.clear();
    reservedEntries = 0;
    for (ThreadID tid = 0; tid  < MaxThreads; tid++) {
        reservedByThread[tid] = 0;
        threadEntries[tid] = 0;
        squashIt[tid] = instList[tid].end();
        squashedSeqNum[tid] = 0;
        doneSquashing[tid] = true;
    }
    numInstsInROB = 0;

    // Initialize the "universal" ROB head & tail point to invalid
    // pointers
    head = instList[0].end();
    tail = instList[0].end();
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
    for (ThreadID tid = 0; tid  < numThreads; tid++)
        assert(instList[tid].empty());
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

    if (!hasReservation(inst))
        reserve(inst);
    auto &entry = trackingEntries.at(inst->robKey());
    assert(entry.reserved);
    --entry.reserved;
    ++entry.resident;
    reservations.erase(inst->seqNum);
    const unsigned slots = entry.active ? 0 : entry.slots;
    if (!entry.active) {
        reservedEntries -= slots;
        reservedByThread[inst->threadNumber] -= slots;
        entry.active = true;
    }
    assert(numInstsInROB + slots <= numEntries);

    ThreadID tid = inst->threadNumber;

    instList[tid].push_back(inst);

    //Set Up head iterator if this is the 1st instruction in the ROB
    if (countInsts() == 1) {
        head = instList[tid].begin();
        assert((*head) == inst);
    }

    //Must Decrement for iterator to actually be valid  since __.end()
    //actually points to 1 after the last inst
    tail = instList[tid].end();
    tail--;

    inst->setInROB();

    numInstsInROB += slots;
    threadEntries[tid] += slots;

    assert((*tail) == inst);

    DPRINTF(ROB, "[tid:%i] Now has %d instructions.\n", tid,
            threadEntries[tid]);
}

void
ROB::retireHead(ThreadID tid)
{
    stats.writes++;

    assert(!instList[tid].empty());

    // Get the head ROB instruction by copying it and remove it from the list
    InstIt head_it = instList[tid].begin();

    DynInstPtr head_inst = std::move(*head_it);
    instList[tid].erase(head_it);

    assert(head_inst->readyToCommit());

    DPRINTF(ROB, "[tid:%i] Retiring head instruction, "
            "instruction PC %s, [sn:%llu]\n", tid, head_inst->pcState(),
            head_inst->seqNum);

    auto &entry = trackingEntries.at(head_inst->robKey());
    assert(entry.resident);
    --entry.resident;
    const unsigned released = releaseTrackingEntry(head_inst->robKey());
    if (cpu->collectRobRetirementDiagnostics && !head_inst->isSquashed())
        retiredTrackingSlots += released;

    head_inst->clearInROB();
    head_inst->setCommitted();

    //Update "Global" Head of ROB
    updateHead();

    // @todo: A special case is needed if the instruction being
    // retired is the only instruction in the ROB; otherwise the tail
    // iterator will become invalidated.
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
    return reservations.count(inst->seqNum);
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
        const auto key = inst->robKey();
        if (hasReservation(inst) || trackingEntries.count(inst->robKey()) ||
            std::find(seen.begin(), seen.begin() + seen_count, key) !=
                seen.begin() + seen_count)
            continue;
        seen[seen_count++] = key;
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
    if (hasReservation(inst))
        return;
    auto found = trackingEntries.find(inst->robKey());
    if (found == trackingEntries.end()) {
        const unsigned slots = inst->backendSlots();
        panic_if(numFreeEntries(inst->threadNumber) < slots,
                 "ROB reservation without tracking-entry credits");
        found = trackingEntries.emplace(inst->robKey(),
            TrackingEntry{inst->threadNumber, slots}).first;
        reservedEntries += slots;
        reservedByThread[inst->threadNumber] += slots;
    }
    ++found->second.reserved;
    reservations.emplace(inst->seqNum, inst->robKey());
}

unsigned
ROB::releaseTrackingEntry(InstSeqNum key)
{
    auto found = trackingEntries.find(key);
    auto &entry = found->second;
    if (entry.reserved || entry.resident)
        return 0;
    if (entry.active) {
        numInstsInROB -= entry.slots;
        threadEntries[entry.thread] -= entry.slots;
    } else {
        reservedEntries -= entry.slots;
        reservedByThread[entry.thread] -= entry.slots;
    }
    const unsigned slots = entry.slots;
    trackingEntries.erase(found);
    return slots;
}

void
ROB::cancelReservation(InstSeqNum sequence)
{
    auto it = reservations.find(sequence);
    if (it == reservations.end())
        return;
    const auto key = it->second;
    auto &entry = trackingEntries.at(key);
    assert(entry.reserved);
    --entry.reserved;
    reservations.erase(it);
    releaseTrackingEntry(key);
}

void
ROB::cancelReservations(ThreadID tid, InstSeqNum through)
{
    for (auto it = reservations.upper_bound(through); it != reservations.end();) {
        const auto key = it->second;
        auto &entry = trackingEntries.at(key);
        if (entry.thread != tid) { ++it; continue; }
        assert(entry.reserved);
        --entry.reserved;
        it = reservations.erase(it);
        releaseTrackingEntry(key);
    }
}

void
ROB::doSquash(ThreadID tid)
{
    stats.writes++;
    DPRINTF(ROB, "[tid:%i] Squashing instructions until [sn:%llu].\n",
            tid, squashedSeqNum[tid]);

    assert(squashIt[tid] != instList[tid].end());

    if ((*squashIt[tid])->seqNum < squashedSeqNum[tid]) {
        DPRINTF(ROB, "[tid:%i] Done squashing instructions.\n",
                tid);

        squashIt[tid] = instList[tid].end();

        doneSquashing[tid] = true;
        return;
    }

    bool robTailUpdate = false;

    // Without an explicit squash bandwidth, visit every resident functional
    // member. ROB entry capacity is not a bound on the number of such members.
    size_t numInstsToSquash = squashWidth.has_value() ?
        *squashWidth : instList[tid].size();

    // If the CPU is exiting, squash all of the instructions
    // it is told to, even if that exceeds the squashWidth.
    // Include every functional member of every tracking entry.
    if (cpu->isThreadExiting(tid))
    {
        numInstsToSquash = instList[tid].size();
    }

    for (size_t numSquashed = 0;
         numSquashed < numInstsToSquash &&
         squashIt[tid] != instList[tid].end() &&
         (*squashIt[tid])->seqNum > squashedSeqNum[tid];
         ++numSquashed)
    {
        DPRINTF(ROB, "[tid:%i] Squashing instruction PC %s, seq num %i.\n",
                (*squashIt[tid])->threadNumber,
                (*squashIt[tid])->pcState(),
                (*squashIt[tid])->seqNum);

        // Mark the instruction as squashed, and ready to commit so that
        // it can drain out of the pipeline.
        (*squashIt[tid])->setSquashed();

        (*squashIt[tid])->setCanCommit();


        if (squashIt[tid] == instList[tid].begin()) {
            DPRINTF(ROB, "Reached head of instruction list while "
                    "squashing.\n");

            squashIt[tid] = instList[tid].end();

            doneSquashing[tid] = true;

            return;
        }

        InstIt tail_thread = instList[tid].end();
        tail_thread--;

        if ((*squashIt[tid]) == (*tail_thread))
            robTailUpdate = true;

        squashIt[tid]--;
    }


    // Check if ROB is done squashing.
    if ((*squashIt[tid])->seqNum <= squashedSeqNum[tid]) {
        DPRINTF(ROB, "[tid:%i] Done squashing instructions.\n",
                tid);

        squashIt[tid] = instList[tid].end();

        doneSquashing[tid] = true;
    }

    if (robTailUpdate) {
        updateTail();
    }
}


void
ROB::updateHead()
{
    InstSeqNum lowest_num = 0;
    bool first_valid = true;

    // @todo: set ActiveThreads through ROB or CPU
    for (ThreadID tid : *activeThreads) {
        if (instList[tid].empty())
            continue;

        if (first_valid) {
            head = instList[tid].begin();
            lowest_num = (*head)->seqNum;
            first_valid = false;
            continue;
        }

        InstIt head_thread = instList[tid].begin();

        DynInstPtr head_inst = (*head_thread);

        assert(head_inst);

        if (head_inst->seqNum < lowest_num) {
            head = head_thread;
            lowest_num = head_inst->seqNum;
        }
    }

    if (first_valid) {
        head = instList[0].end();
    }

}

void
ROB::updateTail()
{
    tail = instList[0].end();
    bool first_valid = true;

    for (ThreadID tid : *activeThreads) {
        if (instList[tid].empty()) {
            continue;
        }

        // If this is the first valid then assign w/out
        // comparison
        if (first_valid) {
            tail = instList[tid].end();
            tail--;
            first_valid = false;
            continue;
        }

        // Assign new tail if this thread's tail is younger
        // than our current "tail high"
        InstIt tail_thread = instList[tid].end();
        tail_thread--;

        if ((*tail_thread)->seqNum > (*tail)->seqNum) {
            tail = tail_thread;
        }
    }
}


void
ROB::squash(InstSeqNum squash_num, ThreadID tid)
{
    cancelReservations(tid, squash_num);
    // Include materialized records still between Fetch, Rename and the ROB.
    // Commit receives correct-path messages during cleanup, so an old Rename
    // message arriving in this cycle must already be invalid.
    for (auto *inst = cpu->flightTail; inst && inst->seqNum > squash_num;
         inst = inst->flightPrev) {
        if (inst->threadNumber == tid) {
            inst->setSquashed();
            inst->setCanCommit();
        }
    }
    if (isEmpty(tid)) {
        DPRINTF(ROB, "Does not need to squash due to being empty "
                "[sn:%llu]\n",
                squash_num);

        return;
    }

    DPRINTF(ROB, "Starting to squash within the ROB.\n");

    robStatus[tid] = ROBSquashing;

    doneSquashing[tid] = false;

    squashedSeqNum[tid] = squash_num;

    // The bandwidth-limited walk owns the remaining tracking cleanup. A
    // nested redirect can replace its cursor; invalid records are already
    // retireable once their thread leaves this cleanup phase.

    if (!instList[tid].empty()) {
        InstIt tail_thread = instList[tid].end();
        tail_thread--;

        squashIt[tid] = tail_thread;

        doSquash(tid);
    }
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
        "The number of ROB writes")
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
