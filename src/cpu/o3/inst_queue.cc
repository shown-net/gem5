/*
 * Copyright (c) 2011-2014, 2017-2020, 2025 Arm Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#include "cpu/o3/inst_queue.hh"

#include <algorithm>
#include <iterator>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "arch/generic/isa.hh"
#include "base/cprintf.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/instruction_action.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/fu_pool.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/op_class.hh"
#include "cpu/reg_class.hh"
#include "cpu/timebuf.hh"
#include "debug/IQ.hh"
#include "enums/OpClass.hh"
#include "enums/SMTQueuePolicy.hh"
#include "params/BaseO3CPU.hh"
#include "params/IQUnit.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "sim/eventq.hh"

// clang complains about std::set being overloaded with Packet::set if
// we open up the entire namespace std
using std::list;

namespace gem5
{

namespace o3
{

IQUnit::IQUnit(const IQUnitParams &params)
    : SimObject(params),
      iqPolicy(params.smtIQPolicy),
      numThreads(params.numThreads),
      activeThreads(nullptr),
      _freeEntries(params.numEntries),
      _numEntries(params.numEntries),
      _fuPool(params.fuPool),
      categoryCapacity{params.vectorEntries, params.loadEntries,
                       params.storeDataEntries}
{
    assert(_fuPool);
    admittedOpClasses.fill(params.allowedOpClasses.empty());
    for (const auto op : params.allowedOpClasses)
        admittedOpClasses.at(op) = true;
    for (const auto op : params.excludedOpClasses)
        admittedOpClasses.at(op) = false;
    // Figure out resource sharing policy
    if (iqPolicy == SMTQueuePolicy::Dynamic) {
        // Set Max Entries to Total IQs Capacity
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = _numEntries;
        }

    } else if (iqPolicy == SMTQueuePolicy::Partitioned) {
        //@todo:make work if part_amt doesnt divide evenly.
        int part_amt = _numEntries / numThreads;

        // Divide ROB up evenly
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = part_amt;
        }

        DPRINTF(IQ,
                "IQ sharing policy set to Partitioned:"
                "%i entries per thread.\n",
                part_amt);
    } else if (iqPolicy == SMTQueuePolicy::Threshold) {
        double threshold = (double)params.smtIQThreshold / 100;

        int thresholdIQ = (int)((double)threshold * _numEntries);

        // Divide up by threshold amount
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            maxEntries[tid] = thresholdIQ;
        }

        DPRINTF(IQ,
                "IQ sharing policy set to Threshold:"
                "%i entries per thread.\n",
                thresholdIQ);
    }

    for (ThreadID tid = numThreads; tid < MaxThreads; tid++) {
        maxEntries[tid] = 0;
    }
}

void
IQUnit::insert(const DynInstPtr &inst)
{
    if (!hasReservation(inst->seqNum))
        reserve(inst);
    auto &entry = entries.at(inst->seqNum);
    assert(!entry.resident);
    entry.resident = true;
    ++residentCount[inst->threadNumber];
    inst->setInIQ(this);
    *allocationChanged = true;
}

void
IQUnit::remove(const DynInstPtr &inst)
{
    auto it = entries.find(inst->seqNum);
    assert(it != entries.end() && it->second.resident);
    assert(residentCount[inst->threadNumber]);
    --residentCount[inst->threadNumber];
    releaseAllocation(it->second.allocation, it->second.categories);
    entries.erase(it);
    assert(_freeEntries <= _numEntries);
    *allocationChanged = true;
}

// A compound divide keeps its remaining hardware actions in this same IQ
// allocation. It does not create a second resource occupancy account.
unsigned
IQUnit::releaseOneAction(const DynInstPtr &inst)
{
    auto &entry = entries.at(inst->seqNum);
    auto &allocation = allocations.at(entry.allocation);
    assert(entry.resident && allocation.members == 1 && allocation.slots);
    --allocation.slots;
    ++_freeEntries;
    --count[allocation.thread];
    *allocationChanged = true;
    return allocation.slots;
}

void
IQUnit::reserve(const DynInstPtr &inst)
{
    assert(!hasReservation(inst->seqNum));
    const auto key = inst->schedulerKey();
    auto found = allocations.find(key);
    if (found == allocations.end()) {
        const unsigned slots = inst->iqSlots();
        assert(numFreeEntries(inst->threadNumber) >= slots);
        found = allocations.emplace(key, SchedulerAllocation{
            inst->threadNumber, slots, 0}).first;
        _freeEntries -= slots;
        count[inst->threadNumber] += slots;
    } else {
        assert(found->second.thread == inst->threadNumber &&
               found->second.slots == inst->iqSlots());
    }
    const unsigned categories = categoryMask(inst);
    for (unsigned category = 0; category < NumCategories; ++category) {
        if (!(categories & (1u << category)))
            continue;
        if (!found->second.categoryMembers[category]++) {
            assert(categoryFree(category));
            ++categoryUsed[category];
        }
    }
    ++found->second.members;
    entries.emplace(inst->seqNum,
                    SchedulerEntry{inst->threadNumber, key, false, categories});
    *allocationChanged = true;
}

unsigned
IQUnit::categoryMask(const DynInstPtr &inst)
{
    return ((inst->isVector() || inst->isFloating()) ? 1u : 0u) |
        ((inst->isLoad() && !inst->isDataPrefetch() &&
          !inst->isInstPrefetch()) ? 2u : 0u) |
        ((inst->isStoreData() || (inst->isStore() && !inst->isStoreAddress()))
             ? 4u : 0u);
}

unsigned
IQUnit::groupCategoryMask(InstSeqNum group) const
{
    const auto it = allocations.find(group);
    if (it == allocations.end())
        return 0;
    unsigned mask = 0;
    for (unsigned c = 0; c < NumCategories; ++c)
        if (it->second.categoryMembers[c])
            mask |= 1u << c;
    return mask;
}

unsigned
IQUnit::categoryFree(unsigned category) const
{
    return categoryCapacity[category] ?
        categoryCapacity[category] - categoryUsed[category] :
        std::numeric_limits<unsigned>::max();
}

bool
IQUnit::hasCategoryRoom(const DynInstPtr &inst) const
{
    const unsigned added = categoryMask(inst) & ~groupCategoryMask(inst->schedulerKey());
    for (unsigned c = 0; c < NumCategories; ++c)
        if ((added & (1u << c)) && !categoryFree(c))
            return false;
    return true;
}

unsigned
IQUnit::reservationDemand(const DynInstPtr &inst) const
{
    return hasGroup(inst->schedulerKey()) ? 0 : inst->iqSlots();
}

void
IQUnit::releaseAllocation(InstSeqNum key, unsigned categories)
{
    auto it = allocations.find(key);
    assert(it != allocations.end() && it->second.members);
    for (unsigned c = 0; c < NumCategories; ++c) {
        if (!(categories & (1u << c)))
            continue;
        assert(it->second.categoryMembers[c]);
        if (!--it->second.categoryMembers[c]) {
            assert(categoryUsed[c]);
            --categoryUsed[c];
        }
    }
    if (--it->second.members == 0) {
        _freeEntries += it->second.slots;
        count[it->second.thread] -= it->second.slots;
        DPRINTF(IQ, "Released scheduler allocation [key:%llu] "
                "[slots:%u] [free:%u].\n", key, it->second.slots,
                _freeEntries);
        allocations.erase(it);
    }
}

bool
IQUnit::hasReservation(InstSeqNum seq) const
{
    return entries.find(seq) != entries.end();
}

void
IQUnit::cancelReservation(InstSeqNum seq)
{
    auto it = entries.find(seq);
    if (it == entries.end() || it->second.resident)
        return;
    releaseAllocation(it->second.allocation, it->second.categories);
    entries.erase(it);
    *allocationChanged = true;
}

void
IQUnit::cancelReservations(ThreadID tid, InstSeqNum through)
{
    for (auto it = entries.begin(); it != entries.end();) {
        const auto seq = it++->first;
        const auto &entry = entries.at(seq);
        if (entry.thread == tid && seq > through && !entry.resident)
            cancelReservation(seq);
    }
}

void
IQUnit::setActiveThreads(list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
IQUnit::resetState()
{
    entries.clear();
    allocations.clear();
    categoryUsed = {};
    residentCount = {};
    _freeEntries = _numEntries;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        count[tid] = 0;
    }
}

void
IQUnit::resetEntries()
{
    if (iqPolicy != SMTQueuePolicy::Dynamic || numThreads > 1) {
        *allocationChanged = true;
        int active_threads = activeThreads->size();

        for (ThreadID tid : *activeThreads) {
            if (iqPolicy == SMTQueuePolicy::Partitioned) {
                maxEntries[tid] = _numEntries / active_threads;
            } else if (iqPolicy == SMTQueuePolicy::Threshold &&
                       active_threads == 1) {
                maxEntries[tid] = _numEntries;
            }
        }
    }
}

int
IQUnit::entryAmount(ThreadID num_threads)
{
    if (iqPolicy == SMTQueuePolicy::Partitioned) {
        return _numEntries / num_threads;
    } else {
        return 0;
    }
}

unsigned
IQUnit::numFreeEntries(const DynInstPtr &inst) const
{
    const ThreadID tid = inst->threadNumber;
    if (!allows(inst) || !hasCategoryRoom(inst) ||
        !_fuPool->isCapable(inst)) {
        return 0;
    } else {
        return numFreeEntries(tid);
    }
}

bool
IQUnit::allows(const DynInstPtr &inst) const
{
    return allows(inst->opClass());
}

bool
IQUnit::allows(OpClass op_class) const
{
    return admittedOpClasses[op_class];
}

namespace
{
uint64_t
stageInputs(const DynInstPtr &inst)
{
    return inst->staticInst->actionTiming->launchInputs;
}

bool
inputsReady(const DynInstPtr &inst, uint64_t mask)
{
    while (mask) {
        const unsigned i = findLsbSet(mask);
        const auto &parts = inst->sourceSegments(i);
        if (parts.empty()) {
            if (!inst->readySrcIdx(i) &&
                !inst->renamedSrcIdx(i)->isAlwaysReady())
                return false;
        } else {
            for (const auto &part : parts)
                if (!part.ready && !part.reg->isAlwaysReady())
                    return false;
        }
        mask &= mask - 1;
    }
    return true;
}
}

// This event owns the sampled values from this dynamic register version.
// Publication only visits the graph after the functional action succeeds.
class InstructionQueue::ActionEvent : public Event
{
    InstructionQueue &queue;
    DynInstPtr inst;
    unsigned port;
    unsigned stageIndex = 0;
    std::vector<RegVal> inputs;
    enum class Phase { Reading, Publishing, Finished };
    Phase phase = Phase::Reading;
    uint64_t completedComputations = 0;
    uint64_t publishedOutputs = 0;
    // Captured effects retain the inputs and port of their original grant.
    struct DeferredEffect
    {
        std::vector<RegVal> inputs;
        Tick due = MaxTick;
        unsigned port = 0;
    };
    std::vector<DeferredEffect> effects;
    bool namedPrepared = false;
    std::vector<Tick> grantLaunch;
    std::vector<unsigned> grantPort;
    uint64_t granted = 0;
    uint64_t countedUops = 0;
    uint64_t retryUops = 0;

    void releaseImpl() override
    {
        // Keep this state between separate grants or a missed read.
        if (phase == Phase::Finished || allGranted())
            Event::releaseImpl();
    }

  public:
    ActionEvent(InstructionQueue &q, const DynInstPtr &op, unsigned p)
        : Event(CPU_Tick_Pri - 1, AutoDelete), queue(q), inst(op),
          port(p), inputs(inst->numSrcRegs()),
          grantLaunch(op->staticInst->actionTiming->grants.size(), MaxTick),
          grantPort(op->staticInst->actionTiming->grants.size(), 0)
    {}

    bool hasGrant(unsigned n) const { return granted & (uint64_t(1) << n); }
    bool allGranted() const
    {
        return grantLaunch.empty() || granted == (grantLaunch.size() == 64 ?
            ~uint64_t(0) : (uint64_t(1) << grantLaunch.size()) - 1);
    }
    void grant(unsigned n, unsigned p)
    {
        panic_if(hasGrant(n), "Duplicate instruction action grant");
        granted |= uint64_t(1) << n;
        const auto &grant = inst->staticInst->actionTiming->grants[n];
        const auto uop = uint64_t(1) << grant.uop;
        const bool retry = grantLaunch[n] != MaxTick && (retryUops & uop);
        queue.cpu->recordExecutionAction(inst, p, retry || !(countedUops & uop));
        if (retry)
            retryUops &= ~uop;
        countedUops |= uop;
        grantLaunch.at(n) = curTick();
        grantPort.at(n) = p;
        if (!scheduled()) queue.cpu->schedule(this, curTick());
        else if (when() > curTick()) queue.cpu->reschedule(this, curTick());
    }

    void discard() { phase = Phase::Finished; }

    void processNamed()
    {
        auto *cpu = queue.cpu;
        const auto &timing = *inst->staticInst->actionTiming;
        const Tick period = cpu->clockPeriod();
        if (!namedPrepared) {
            namedPrepared = true;
            inst->prepareNamedResultValues(port);
        }
        const uint64_t all = timing.named.size() == 64 ? ~uint64_t(0) :
            (uint64_t(1) << timing.named.size()) - 1;
        Tick next = MaxTick;
        uint64_t missed_grants = 0;
        for (unsigned n = 0; n < timing.named.size(); ++n) {
            const uint64_t bit = uint64_t(1) << n;
            if (completedComputations & bit) continue;
            const auto &comp = timing.named[n];
            if (!effects.empty() && effects[n].due != MaxTick) {
                const auto &effect = effects[n];
                if (curTick() < effect.due) {
                    next = std::min(next, effect.due);
                    continue;
                }
                inst->setNamedResultPort(comp.outputs, effect.port);
                inst->evaluateComputation(comp.operation, comp.outputs, curTick(),
                                          effect.inputs);
                if (inst->getFault() != NoFault) break;
                completedComputations |= bit;
                queue.announceFixedResults(inst, comp.outputs);
                continue;
            }
            if (!hasGrant(comp.grant)) continue;
            const Tick action_launch = grantLaunch[comp.grant];
            const unsigned action_port = grantPort[comp.grant];
            const Tick read_at = action_launch + comp.readAt * period;
            if (curTick() < read_at) {
                next = std::min(next, read_at);
                continue;
            }
            if (!inputsReady(inst, comp.inputs)) {
                missed_grants |= uint64_t(1) << comp.grant;
                continue;
            }
            const Tick path = comp.inputs && cpu->resultForwarding ?
                cpu->resultForwarding->availableAt(inst, action_port, nullptr,
                    std::numeric_limits<RegIndex>::max(), comp.inputs,
                    false, &comp) : curTick();
            if (path > curTick()) {
                missed_grants |= uint64_t(1) << comp.grant;
                continue;
            }
            for (uint64_t mask = comp.inputs; mask; mask &= mask - 1) {
                const unsigned src = findLsbSet(mask);
                if (!inst->renamedSrcIdx(src)->is(MiscRegClass))
                    inputs[src] = inst->getRegOperand(inst->staticInst.get(), src);
            }
            const Tick publish = std::max(action_launch + comp.publishAt * period,
                curTick() + (comp.publishAt - comp.readAt) * period);
            if (comp.effects != FunctionalComputation::None) {
                if (effects.empty())
                    effects.resize(timing.named.size());
                effects[n] = {inputs, publish, action_port};
                next = std::min(next, publish);
                continue;
            }
            inst->setNamedResultPort(comp.outputs, action_port);
            inst->evaluateComputation(comp.operation, comp.outputs, publish, inputs);
            if (inst->getFault() != NoFault) break;
            completedComputations |= bit;
            queue.announceFixedResults(inst, comp.outputs);
        }
        if (completedComputations == all)
            inst->finishComputations();

        if (inst->getFault() != NoFault) {
            phase = Phase::Finished;
            if (cpu->resultForwarding)
                cpu->resultForwarding->release(inst);
            if (!inst->isIssued()) {
                inst->setIssued();
                if (inst->isInIQ()) inst->clearInIQ();
            }
            inst->setResultsWoken();
            inst->executionActionEvent = nullptr;
            queue.processFUCompletion(inst, nullptr, -1);
            return;
        }

        if (missed_grants) {
            granted &= ~missed_grants;
            // A sampled read failed. Regranting a failed action starts a
            // new occurrence; granting an untouched sibling does not.
            for (auto pending = missed_grants; pending; pending &= pending - 1)
                retryUops |= uint64_t(1) <<
                    timing.grants[findLsbSet(pending)].uop;
            inst->clearIssued();
            inst->actionNeedsActualInputs = true;
            queue.addIfReady(inst);
        }
        bool fault_pending = false;
        for (unsigned n = 0; n < timing.named.size(); ++n)
            if ((timing.named[n].effects & FunctionalComputation::MayFault) &&
                !(completedComputations & (uint64_t(1) << n)))
                fault_pending = true;
        for (unsigned n = 0; n < timing.named.size() && !fault_pending; ++n) {
            if (!(completedComputations & (uint64_t(1) << n))) continue;
            for (uint64_t mask = timing.named[n].outputs & ~publishedOutputs;
                 mask; mask &= mask - 1) {
                const RegIndex d = findLsbSet(mask);
                const Tick publish = inst->scheduledResultAt(d);
                if (publish > curTick()) {
                    next = std::min(next, publish);
                    continue;
                }
                auto reg = inst->renamedDestIdx(d);
                if (!reg->isAlwaysReady() && !reg->is(MiscRegClass)) {
                    if (!reg->isPinned() &&
                        !queue.dependGraph.isProducer(reg->flatIndex(), inst)) {
                        inst->setSquashed();
                        if (cpu->resultForwarding)
                            cpu->resultForwarding->cancel(inst);
                        phase = Phase::Finished;
                        inst->executionActionEvent = nullptr;
                        queue.processFUCompletion(inst, nullptr, -1);
                        return;
                    }
                    panic_if(!inst->hasResultValue(d),
                             "Computation %s has no result %d",
                             inst->staticInst->getName(), d);
                    inst->writeResultValue(d);
                    reg->decrNumPinnedWritesToComplete();
                    if (reg->isPinned()) inst->setPinnedRegsWritten();
                    if (!reg->getNumPinnedWritesToComplete()) {
                        queue.wakeDependents(reg);
                        reg->recordValueReady(curTick());
                    }
                    inst->lastWakeDependents = curTick();
                    queue.completeValueProjections();
                }
                publishedOutputs |= uint64_t(1) << d;
            }
        }
        if (completedComputations == all && next == MaxTick) {
            phase = Phase::Finished;
            if (cpu->resultForwarding)
                cpu->resultForwarding->release(inst);
            inst->setResultsWoken();
            inst->executionActionEvent = nullptr;
            queue.processFUCompletion(inst, nullptr, -1);
            return;
        }
        if (next != MaxTick)
            cpu->schedule(this, next);
    }

    void processEdges()
    {
        auto *cpu = queue.cpu;
        const auto &timing = *inst->staticInst->actionTiming;
        if (phase == Phase::Reading) {
            panic_if(!inst->staticInst->edgeActionIsPure() &&
                     !inst->staticInst->edgeActionDeferred(),
                     "Operand-edge action has no evaluation policy");
            panic_if(!inputsReady(inst, timing.launchInputs),
                     "Operand-edge action granted before its inputs are ready");
            if (cpu->resultForwarding)
                cpu->resultForwarding->dispatched(
                    inst, port, Cycles(timing.executionCycles));
            for (uint64_t mask = timing.launchInputs; mask; mask &= mask - 1) {
                const unsigned src = findLsbSet(mask);
                if (!inst->renamedSrcIdx(src)->is(MiscRegClass))
                    inputs[src] = inst->getRegOperand(inst->staticInst.get(), src);
            }
            std::vector<Tick> publish(inst->numDestRegs(), curTick() +
                timing.executionCycles * cpu->clockPeriod());
            for (const auto &edge : timing.edges) {
                for (uint64_t mask = edge.inputs; mask; mask &= mask - 1) {
                    const unsigned src = findLsbSet(mask);
                    Tick available = inst->sourceValueReadyAt(src);
                    if (cpu->resultForwarding) {
                        const Tick path = cpu->resultForwarding->availableAt(
                            inst, port, nullptr,
                            std::numeric_limits<RegIndex>::max(),
                            uint64_t(1) << src);
                        available = std::max(available, path);
                    }
                    panic_if(available == MaxTick || available > curTick(),
                             "Operand-edge action consumed an unavailable value");
                    for (uint64_t outputs = edge.outputs; outputs;
                         outputs &= outputs - 1) {
                        const unsigned dst = findLsbSet(outputs);
                        publish[dst] = std::max(publish[dst],
                            available + edge.latency * cpu->clockPeriod());
                    }
                }
            }
            inst->prepareEdgeResultValues(port, publish);
            phase = Phase::Publishing;
            if (inst->staticInst->edgeActionDeferred()) {
                panic_if(!std::all_of(publish.begin(), publish.end(),
                    [&](Tick tick) { return tick == publish.front(); }),
                    "Effectful operand-edge action requires one deadline");
            } else {
                inst->evaluateResultValues(MaxTick, &inputs);
                if (inst->getFault() == NoFault)
                    queue.announceFixedResults(inst);
            }
            if (inst->getFault() == NoFault) {
                cpu->schedule(this, *std::min_element(publish.begin(), publish.end()));
                return;
            }
        }
        if (inst->getFault() == NoFault &&
            !inst->wasEvaluatedByResource())
            inst->evaluateResultValues(MaxTick, &inputs);
        if (inst->getFault() == NoFault) {
            Tick next = MaxTick;
            for (RegIndex d = 0; d < inst->numDestRegs(); ++d) {
                if (publishedOutputs & (uint64_t(1) << d)) continue;
                const Tick publish = inst->scheduledResultAt(d);
                if (publish > curTick()) {
                    next = std::min(next, publish);
                    continue;
                }
                const auto reg = inst->renamedDestIdx(d);
                if (!reg->isAlwaysReady() && !reg->is(MiscRegClass) &&
                    !reg->isPinned() &&
                    !queue.dependGraph.isProducer(reg->flatIndex(), inst)) {
                    inst->setSquashed();
                    break;
                }
            }
            if (!inst->isSquashed()) {
                for (RegIndex d = 0; d < inst->numDestRegs(); ++d) {
                    if ((publishedOutputs & (uint64_t(1) << d)) ||
                        inst->scheduledResultAt(d) > curTick())
                        continue;
                    const auto reg = inst->renamedDestIdx(d);
                    if (reg->isAlwaysReady() || reg->is(MiscRegClass)) {
                        publishedOutputs |= uint64_t(1) << d;
                        continue;
                    }
                    panic_if(!inst->hasResultValue(d),
                             "Operand-edge action has no result %d", d);
                    inst->writeResultValue(d);
                    reg->decrNumPinnedWritesToComplete();
                    if (reg->isPinned()) inst->setPinnedRegsWritten();
                    if (!reg->getNumPinnedWritesToComplete()) {
                        if (cpu->resultForwarding)
                            cpu->resultForwarding->publishVectorResult(inst, d);
                        queue.wakeDependents(reg);
                        reg->recordValueReady(curTick());
                    }
                    publishedOutputs |= uint64_t(1) << d;
                }
                inst->lastWakeDependents = curTick();
                queue.completeValueProjections();
                if (next != MaxTick) {
                    cpu->schedule(this, next);
                    return;
                }
            }
        }
        phase = Phase::Finished;
        if (cpu->resultForwarding) cpu->resultForwarding->release(inst);
        inst->setResultsWoken();
        inst->executionActionEvent = nullptr;
        queue.processFUCompletion(inst, nullptr, -1);
    }

    void process() override
    {
        auto *cpu = queue.cpu;
        const auto &t = *inst->staticInst->actionTiming;
        if (inst->isSquashed() || inst->getFault() != NoFault) {
            phase = Phase::Finished;
            if (cpu->resultForwarding)
                cpu->resultForwarding->release(inst);
            inst->executionActionEvent = nullptr;
            queue.processFUCompletion(inst, nullptr, -1);
            return;
        }
        if (!t.named.empty()) {
            processNamed();
            return;
        }
        if (!t.edges.empty()) {
            processEdges();
            return;
        }
        const auto &step = t.stages[stageIndex];
        const unsigned stage = step.cycle;
        const uint64_t needed = step.inputs;
        const bool ready = inputsReady(inst, needed);
        const Tick path = ready && needed && cpu->resultForwarding ?
            cpu->resultForwarding->availableAt(inst, port, nullptr,
                std::numeric_limits<RegIndex>::max(), needed) : curTick();
        if (!ready || path > curTick()) {
            // No value has been evaluated before the last read. Keep the
            // port's prior admission, abandon the sampled inputs for this
            // attempt and let the dependency graph requeue the action.
            panic_if(phase != Phase::Reading,
                     "An action tried to read after result scheduling");
            phase = Phase::Finished;
            inst->executionActionEvent = nullptr;
            inst->clearIssued();
            inst->actionNeedsActualInputs = true;
            --queue.wbOutstanding;
            queue.addIfReady(inst);
            return;
        }
        for (uint64_t pending = needed; pending; pending &= pending - 1) {
            const unsigned i = findLsbSet(pending);
            if (!inst->renamedSrcIdx(i)->is(MiscRegClass))
                inputs[i] = inst->getRegOperand(inst->staticInst.get(), i);
        }
        if (phase == Phase::Reading && stage >= t.lastRead) {
            inst->prepareStagedResultValues(port, stage, cpu->clockPeriod());
            phase = Phase::Publishing;
            queue.announceFixedResults(inst);
        }
        if (stage == t.firstPublish)
            inst->evaluateResultValues(curTick(), &inputs);
        if (inst->wasEvaluatedByResource() && inst->getFault() == NoFault) {
            for (const RegIndex d : step.outputs) {
                auto reg = inst->renamedDestIdx(d);
                if (reg->isAlwaysReady() || reg->is(MiscRegClass))
                    continue;
                panic_if(!inst->hasResultValue(d),
                         "Action %s has no computed result %d",
                         inst->staticInst->getName(), d);
                inst->writeResultValue(d);
                reg->decrNumPinnedWritesToComplete();
                if (reg->isPinned())
                    inst->setPinnedRegsWritten();
                if (!reg->getNumPinnedWritesToComplete()) {
                    queue.wakeDependents(reg);
                    reg->recordValueReady(curTick());
                }
            }
            inst->lastWakeDependents = curTick();
            queue.completeValueProjections();
        }
        if (stageIndex + 1 < t.stages.size() && inst->getFault() == NoFault) {
            const auto next = t.stages[++stageIndex].cycle;
            cpu->schedule(this, cpu->clockEdge(Cycles(next - stage)));
        } else {
            if (cpu->resultForwarding)
                cpu->resultForwarding->release(inst);
            inst->setResultsWoken();
            inst->executionActionEvent = nullptr;
            queue.processFUCompletion(inst, nullptr, -1);
        }
    }
};

InstructionQueue::FUCompletion::FUCompletion(const DynInstPtr &_inst,
                                             FUPool *fu_pool, int fu_idx,
                                             InstructionQueue *iq_ptr)
    : Event(Stat_Event_Pri, AutoDelete),
      inst(_inst),
      fuPool(fu_pool),
      fuIdx(fu_idx),
      iqPtr(iq_ptr),
      freeFU(false)
{
}

void
InstructionQueue::FUCompletion::process()
{
    if (freeFU) {
        iqPtr->processFUCompletion(inst, fuPool, fuIdx);
    } else {
        iqPtr->processFUCompletion(inst, nullptr, -1);
    }
    inst = NULL;
}


const char *
InstructionQueue::FUCompletion::description() const
{
    return "Functional unit completion";
}

InstructionQueue::InstructionQueue(CPU *cpu_ptr, IEW *iew_ptr,
                                   const BaseO3CPUParams &params)
    : cpu(cpu_ptr),
      iewStage(iew_ptr),
      iqs(params.instQueues),
      insertionPolicy(params.iqInsertionPolicy),
      issueToExecuteQueue(std::max(1, int(params.issueToExecuteDelay)), 0),
      loadWakeupPredictionCycles(params.loadWakeupPredictionCycles),
      loadWakeupPredictionActive(params.frontend != nullptr),
      operandSelectionWake([this] { cpu->wakeCPU(); }, name() + ".operand_selection",
                       false, Event::CPU_Tick_Pri - 1),
      numThreads(params.numThreads),
      totalWidth(params.issueWidth),
      commitToIEWDelay(params.commitToIEWDelay),
      iqStats(cpu, totalWidth, params.instQueues.size()),
      iqIOStats(cpu)
{
    fatal_if(predictsLoadWakeup() &&
             (!loadWakeupPredictionCycles || !params.loadCompletionWidth ||
              !params.resultForwarding),
             "Component frontend requires a positive load wakeup start, "
             "load completion and forwarding");
    const auto &reg_classes = params.isa[0]->regClasses();
    // Set the number of total physical registers
    // As the vector registers have two addressing modes, they are added twice
    numPhysRegs =
        params.numPhysIntRegs + params.numPhysFloatRegs +
        params.numPhysVecRegs +
        params.numPhysVecRegs * (reg_classes.at(VecElemClass)->numRegs() /
                                 reg_classes.at(VecRegClass)->numRegs()) +
        params.numPhysVecPredRegs + params.numPhysMatRegs +
        params.numPhysCCRegs + reg_classes.at(MiscRegClass)->numRegs();

    //Create an entry for each physical register within the
    //dependency graph.
    dependGraph.resize(numPhysRegs);

    // Resize the register scoreboard.
    regScoreboard.resize(numPhysRegs);

    //Initialize Mem Dependence Units
    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        memDepUnit[tid].init(params, tid, cpu_ptr);
        memDepUnit[tid].setIQ(this);
    }

    resetState();
    if (params.resultForwarding)
        params.resultForwarding->bindCPU(cpu, numPhysRegs);
    for (unsigned i = iqs.size(); i > 0; --i)
        iqs[i - 1]->setStatsIndex(i - 1);
    for (auto iq : iqs) {
        iq->setAllocationChangeFlag(admissionChanged);
        iq->fuPool()->bindIntegerResources(params.executionPorts, params.resultForwarding,
            params.intALU, params.intSHFT, params.intSlow, params.intBM,
            params.intBranch, params.intDivider, params.intALUs);
    }
}

InstructionQueue::~InstructionQueue()
{
    dependGraph.reset();
#ifdef GEM5_DEBUG
    cprintf("Nodes traversed: %i, removed: %i\n",
            dependGraph.nodesTraversed, dependGraph.nodesRemoved);
#endif
}

std::string
InstructionQueue::name() const
{
    return cpu->name() + ".iq";
}

InstructionQueue::IQStats::IQStats(CPU *cpu, const unsigned &total_width,
                                   unsigned queues)
    : statistics::Group(cpu),
      ADD_STAT(instsAdded, statistics::units::Count::get(),
               "Number of instructions added to the IQ (excludes non-spec)"),
      ADD_STAT(nonSpecInstsAdded, statistics::units::Count::get(),
               "Number of non-speculative instructions added to the IQ"),
      ADD_STAT(instsIssued, statistics::units::Count::get(),
               "Independent execution actions accepted by execution ports, including replays"),
      ADD_STAT(iqOccupancyEntryCycles, statistics::units::Count::get(),
               "Sum of occupied IQ reservations sampled at the end of each IEW tick, by configured queue"),
      ADD_STAT(iqObservedCycles, statistics::units::Cycle::get(),
               "IEW ticks sampled for each configured IQ; excludes skipped CPU ticks"),
      ADD_STAT(iqAdmissionBlocked, statistics::units::Count::get(),
               "Dispatch head blocked with this compatible IQ full; an attempt may count in multiple queues"),
      ADD_STAT(iqIssuedOps, statistics::units::Count::get(),
               "Operations issued from each configured IQ, including speculative operations and retries"),
      ADD_STAT(intInstsIssued, statistics::units::Count::get(),
               "Number of integer instructions issued"),
      ADD_STAT(floatInstsIssued, statistics::units::Count::get(),
               "Number of float instructions issued"),
      ADD_STAT(branchInstsIssued, statistics::units::Count::get(),
               "Number of branch instructions issued"),
      ADD_STAT(memInstsIssued, statistics::units::Count::get(),
               "Number of memory instructions issued"),
      ADD_STAT(miscInstsIssued, statistics::units::Count::get(),
               "Number of miscellaneous instructions issued"),
      ADD_STAT(squashedInstsIssued, statistics::units::Count::get(),
               "Number of squashed instructions issued"),
      ADD_STAT(squashedInstsExamined, statistics::units::Count::get(),
               "Number of squashed instructions iterated over during squash; "
               "mainly for profiling"),
      ADD_STAT(squashedOperandsExamined, statistics::units::Count::get(),
               "Number of squashed operands that are examined and possibly "
               "removed from graph"),
      ADD_STAT(squashedNonSpecRemoved, statistics::units::Count::get(),
               "Number of squashed non-spec instructions that were removed"),
      ADD_STAT(numIssuedDist, statistics::units::Count::get(),
               "Number of insts issued each cycle"),
      ADD_STAT(statFuBusy, statistics::units::Count::get(),
               "attempts to use FU when none available"),
      ADD_STAT(issuedInstType, statistics::units::Count::get(),
               "Number of instructions issued per FU type, per thread"),
      ADD_STAT(issueRate,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Cycle>::get(),
               "Inst issue rate", instsIssued / cpu->baseStats.numCycles),
      ADD_STAT(fuBusy, statistics::units::Count::get(),
               "FU busy when requested"),
      ADD_STAT(fuBusyRate,
               statistics::units::Rate<statistics::units::Count,
                                       statistics::units::Count>::get(),
               "FU busy rate (busy events/executed inst)")
{
    for (auto *stat : {&iqOccupancyEntryCycles, &iqObservedCycles,
                       &iqAdmissionBlocked, &iqIssuedOps}) {
        stat->init(queues);
        for (unsigned i = 0; i < queues; ++i)
            stat->subname(i, "iq" + std::to_string(i));
    }
    instsAdded
        .prereq(instsAdded);

    nonSpecInstsAdded
        .prereq(nonSpecInstsAdded);

    instsIssued
        .prereq(instsIssued);

    intInstsIssued
        .prereq(intInstsIssued);

    floatInstsIssued
        .prereq(floatInstsIssued);

    branchInstsIssued
        .prereq(branchInstsIssued);

    memInstsIssued
        .prereq(memInstsIssued);

    miscInstsIssued
        .prereq(miscInstsIssued);

    squashedInstsIssued
        .prereq(squashedInstsIssued);

    squashedInstsExamined
        .prereq(squashedInstsExamined);

    squashedOperandsExamined
        .prereq(squashedOperandsExamined);

    squashedNonSpecRemoved
        .prereq(squashedNonSpecRemoved);
/*
    queueResDist
        .init(Num_OpClasses, 0, 99, 2)
        .name(name() + ".IQ:residence:")
        .desc("cycles from dispatch to issue")
        .flags(total | pdf | cdf )
        ;
    for (int i = 0; i < Num_OpClasses; ++i) {
        queueResDist.subname(i, opClassStrings[i]);
    }
*/
    numIssuedDist
        .init(0,total_width,1)
        .flags(statistics::pdf)
        ;
/*
    dist_unissued
        .init(Num_OpClasses+2)
        .name(name() + ".unissued_cause")
        .desc("Reason ready instruction not issued")
        .flags(pdf | dist)
        ;
    for (int i=0; i < (Num_OpClasses + 2); ++i) {
        dist_unissued.subname(i, unissued_names[i]);
    }
*/
    issuedInstType.init(cpu->numThreads, enums::Num_OpClass)
        .flags(statistics::total | statistics::pdf | statistics::dist);
    issuedInstType.ysubnames(enums::OpClassStrings);

    //
    //  How long did instructions for a particular FU type wait prior to issue
    //
/*
    issueDelayDist
        .init(Num_OpClasses,0,99,2)
        .name(name() + ".")
        .desc("cycles from operands ready to issue")
        .flags(pdf | cdf)
        ;
    for (int i=0; i<Num_OpClasses; ++i) {
        std::stringstream subname;
        subname << opClassStrings[i] << "_delay";
        issueDelayDist.subname(i, subname.str());
    }
*/
    issueRate
        .flags(statistics::total)
        ;

    statFuBusy
        .init(Num_OpClasses)
        .flags(statistics::pdf | statistics::dist)
        ;
    for (int i=0; i < Num_OpClasses; ++i) {
        statFuBusy.subname(i, enums::OpClassStrings[i]);
    }

    fuBusy
        .init(cpu->numThreads)
        .flags(statistics::total)
        ;

    fuBusyRate
        .flags(statistics::total)
        ;
    fuBusyRate = fuBusy / instsIssued;
}

InstructionQueue::IQIOStats::IQIOStats(statistics::Group *parent)
    : statistics::Group(parent),
    ADD_STAT(intInstQueueReads, statistics::units::Count::get(),
             "Number of integer instruction queue reads"),
    ADD_STAT(intInstQueueWrites, statistics::units::Count::get(),
             "Number of integer instruction queue writes"),
    ADD_STAT(intInstQueueWakeupAccesses, statistics::units::Count::get(),
             "Number of integer instruction queue wakeup accesses"),
    ADD_STAT(fpInstQueueReads, statistics::units::Count::get(),
             "Number of floating instruction queue reads"),
    ADD_STAT(fpInstQueueWrites, statistics::units::Count::get(),
             "Number of floating instruction queue writes"),
    ADD_STAT(fpInstQueueWakeupAccesses, statistics::units::Count::get(),
             "Number of floating instruction queue wakeup accesses"),
    ADD_STAT(vecInstQueueReads, statistics::units::Count::get(),
             "Number of vector instruction queue reads"),
    ADD_STAT(vecInstQueueWrites, statistics::units::Count::get(),
             "Number of vector instruction queue writes"),
    ADD_STAT(vecInstQueueWakeupAccesses, statistics::units::Count::get(),
             "Number of vector instruction queue wakeup accesses"),
    ADD_STAT(intAluAccesses, statistics::units::Count::get(),
             "Number of integer alu accesses"),
    ADD_STAT(fpAluAccesses, statistics::units::Count::get(),
             "Number of floating point alu accesses"),
    ADD_STAT(vecAluAccesses, statistics::units::Count::get(),
             "Number of vector alu accesses")
{
    using namespace statistics;
    intInstQueueReads
        .flags(total);

    intInstQueueWrites
        .flags(total);

    intInstQueueWakeupAccesses
        .flags(total);

    fpInstQueueReads
        .flags(total);

    fpInstQueueWrites
        .flags(total);

    fpInstQueueWakeupAccesses
        .flags(total);

    vecInstQueueReads
        .flags(total);

    vecInstQueueWrites
        .flags(total);

    vecInstQueueWakeupAccesses
        .flags(total);

    intAluAccesses
        .flags(total);

    fpAluAccesses
        .flags(total);

    vecAluAccesses
        .flags(total);
}

void
InstructionQueue::resetState()
{
    panic_if(pendingEarlyReads,
             "Resetting IQ with an outstanding early operand read");
    //Initialize thread IQ counts
    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        instList[tid].clear();
    }

    // Initialize the number of free IQ entries.
    for (auto iq : iqs) {
        iq->resetState();
    }

    // Note that in actuality, the registers corresponding to the logical
    // registers start off as ready.  However this doesn't matter for the
    // IQ as the instruction should have been correctly told if those
    // registers are ready in rename.  Thus it can all be initialized as
    // unready.
    for (int i = 0; i < numPhysRegs; ++i) {
        regScoreboard[i] = false;
    }

    for (ThreadID tid = 0; tid < MaxThreads; ++tid) {
        squashedSeqNum[tid] = 0;
    }

    for (int i = 0; i < Num_OpClasses; ++i) {
        while (!readyInsts[i].empty())
            readyInsts[i].pop();
        queueOnList[i] = false;
        readyIt[i] = listOrder.end();
    }
    nonSpecInsts.clear();
    listOrder.clear();
    deferredMemInsts.clear();
    deferredTranslationsChanged = false;
    blockedMemInsts.clear();
    retryMemInsts.clear();
    admissionWaitMemInsts.clear();
    admissionChanged = false;
    readyValueProjections.clear();
    resultAnnouncements.clear();
    stagedCandidateIndex.clear();
    stagedCandidates.clear();
    if (operandSelectionWake.scheduled())
        cpu->deschedule(operandSelectionWake);
    processingValueProjections = false;
    wbOutstanding = 0;
}

void
InstructionQueue::setActiveThreads(list<ThreadID> *at_ptr)
{
    for (auto iq : iqs) {
        iq->setActiveThreads(at_ptr);
    }
}

void
InstructionQueue::tick()
{
    scheduleReadyInsts();
    issueToExecuteQueue.advance();
}

void
InstructionQueue::setTimeBuffer(TimeBuffer<TimeStruct> *tb_ptr)
{
    timeBuffer = tb_ptr;

    fromCommit = timeBuffer->getWire(-commitToIEWDelay);
}

bool
InstructionQueue::isDrained() const
{
    bool drained = dependGraph.empty() &&
                   instsToExecute.empty() &&
                   admissionWaitMemInsts.empty() &&
                   readyValueProjections.empty() &&
                   resultAnnouncements.empty() &&
                   stagedCandidates.empty() &&
                   wbOutstanding == 0;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        drained = drained && memDepUnit[tid].isDrained();
    for (auto iq : iqs)
        drained = drained && iq->fuPool()->isDrained();

    return drained;
}

void
InstructionQueue::drainSanityCheck() const
{
    assert(dependGraph.empty());
    assert(instsToExecute.empty());
    assert(readyValueProjections.empty());
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        memDepUnit[tid].drainSanityCheck();
}

void
InstructionQueue::takeOverFrom()
{
    resetState();
    for (int i = 0; i < issueToExecuteQueue.getSize(); ++i)
        issueToExecuteQueue.advance();
}

unsigned
InstructionQueue::numFreeEntries()
{
    unsigned free_entries = 0;
    for (auto iq : iqs) {
        free_entries += iq->numFreeEntries();
    }
    return free_entries;
}

unsigned
InstructionQueue::numFreeEntries(ThreadID tid)
{
    unsigned free_entries = 0;
    for (auto iq : iqs) {
        free_entries += iq->numFreeEntries(tid);
    }
    return free_entries;
}

unsigned
InstructionQueue::numFreeEntries(const DynInstPtr &inst)
{
    unsigned free_entries = 0;
    for (auto iq : iqs) {
        if (iq->allows(inst) && iq->hasCategoryRoom(inst) &&
            acceptsFU(iq, inst))
            free_entries += iq->numFreeEntries(inst->threadNumber);
    }

    return free_entries;
}

bool
InstructionQueue::acceptsFU(IQUnit *iq, const DynInstPtr &inst) const
{
    const auto capable = [&inst](IQUnit *candidate) {
        return candidate->fuPool()->isCapable(inst);
    };
    if (capable(iq))
        return true;
    // Do not route to an incapable IQ merely because a capable IQ is full.
    // If no permitted IQ can execute the instruction, admit it so the
    // existing NoCapableFU handling can report it at execution/commit.
    return std::none_of(iqs.begin(), iqs.end(), [&](IQUnit *candidate) {
        return candidate->allows(inst) && capable(candidate);
    });
}

// Might want to do something more complex if it knows how many instructions
// will be issued this cycle.
bool
InstructionQueue::isFull()
{
    return numFreeEntries() == 0;
}

bool
InstructionQueue::isFull(ThreadID tid)
{
    return numFreeEntries(tid) == 0;
}

bool
InstructionQueue::isFull(const DynInstPtr &inst)
{
    return !hasReservation(inst) && !findIQ(inst);
}

bool
InstructionQueue::hasReservation(const DynInstPtr &inst) const
{
    for (auto iq : iqs)
        if (iq->hasReservation(inst->seqNum))
            return true;
    return false;
}

bool
InstructionQueue::canReserve(const std::vector<DynInstPtr> &batch,
                             std::vector<IQUnit *> *selection)
{
    assert(batch.size() <= MaxWidth);
    if (selection)
        selection->clear();
    struct Usage
    {
        unsigned total = 0;
        std::array<unsigned, MaxThreads> thread{};
        std::array<unsigned, IQUnit::NumCategories> categories{};
    };
    struct Group
    {
        InstSeqNum key;
        IQUnit *owner;
        unsigned categories;
    };
    std::vector<Usage> used(iqs.size());
    std::array<Group, MaxWidth> groups;
    unsigned group_count = 0;
    for (const auto &inst : batch) {
        if (inst->bypassesIQ() || hasReservation(inst)) {
            if (selection)
                selection->push_back(nullptr);
            continue;
        }
        bool found = false;
        const auto group = inst->schedulerKey();
        const auto group_end = groups.begin() + group_count;
        auto found_group = std::find_if(groups.begin(), group_end,
            [group](const Group &entry) { return entry.key == group; });
        IQUnit *owner = found_group != group_end ? found_group->owner : nullptr;
        for (auto iq : iqs)
            if (iq->hasGroup(group)) owner = iq;
        IQUnit *best = nullptr;
        unsigned best_load = 0;
        for (auto iq : iqs) {
            if (owner && iq != owner) continue;
            if (!iq->allows(inst) || !acceptsFU(iq, inst))
                continue;
            // Credits belong to the IQ object even if its parameter list
            // contains that object more than once.
            auto &usage = used[std::distance(
                iqs.begin(), std::find(iqs.begin(), iqs.end(), iq))];
            const unsigned slots = found_group != group_end ?
                0 : iq->reservationDemand(inst);
            const unsigned existing = iq->groupCategoryMask(group) |
                (found_group != group_end ? found_group->categories : 0);
            const unsigned added = IQUnit::categoryMask(inst) & ~existing;
            bool category_room = true;
            for (unsigned c = 0; c < IQUnit::NumCategories; ++c) {
                if ((added & (1u << c)) &&
                    iq->categoryFree(c) <= usage.categories[c])
                    category_room = false;
            }
            if (iq->numFreeEntries() >= usage.total + slots &&
                iq->numFreeEntries(inst->threadNumber) >=
                    usage.thread[inst->threadNumber] + slots && category_room) {
                const unsigned load = iq->numEntries() - iq->numFreeEntries() +
                    usage.total;
                if (!best || load < best_load) {
                    best = iq;
                    best_load = load;
                }
                if (insertionPolicy == IQInsertionPolicy::FirstMatch)
                    break;
            }
        }
        if (best) {
            auto &usage = used[std::distance(
                iqs.begin(), std::find(iqs.begin(), iqs.end(), best))];
            const unsigned slots = found_group != group_end ?
                0 : best->reservationDemand(inst);
            const unsigned existing = best->groupCategoryMask(group) |
                (found_group != group_end ? found_group->categories : 0);
            const unsigned added = IQUnit::categoryMask(inst) & ~existing;
            usage.total += slots;
            usage.thread[inst->threadNumber] += slots;
            for (unsigned c = 0; c < IQUnit::NumCategories; ++c)
                usage.categories[c] += !!(added & (1u << c));
            if (found_group == group_end)
                groups[group_count++] = {group, best, added};
            else {
                found_group->owner = best;
                found_group->categories |= added;
            }
            found = true;
        }
        if (!found)
            return false;
        if (selection)
            selection->push_back(best);
    }
    return true;
}

void
InstructionQueue::reserve(const std::vector<DynInstPtr> &batch,
                          const std::vector<IQUnit *> &selection)
{
    assert(batch.size() == selection.size());
    for (size_t i = 0; i < batch.size(); ++i) {
        if (selection[i])
            selection[i]->reserve(batch[i]);
    }
}

void
InstructionQueue::cancelReservation(InstSeqNum sequence)
{
    for (auto iq : iqs)
        iq->cancelReservation(sequence);
}

void
InstructionQueue::cancelReservations(ThreadID tid, InstSeqNum through)
{
    for (auto iq : iqs)
        iq->cancelReservations(tid, through);
}

void
InstructionQueue::sampleQueueOccupancy()
{
    for (unsigned i = 0; i < iqs.size(); ++i) {
        iqStats.iqOccupancyEntryCycles[i] +=
            iqs[i]->numEntries() - iqs[i]->numFreeEntries();
        ++iqStats.iqObservedCycles[i];
    }
}

void
InstructionQueue::recordAdmissionBlocked(const DynInstPtr &inst)
{
    for (unsigned i = 0; i < iqs.size(); ++i) {
        auto *iq = iqs[i];
        if (iq->allows(inst) &&
            acceptsFU(iq, inst) &&
            (!iq->hasCategoryRoom(inst) ||
             iq->numFreeEntries(inst->threadNumber) == 0))
            ++iqStats.iqAdmissionBlocked[i];
    }
}

void
InstructionQueue::recordDivideAction(const DynInstPtr &inst, unsigned iq_index)
{
    ++iqStats.instsIssued;
    ++iqStats.iqIssuedOps[iq_index];
    ++iqStats.issuedInstType[inst->threadNumber][IntDivOp];
}

std::vector<FUPool *>
InstructionQueue::allFUPools()
{
    std::vector<FUPool *> res;
    for (auto iq : iqs) {
        if (std::find(res.begin(), res.end(), iq->fuPool()) == res.end())
            res.push_back(iq->fuPool());
    }
    return res;
}

bool
InstructionQueue::hasReadyInsts()
{
    if (admissionChanged && !admissionWaitMemInsts.empty())
        return true;
    if (!listOrder.empty()) {
        return true;
    }

    for (int i = 0; i < Num_OpClasses; ++i) {
        if (!readyInsts[i].empty()) {
            return true;
        }
    }

    return false;
}

IQUnit *
InstructionQueue::findIQ(const DynInstPtr &inst)
{
    for (auto iq : iqs)
        if (iq->hasReservation(inst->seqNum))
            return iq;
    for (auto iq : iqs)
        if (iq->hasGroup(inst->schedulerKey()))
            return iq->allows(inst) && iq->hasCategoryRoom(inst) &&
                acceptsFU(iq, inst) ? iq : nullptr;

    fatal_if(insertionPolicy != IQInsertionPolicy::FirstMatch &&
             insertionPolicy != IQInsertionPolicy::LeastLoaded,
             "Unknown IQ insertion policy %d\n", (int)insertionPolicy);

    IQUnit *best_iq = nullptr;
    unsigned best_load = 0;
    for (auto iq : iqs) {
        if (iq->allows(inst) && iq->hasCategoryRoom(inst) &&
            acceptsFU(iq, inst) &&
            iq->numFreeEntries(inst->threadNumber) >= iq->reservationDemand(inst)) {
            if (insertionPolicy == IQInsertionPolicy::FirstMatch)
                return iq;
            const unsigned load = iq->numEntries() - iq->numFreeEntries();
            if (!best_iq || load < best_load) {
                best_iq = iq;
                best_load = load;
            }
        }
    }
    return best_iq;
}

IQUnit *
InstructionQueue::findOrReclaimIQ(const DynInstPtr &inst)
{
    // A suspended group must reacquire all of its categories atomically.
    // Looking only at the ready action can admit a group whose other member
    // requires a full category, causing restoreAllocation() to overcommit it.
    std::vector<DynInstPtr> restoring;
    if (!inst->stageDemand.schedulerGroup) {
        restoring.push_back(inst);
    } else {
        for (const auto &member : instList[inst->threadNumber]) {
            if (member->schedulerKey() == inst->schedulerKey() &&
                !member->isInIQ() && !member->isIssued() &&
                !member->isSquashed() && !member->bypassesIQ())
                restoring.push_back(member);
        }
    }
    panic_if(std::find(restoring.begin(), restoring.end(), inst) ==
                 restoring.end(),
             "Suspended scheduler group is missing its ready action");
    const auto findRestoreIQ = [&]() -> IQUnit * {
        IQUnit *owner = nullptr;
        for (auto *iq : iqs) {
            if (iq->hasGroup(inst->schedulerKey())) {
                owner = iq;
                break;
            }
        }
        for (auto *iq : iqs) {
            if (owner && iq != owner)
                continue;
            unsigned categories = 0;
            bool compatible = true;
            for (const auto &member : restoring) {
                if (!iq->allows(member) || !acceptsFU(iq, member)) {
                    compatible = false;
                    break;
                }
                categories |= IQUnit::categoryMask(member);
            }
            if (!compatible)
                continue;
            categories &= ~iq->groupCategoryMask(inst->schedulerKey());
            for (unsigned c = 0; c < IQUnit::NumCategories; ++c) {
                if ((categories & (1u << c)) && !iq->categoryFree(c)) {
                    compatible = false;
                    break;
                }
            }
            const unsigned demand = iq->reservationDemand(inst);
            if (compatible && iq->numFreeEntries() >= demand &&
                iq->numFreeEntries(inst->threadNumber) >= demand)
                return iq;
        }
        return nullptr;
    };

    if (auto *iq = findRestoreIQ())
        return iq;

    // A suspended action can be older than every resident entry. Younger
    // entries may depend on it, so waiting for one of them to issue can
    // deadlock. Move only a whole unissued allocation; dependencies and
    // ready-list membership remain intact and no extra credit is created.
    auto &thread_insts = instList[inst->threadNumber];
    // Keep the single-candidate path free of index construction. If more
    // candidates must be checked, build a temporary index once rather than
    // scanning every unrelated instruction for each candidate. Its pointers
    // refer to list elements, which remain in instList throughout this call.
    bool scanned_first_candidate = false;
    bool indexed_groups = false;
    std::unordered_map<InstSeqNum, std::vector<const DynInstPtr *>> groups;
    for (auto it = thread_insts.rbegin(); it != thread_insts.rend(); ++it) {
        const auto &victim = *it;
        if (!victim->isInIQ() || !victim->iqSlots() ||
            victim->isIssued() || victim->isSquashed() ||
            victim->seqNum <= inst->seqNum || !victim->iq->allows(inst) ||
            !acceptsFU(victim->iq, inst))
            continue;
        auto *owner = victim->iq;
        const auto key = victim->schedulerKey();
        std::vector<DynInstPtr> members;
        bool suspendable = true;
        const auto inspect_member = [&](const DynInstPtr &member) {
            if (member->schedulerKey() != key)
                return true;
            // Issued members normally leave the IQ immediately but remain
            // in instList until retirement. Inspect them too: their absence
            // from the resident allocation does not make the group unissued.
            if (member->firstIssue != Tick(-1)) {
                DPRINTF(IQ, "Preserving partially issued scheduler group "
                        "[key:%llu] issued member [sn:%llu] for older "
                        "action [sn:%llu].\n", key, member->seqNum,
                        inst->seqNum);
                suspendable = false;
                return false;
            }
            if (!member->isInIQ() || member->iq != owner)
                return true;
            if (member->isIssued() || member->isSquashed() ||
                member->seqNum <= inst->seqNum) {
                suspendable = false;
                return false;
            }
            members.push_back(member);
            return true;
        };
        if (!scanned_first_candidate) {
            scanned_first_candidate = true;
            for (const auto &member : thread_insts) {
                if (!inspect_member(member))
                    break;
            }
        } else {
            if (!indexed_groups) {
                groups.reserve(thread_insts.size());
                for (const auto &member : thread_insts)
                    groups[member->schedulerKey()].push_back(&member);
                indexed_groups = true;
            }
            const auto group = groups.find(key);
            assert(group != groups.end());
            for (const auto *member : group->second) {
                if (!inspect_member(*member))
                    break;
            }
        }
        // Reservations for members not yet dispatched must stay in place.
        if (!suspendable || members.size() != owner->groupMembers(key))
            continue;
        for (const auto &member : members)
            member->clearInIQ();
        DPRINTF(IQ, "Reclaimed younger scheduler allocation [sn:%llu] "
                "for older action [sn:%llu] [key:%llu] [members:%u].\n",
                victim->seqNum, inst->seqNum, key,
                static_cast<unsigned>(members.size()));
        if (auto *iq = findRestoreIQ())
            return iq;
    }
    return nullptr;
}

void
InstructionQueue::restoreAllocation(IQUnit *iq, const DynInstPtr &inst)
{
    // A reclaimed allocation was suspended as a whole. Restore all of its
    // still-unissued dispatched members together so the credit remains held
    // after the first member issues and until the last member leaves.
    const auto key = inst->schedulerKey();
    unsigned restored = 0;
    if (!inst->stageDemand.schedulerGroup) {
        iq->insert(inst);
        DPRINTF(IQ, "Restored scheduler allocation [key:%llu] [members:1] "
                "for action [sn:%llu].\n", key, inst->seqNum);
        return;
    }
    for (const auto &member : instList[inst->threadNumber]) {
        if (member->schedulerKey() != key || member->isInIQ() ||
            member->isIssued() || member->isSquashed() || member->bypassesIQ())
            continue;
        panic_if(!iq->allows(member) || !acceptsFU(iq, member),
                 "Restored scheduler group has incompatible member");
        iq->insert(member);
        ++restored;
    }
    panic_if(!inst->isInIQ(), "Restored scheduler group is missing its action");
    DPRINTF(IQ, "Restored scheduler allocation [key:%llu] [members:%u] "
            "for action [sn:%llu].\n", key, restored, inst->seqNum);
}

void
InstructionQueue::insert(const DynInstPtr &new_inst)
{
    if (new_inst->isFloating()) {
        iqIOStats.fpInstQueueWrites++;
    } else if (new_inst->isVector()) {
        iqIOStats.vecInstQueueWrites++;
    } else {
        iqIOStats.intInstQueueWrites++;
    }
    // Make sure the instruction is valid
    assert(new_inst);

    DPRINTF(IQ, "Adding instruction [sn:%llu] PC %s to the IQ.\n",
            new_inst->seqNum, new_inst->pcState());

    instList[new_inst->threadNumber].push_back(new_inst);

    auto iq = findIQ(new_inst);
    assert(iq);
    iq->insert(new_inst);

    // Look through its source registers (physical regs), and mark any
    // dependencies.
    addToDependents(new_inst);

    // Have this instruction set itself as the producer of its destination
    // register(s).
    addToProducers(new_inst);

    if (new_inst->isMemRef()) {
        memDepUnit[new_inst->threadNumber].insert(new_inst);
    } else {
        addIfReady(new_inst);
    }

    ++iqStats.instsAdded;
}

void
InstructionQueue::insertValueProjection(const DynInstPtr &inst)
{
    panic_if(!inst->valueProjection || inst->isMemRef(),
             "Invalid rename-result dependency projection");
    instList[inst->threadNumber].push_back(inst);
    addToDependents(inst);
    addToProducers(inst);
    addIfReady(inst);
    completeValueProjections();
}

void
InstructionQueue::completeValueProjections()
{
    if (processingValueProjections)
        return;
    processingValueProjections = true;
    while (!readyValueProjections.empty()) {
        auto inst = std::move(readyValueProjections.front());
        readyValueProjections.pop_front();
        if (inst->isSquashed() || inst->isSquashedInIQ())
            continue;
        // Source references retain an early forwarded producer's actual
        // value even if its ordinary PRF writeback has not happened yet.
        inst->prepareResultValues(12, curTick());
        inst->evaluateResultValues(curTick());
        panic_if(inst->getFault() != NoFault,
                 "Rename-result dependency projection faulted");
        inst->writeResultValues();
        inst->setExecuted();
        wakeDependents(inst);
        iewStage->instToCommit(inst);
        cpu->wakeCPU();
        cpu->activityThisCycle();
    }
    processingValueProjections = false;
}

void
InstructionQueue::insertNonSpec(const DynInstPtr &new_inst)
{
    // @todo: Clean up this code; can do it by setting inst as unable
    // to issue, then calling normal insert on the inst.
    if (new_inst->isFloating()) {
        iqIOStats.fpInstQueueWrites++;
    } else if (new_inst->isVector()) {
        iqIOStats.vecInstQueueWrites++;
    } else {
        iqIOStats.intInstQueueWrites++;
    }

    assert(new_inst);

    nonSpecInsts[new_inst->seqNum] = new_inst;

    DPRINTF(IQ, "Adding non-speculative instruction [sn:%llu] PC %s "
            "to the IQ.\n",
            new_inst->seqNum, new_inst->pcState());

    instList[new_inst->threadNumber].push_back(new_inst);

    auto iq = findIQ(new_inst);
    assert(iq);
    iq->insert(new_inst);

    // Have this instruction set itself as the producer of its destination
    // register(s).
    addToProducers(new_inst);

    // If it's a memory instruction, add it to the memory dependency
    // unit.
    if (new_inst->isMemRef()) {
        memDepUnit[new_inst->threadNumber].insertNonSpec(new_inst);
    }

    ++iqStats.nonSpecInstsAdded;
}

void
InstructionQueue::insertBarrier(const DynInstPtr &barr_inst)
{
    memDepUnit[barr_inst->threadNumber].insertBarrier(barr_inst);

    insertNonSpec(barr_inst);
}

DynInstPtr
InstructionQueue::getInstToExecute()
{
    assert(!instsToExecute.empty());
    DynInstPtr inst = std::move(instsToExecute.front());
    instsToExecute.pop_front();
    if (inst->isFloating()) {
        iqIOStats.fpInstQueueReads++;
    } else if (inst->isVector()) {
        iqIOStats.vecInstQueueReads++;
    } else {
        iqIOStats.intInstQueueReads++;
    }
    return inst;
}

void
InstructionQueue::addToOrderList(OpClass op_class)
{
    assert(!readyInsts[op_class].empty());

    ListOrderEntry queue_entry;

    queue_entry.queueType = op_class;

    queue_entry.oldestInst = readyInsts[op_class].top()->seqNum;

    ListOrderIt list_it = listOrder.begin();
    ListOrderIt list_end_it = listOrder.end();

    while (list_it != list_end_it) {
        if ((*list_it).oldestInst > queue_entry.oldestInst) {
            break;
        }

        list_it++;
    }

    readyIt[op_class] = listOrder.insert(list_it, queue_entry);
    queueOnList[op_class] = true;
}

void
InstructionQueue::moveToYoungerInst(ListOrderIt list_order_it)
{
    // Get iterator of next item on the list
    // Delete the original iterator
    // Determine if the next item is either the end of the list or younger
    // than the new instruction.  If so, then add in a new iterator right here.
    // If not, then move along.
    ListOrderEntry queue_entry;
    OpClass op_class = (*list_order_it).queueType;
    ListOrderIt next_it = list_order_it;

    ++next_it;

    queue_entry.queueType = op_class;
    queue_entry.oldestInst = readyInsts[op_class].top()->seqNum;

    while (next_it != listOrder.end() &&
           (*next_it).oldestInst < queue_entry.oldestInst) {
        ++next_it;
    }

    readyIt[op_class] = listOrder.insert(next_it, queue_entry);
}

void
InstructionQueue::processFUCompletion(const DynInstPtr &inst, FUPool *fu_pool,
                                      int fu_idx)
{
    DPRINTF(IQ, "Processing FU completion [sn:%llu]\n", inst->seqNum);
    assert(!cpu->switchedOut());
    // The CPU could have been sleeping until this op completed (*extremely*
    // long latency op).  Wake it if it was.  This may be overkill.
   --wbOutstanding;
    iewStage->wakeCPU();

    if (fu_pool) {
        assert(fu_idx > -1);
        fu_pool->freeUnitNextCycle(fu_idx);
    }

    // @todo: Ensure that these FU Completions happen at the beginning
    // of a cycle, otherwise they could add too many instructions to
    // the queue.
    issueToExecuteQueue.access(-1)->size++;
    instsToExecute.push_back(inst);
}

Tick
InstructionQueue::predictedLoadAt(PhysRegIdPtr reg) const
{
    const auto &producer = dependGraph.producer(reg->flatIndex());
    if (!producer || !producer->predictedLoadRequest ||
        producer->predictedLoadReadAt < curTick() ||
        producer->isSquashed() || producer->getFault() != NoFault ||
        !producer->savedRequest ||
        producer->savedRequest->mainReq().get() != producer->predictedLoadRequest)
        return MaxTick;
    return producer->predictedLoadReadAt;
}

void
InstructionQueue::notifyStagedConsumers(const DynInstPtr &producer,
                                        PhysRegIdPtr reg)
{
    dependGraph.forEachDependent(reg->flatIndex(), producer,
        [&](const DynInstPtr &consumer, RegIndex) {
            const auto *timing = consumer->staticInst->actionTiming.get();
            if (timing && timing->lastRead &&
                !consumer->isIssued() && !consumer->isSquashed())
                scheduleStagedCandidate(consumer, cpu->clockEdge(Cycles(1)));
        });
}

void
InstructionQueue::predictLoadWakeup(const DynInstPtr &inst,
                                   const RequestPtr &request)
{
    if (inst->numDestRegs() != 1 || inst->isSquashed() ||
        inst->wereResultsWoken() ||
        (inst->isMicroop() &&
         !(inst->isFirstMicroop() && inst->isLastMicroop())))
        return;

    const auto dest = inst->renamedDestIdx(0);
    if (!dest->is(IntRegClass) || dest->isAlwaysReady() || dest->isPinned())
        return;

    const auto first = cpu->clockEdge(loadWakeupPredictionCycles);
    const auto last = cpu->clockEdge(loadWakeupPredictionCycles + Cycles(1));
    inst->predictedLoadRequest = request.get();
    inst->predictedLoadReadAt = last;
    resultAnnouncements.emplace(first,
        ResultAnnouncement{inst, 0, request, last});
    notifyStagedConsumers(inst, dest);
    armOperandSelectionWake();
}

bool
InstructionQueue::canSelectEarly(const DynInstPtr &inst) const
{
    return inst->isInIQ() && !inst->isSquashed() && !inst->isIssued() &&
        !inst->isExecuted() && inst->getFault() == NoFault &&
        !inst->isMemRef() && !inst->isControl() && !inst->isNonSpeculative() &&
        !inst->fusedLeader() && !inst->fusedFollower() &&
        !inst->valueProjection && !inst->hasMultipleSourceVersions() &&
        !inst->staticInst->intDivide().bytes &&
        inst->iq->fuPool()->usesIntegerResources(inst) &&
        inst->iq->fuPool()->portMask(inst);
}

void
InstructionQueue::armOperandSelectionWake()
{
    if (resultAnnouncements.empty() && stagedCandidates.empty()) {
        if (operandSelectionWake.scheduled())
            cpu->deschedule(operandSelectionWake);
        return;
    }
    const Tick announced = resultAnnouncements.empty() ? MaxTick :
        resultAnnouncements.begin()->first;
    const Tick staged = stagedCandidates.empty() ? MaxTick :
        stagedCandidates.begin()->first;
    const Tick when = std::max(curTick(), std::min(announced, staged));
    if (!operandSelectionWake.scheduled())
        cpu->schedule(operandSelectionWake, when);
    else if (when != operandSelectionWake.when())
        cpu->reschedule(operandSelectionWake, when);
}

void
InstructionQueue::scheduleStagedCandidate(const DynInstPtr &inst, Tick when)
{
    auto found = stagedCandidateIndex.find(inst->seqNum);
    if (found != stagedCandidateIndex.end()) {
        if (found->second->first <= when)
            return;
        stagedCandidates.erase(found->second);
        stagedCandidateIndex.erase(found);
    }
    if (when != MaxTick) {
        when = std::max(when, cpu->clockEdge(Cycles(1)));
        stagedCandidateIndex.emplace(inst->seqNum,
            stagedCandidates.emplace(when, inst));
    }
    armOperandSelectionWake();
}

void
InstructionQueue::cancelStagedCandidate(const DynInstPtr &inst)
{
    const auto found = stagedCandidateIndex.find(inst->seqNum);
    if (found == stagedCandidateIndex.end())
        return;
    stagedCandidates.erase(found->second);
    stagedCandidateIndex.erase(found);
    armOperandSelectionWake();
}

void
InstructionQueue::announceFixedResults(const DynInstPtr &inst, uint64_t outputs)
{
    if (!cpu->resultForwarding || inst->isControl() || inst->isNonSpeculative())
        return;
    const Tick read_edge = cpu->clockEdge(Cycles(1));
    bool scheduled = false;
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        if (i < 64 && !(outputs & (uint64_t(1) << i))) continue;
        const Tick publish = inst->scheduledResultAt(i);
        const auto reg = inst->renamedDestIdx(i);
        if (publish != MaxTick && !reg->isAlwaysReady() && !reg->isPinned() &&
            !reg->is(MiscRegClass)) {
            notifyStagedConsumers(inst, reg);
        }
        // Announcements made during issue are visible to the next issue pass.
        if (publish == MaxTick || publish <= read_edge || reg->isAlwaysReady() ||
            reg->isPinned() || reg->is(MiscRegClass))
            continue;
        resultAnnouncements.emplace(publish - cpu->clockPeriod(),
            ResultAnnouncement{inst, i, {}});
        scheduled = true;
    }
    if (scheduled)
        armOperandSelectionWake();
}

InstructionQueue::EarlyConsumers
InstructionQueue::collectEarlyConsumers()
{
    EarlyConsumers consumers;
    const Tick now = curTick();
    const Tick read_edge = cpu->clockEdge(Cycles(1));
    while (!resultAnnouncements.empty() &&
           resultAnnouncements.begin()->first <= now) {
        auto entry = resultAnnouncements.extract(resultAnnouncements.begin());
        const auto &announcement = entry.mapped();
        const auto &producer = announcement.producer;
        const bool load = bool(announcement.loadRequest);
        if (producer->isSquashed() || producer->getFault() != NoFault ||
            (load && (now > announcement.lastSelection ||
                      producer->wereResultsWoken() || !producer->savedRequest ||
                      producer->savedRequest->mainReq() !=
                          announcement.loadRequest)))
            continue;

        const auto dest = producer->renamedDestIdx(announcement.destination);
        dependGraph.forEachDependent(dest->flatIndex(), producer,
            [&](const DynInstPtr &inst, RegIndex source) {
                if (!canSelectEarly(inst) || inst->readySrcIdx(source))
                    return;

                const auto &bindings = inst->sourceResults();
                for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
                    if (inst->readySrcIdx(i) || inst->renamedSrcIdx(i)->isAlwaysReady())
                        continue;
                    if (load) {
                        if (i != source)
                            return;
                        continue;
                    }
                    const auto *ref = i < bindings.size() ?
                        std::get_if<ResultForwarding::LiveIntegerSource>(
                            &bindings[i]) : nullptr;
                    if (!ref || ref->producer->isSquashed() ||
                        ref->producer->getFault() != NoFault ||
                        ref->producer->scheduledResultAt(ref->destination) > read_edge)
                        return;
                }

                if (load) {
                    // Prefer the load read when both hints cover a consumer.
                    auto [it, inserted] = consumers.try_emplace(inst->seqNum,
                        EarlyConsumer{inst, OperandRead::PredictedLoad, source});
                    if (!inserted && it->second.read == OperandRead::Fixed)
                        it->second = {inst, OperandRead::PredictedLoad, source};
                } else {
                    consumers.try_emplace(inst->seqNum,
                        EarlyConsumer{inst, OperandRead::Fixed});
                }
            });

        if (load && now < announcement.lastSelection) {
            entry.key() = announcement.lastSelection;
            resultAnnouncements.insert(std::move(entry));
        }
    }
    return consumers;
}

bool
InstructionQueue::completeOperandRead(const DynInstPtr &inst,
                                      unsigned port)
{
    assert(inst->operandReadPending);
    inst->operandReadPending = false;
    panic_if(!pendingEarlyReads, "Completing an untracked early operand read");
    --pendingEarlyReads;
    if (inst->isSquashed()) {
        // The ROB can mark this operation before the IQ sees the squash.
        // Leave it eligible for source-edge removal when that signal arrives.
        if (!inst->isSquashedInIQ())
            inst->clearIssued();
        --wbOutstanding;
        return false;
    }
    if (!inst->readyToIssue() ||
        cpu->resultForwarding->availableAt(inst, port) > curTick()) {
        --wbOutstanding;
        inst->clearIssued();
        addIfReady(inst);
        cpu->wakeCPU();
        return false;
    }
    inst->clearInIQ();
    return true;
}

// @todo: Figure out a better way to remove the squashed items from the
// lists.  Checking the top item of each list to see if it's squashed
// wastes time and forces jumps.
void
InstructionQueue::scheduleReadyInsts()
{
    while (!stagedCandidates.empty() &&
           stagedCandidates.begin()->first <= curTick()) {
        auto it = stagedCandidates.begin();
        const auto inst = it->second;
        stagedCandidateIndex.erase(inst->seqNum);
        stagedCandidates.erase(it);
        if (!inst->isSquashed() && !inst->isIssued())
            addIfReady(inst);
    }
    auto predictions = collectEarlyConsumers();
    armOperandSelectionWake();
    if (listOrder.empty() && !deferredTranslationsChanged &&
        retryMemInsts.empty() && predictions.empty() &&
        (!admissionChanged || admissionWaitMemInsts.empty())) {
        iqStats.numIssuedDist.sample(0);
        return;
    }

    if (cpu->resultForwarding)
        cpu->resultForwarding->beginIssuePass();
    DPRINTF(IQ, "Attempting to schedule ready instructions from "
            "the IQ.\n");

    IssueStruct *i2e_info = issueToExecuteQueue.access(0);
    bool resumed_memory = false;

    // These records are already owned by the LSQ. A real replay acquires a
    // fresh scheduler entry; waiting for the response to an accepted request
    // never keeps the original entry occupied.
    const auto waiting = admissionChanged ? admissionWaitMemInsts.size() : 0;
    admissionChanged = false;
    for (size_t i = 0; i < waiting; ++i) {
        auto inst = admissionWaitMemInsts.front();
        admissionWaitMemInsts.pop_front();
        addReadyMemInst(inst);
    }

    for (auto it = deferredMemInsts.begin();
         deferredTranslationsChanged && it != deferredMemInsts.end();) {
        if (!(*it)->translationCompleted() && !(*it)->isSquashed()) {
            ++it;
            continue;
        }
        auto mem_inst = std::move(*it);
        it = deferredMemInsts.erase(it);
        mem_inst->waitingForDataTranslation = false;
        if (mem_inst->isSquashed())
            continue;
        // Translation completed for an address action already accepted by
        // the LSU. Resume that existing request, including translation faults,
        // without requiring a second scheduler entry or AGU grant. Requiring
        // RS admission here can deadlock an older store behind younger work
        // waiting for its following fence. Real memory replays still enter
        // through addReadyMemInst and acquire a fresh scheduler entry.
        mem_inst->setIssued();
        ++i2e_info->size;
        instsToExecute.push_back(mem_inst);
        resumed_memory = true;
        DPRINTF(IQ, "Resuming memory instruction after translation "
                "[sn:%llu] PC %s.\n", mem_inst->seqNum, mem_inst->pcState());
    }
    deferredTranslationsChanged = false;

    // See if any cache blocked instructions are able to be executed
    DynInstPtr mem_inst;
    while ((mem_inst = getBlockedMemInstToExecute())) {
        if (mem_inst->isSquashed())
            continue;
        // The address/port action succeeded before this packet was rejected
        // by the memory interface. Resume its LSQ request without another RS
        // reservation or AGU grant. Real replays use addReadyMemInst instead.
        mem_inst->setIssued();
        ++i2e_info->size;
        instsToExecute.push_back(mem_inst);
        resumed_memory = true;
    }

    // Have iterator to head of the list
    // While I haven't exceeded bandwidth or reached the end of the list,
    // Try to get a FU that can do what this op needs.
    // If successful, change the oldestInst to the new top of the list, put
    // the queue in the proper place in the list.
    // Increment the iterator.
    // This will avoid trying to schedule a certain op class if there are no
    // FUs that handle it.
    int total_issued = 0;
    resourceDeferred.clear();
    ListOrderIt order_it = listOrder.begin();
    ListOrderIt order_end_it = listOrder.end();
    auto predicted_it = predictions.begin();

    while (predicted_it != predictions.end() || order_it != order_end_it) {
        if (predicted_it != predictions.end() && (order_it == order_end_it ||
            predicted_it->first < order_it->oldestInst)) {
            const auto &[inst, read, source] = (predicted_it++)->second;
            const unsigned slots = inst->issueSlots();
            auto *iq = inst->iq;
            const auto index = iq->getStatsIndex();
            if (inst->isInIQ() && !inst->isIssued() &&
                total_issued + slots <= totalWidth &&
                iq->fuPool()->issueInteger(cpu, inst, this, index, read, source)) {
                ++pendingEarlyReads;
                inst->operandReadPending = true;
                inst->setIssued();
                if (inst->firstIssue == -1)
                    inst->firstIssue = curTick();
#if TRACING_ON
                inst->issueTick = curTick() - inst->fetchTick;
#endif
                ++wbOutstanding;
                total_issued += slots;
                iqStats.instsIssued += slots;
                iqStats.iqIssuedOps[index] += slots;
                ++iqStats.issuedInstType[inst->threadNumber][inst->opClass()];
                ++iqIOStats.intAluAccesses;
            }
            continue;
        }
        OpClass op_class = (*order_it).queueType;

        assert(!readyInsts[op_class].empty());

        DynInstPtr issuing_inst = readyInsts[op_class].top();

        if (issuing_inst->isFloating()) {
            iqIOStats.fpInstQueueReads++;
        } else if (issuing_inst->isVector()) {
            iqIOStats.vecInstQueueReads++;
        } else {
            iqIOStats.intInstQueueReads++;
        }

        assert(issuing_inst->seqNum == (*order_it).oldestInst);

        if (issuing_inst->isSquashed() || issuing_inst->isIssued()) {
            readyInsts[op_class].pop();

            if (!readyInsts[op_class].empty()) {
                moveToYoungerInst(order_it);
            } else {
                readyIt[op_class] = listOrder.end();
                queueOnList[op_class] = false;
            }

            listOrder.erase(order_it++);

            if (issuing_inst->isSquashed()) ++iqStats.squashedInstsIssued;

            continue;
        }

        // A suspended younger allocation keeps its dependency and ready-list
        // state, but must reacquire its bounded scheduler credit before issue.
        if (!issuing_inst->isInIQ()) {
            auto *replacement = findOrReclaimIQ(issuing_inst);
            if (!replacement) {
                resourceDeferred.push_back(issuing_inst);
                readyInsts[op_class].pop();
                if (!readyInsts[op_class].empty())
                    moveToYoungerInst(order_it);
                else {
                    readyIt[op_class] = listOrder.end();
                    queueOnList[op_class] = false;
                }
                listOrder.erase(order_it++);
                continue;
            }
            restoreAllocation(replacement, issuing_inst);
        }

        // Functional followers of a jointly executed fused operation do not
        // acquire another execution port. They may finish even when all real
        // port grants for this cycle have been used.
        if (total_issued + issuing_inst->issueSlots() > totalWidth) {
            resourceDeferred.push_back(issuing_inst);
            readyInsts[op_class].pop();
            if (!readyInsts[op_class].empty())
                moveToYoungerInst(order_it);
            else {
                readyIt[op_class] = listOrder.end();
                queueOnList[op_class] = false;
            }
            listOrder.erase(order_it++);
            continue;
        }

        int idx = FUPool::NoNeedFU;
        unsigned action_grants = 0;
        Cycles op_latency = Cycles(1);
        ThreadID tid = issuing_inst->threadNumber;

        IQUnit *iq = issuing_inst->iq;
        assert(iq);
        auto fu_pool = iq->fuPool();
        const bool timed = issuing_inst->staticInst->actionTiming &&
            !issuing_inst->fusedLeader() && !issuing_inst->fusedFollower();
        const bool managed = fu_pool->usesIntegerResources(issuing_inst);
        const bool needs_unit = fu_pool->needsUnit(issuing_inst);
        if (iqs.size() == 1 && !managed && !timed &&
            !fu_pool->fpDividerReady(issuing_inst, cpu->curCycle())) {
            // In the shared scheduler every younger member has the same
            // unavailable divider candidates.
            // Keep the ordered queue intact instead of removing and reinserting
            // the whole independent window for an identical refusal this cycle.
            ++order_it;
            continue;
        }
        bool path_blocked = false;
        if (!managed && cpu->resultForwarding &&
            (!needs_unit || issuing_inst->repFunctional())) {
            auto pathAvailable = [this](const DynInstPtr &inst) {
                const Tick ready = cpu->resultForwarding->availableAt(inst, 12);
                if (ready > curTick() && ready != std::numeric_limits<Tick>::max())
                    cpu->resultForwarding->defer(inst, ready);
                else if (ready <= curTick())
                    cpu->resultForwarding->clearWait(inst);
                return ready <= curTick();
            };
            path_blocked = !pathAvailable(issuing_inst);
        }
        if (managed) {
            if (fu_pool->issueInteger(cpu, issuing_inst, this,
                                      iq->getStatsIndex())) {
                ++wbOutstanding;
                idx = FUPool::NoNeedFU;
            } else {
                idx = FUPool::NoFreeFU;
            }
            iqIOStats.intAluAccesses++;
        }
        if (timed) {
            const auto &named = issuing_inst->staticInst->actionTiming->named;
            if (named.empty()) {
                idx = fu_pool->grantAction(cpu, issuing_inst, *this);
                if (idx >= 0)
                    cpu->recordExecutionAction(issuing_inst, idx);
            } else {
                idx = FUPool::NoFreeFU;
                auto *action = static_cast<ActionEvent *>(issuing_inst->executionActionEvent);
                const auto &grants = issuing_inst->staticInst->actionTiming->grants;
                for (unsigned g = 0; g < grants.size() &&
                     total_issued + (action_grants + 1) * issuing_inst->issueSlots() <= totalWidth; ++g) {
                    if (action && action->hasGrant(g)) continue;
                    const int chosen = fu_pool->grantAction(cpu, issuing_inst,
                                                           *this, g);
                    if (chosen == FUPool::NoFreeFU) continue;
                    if (!action) {
                        ++wbOutstanding;
                        action = new ActionEvent(*this, issuing_inst, chosen);
                        issuing_inst->executionActionEvent = action;
                    }
                    action->grant(g, chosen);
                    ++action_grants;
                    idx = chosen;
                }
            }
        }
        if (needs_unit && !managed && !timed && !path_blocked &&
            !issuing_inst->repFunctional()) {
            idx = fu_pool->getUnit(cpu, issuing_inst, cpu->curCycle(), op_latency,
                                   issuing_inst->isStore() &&
                                   !issuing_inst->isStoreAddress(),
                                   issuing_inst->isControl() && op_class == IntAluOp);
            if (issuing_inst->isFloating()) {
                iqIOStats.fpAluAccesses++;
            } else if (issuing_inst->isVector()) {
                iqIOStats.vecAluAccesses++;
            } else {
                iqIOStats.intAluAccesses++;
            }
        }

        if (path_blocked)
            idx = FUPool::NoFreeFU;

        Cycles evaluation_latency = op_latency;
        if (!managed && !timed && idx >= 0 && cpu->resultForwarding) {
            cpu->resultForwarding->dispatched(issuing_inst, idx, op_latency);
            if (issuing_inst->staticInst->usesFpAddService() &&
                op_latency == Cycles(3)) {
                // Fast Adder's value exists after two cycles; the ordinary
                // completion path remains three. Consumer port admission
                // applies Table 2-5 to the nominal three-cycle result.
                evaluation_latency = Cycles(2);
                issuing_inst->completionNotBefore = cpu->clockEdge(op_latency);
            }
        }

        // If we have an instruction that doesn't require a FU, or a
        // valid FU, then schedule for execution.
        if (idx > FUPool::NoFreeFU || idx == FUPool::NoNeedFU ||
            idx == FUPool::NoCapableFU) {
            if (timed) {
                issuing_inst->actionNeedsActualInputs = false;
                cancelStagedCandidate(issuing_inst);
            }
            if (timed) {
                if (issuing_inst->staticInst->actionTiming->named.empty()) {
                    ++wbOutstanding;
                    auto *action = new ActionEvent(*this, issuing_inst, idx);
                    issuing_inst->executionActionEvent = action;
                    cpu->schedule(action, curTick());
                }
            } else if (managed) {
                // The execution family owns evaluation and completion.
            } else if (evaluation_latency == Cycles(1)) {
                i2e_info->size++;
                instsToExecute.push_back(issuing_inst);

                // Add the FU onto the list of FU's to be freed next
                // cycle if we used one.
                if (idx >= 0)
                    fu_pool->freeUnitNextCycle(idx);

                // CPU has no capable FU for the instruction
                // but this may be OK if the instruction gets
                // squashed. Remember this and give IEW
                // the opportunity to trigger a fault
                // if the instruction is unsupported.
                // Otherwise, commit will panic.
                if (idx == FUPool::NoCapableFU) {
                  issuing_inst->setNoCapableFU();
                }
            } else {
                assert(idx != FUPool::NoCapableFU);
                const bool pipelined = fu_pool->isPipelined(issuing_inst);
                // Generate completion event for the FU
                ++wbOutstanding;
                auto execution =
                    new FUCompletion(issuing_inst, fu_pool, idx, this);

                cpu->schedule(execution,
                              cpu->clockEdge(Cycles(evaluation_latency - 1)));

                if (!pipelined) {
                    // If FU isn't pipelined, then it must be freed
                    // upon the execution completing.
                    execution->setFreeFU();
                } else {
                    // Add the FU onto the list of FU's to be freed next cycle.
                    fu_pool->freeUnitNextCycle(idx);
                }
            }

            DPRINTF(IQ, "Thread %i: Issuing instruction PC %s "
                    "[sn:%llu]\n",
                    tid, issuing_inst->pcState(),
                    issuing_inst->seqNum);

            readyInsts[op_class].pop();

            if (!readyInsts[op_class].empty()) {
                moveToYoungerInst(order_it);
            } else {
                readyIt[op_class] = listOrder.end();
                queueOnList[op_class] = false;
            }

            const bool partial_action = timed &&
                !issuing_inst->staticInst->actionTiming->named.empty() &&
                !static_cast<ActionEvent *>(issuing_inst->executionActionEvent)->allGranted();
            if (!partial_action) issuing_inst->setIssued();
            const unsigned issued_slots = issuing_inst->issueSlots() *
                (action_grants ? action_grants : 1);
            total_issued += issued_slots;
            iqStats.instsIssued += issued_slots;
            iqStats.iqIssuedOps[iq->getStatsIndex()] +=
                issued_slots;

#if TRACING_ON
            issuing_inst->issueTick = curTick() - issuing_inst->fetchTick;
#endif

            if (issuing_inst->firstIssue == -1)
                issuing_inst->firstIssue = curTick();

            if (!issuing_inst->divisionManaged && !partial_action) {
                const auto key = issuing_inst->schedulerKey();
                issuing_inst->clearInIQ();
                if (iq->hasGroup(key)) {
                    DPRINTF(IQ, "Scheduler group [key:%llu] retains "
                            "[members:%u] after issue [sn:%llu].\n", key,
                            iq->groupMembers(key), issuing_inst->seqNum);
                }
            }
            if (issuing_inst->isMemRef()) {
                memDepUnit[tid].issue(issuing_inst);
            }

            listOrder.erase(order_it++);
            if (partial_action) resourceDeferred.push_back(issuing_inst);
            iqStats.issuedInstType[tid][op_class] += action_grants ? action_grants : 1;
        } else {
            assert(idx == FUPool::NoFreeFU);
            iqStats.statFuBusy[op_class]++;
            iqStats.fuBusy[tid]++;
            resourceDeferred.push_back(issuing_inst);
            readyInsts[op_class].pop();
            if (!readyInsts[op_class].empty())
                moveToYoungerInst(order_it);
            else {
                readyIt[op_class] = listOrder.end();
                queueOnList[op_class] = false;
            }
            listOrder.erase(order_it++);
        }
    }

    for (const auto &inst : resourceDeferred) {
        inst->actionInReadyQueue = false;
        // These operations were already selected from a ready queue. Memory
        // readiness is owned by MemDepUnit, which can leave CanIssue clear
        // after resolving its dependencies. Rechecking readyToIssue() would
        // silently lose such a memory operation on a busy port or a full
        // issue cycle. Restore it with its existing scheduler reservation.
        if (inst->isMemRef())
            addReadyMemInst(inst);
        else
            addIfReady(inst);
    }
    iqStats.numIssuedDist.sample(total_issued);

    // If we issued any instructions, tell the CPU we had activity.
    if (total_issued || i2e_info->size || resumed_memory || !retryMemInsts.empty() ||
        (admissionChanged && !admissionWaitMemInsts.empty())) {
        cpu->activityThisCycle();
    } else {
        DPRINTF(IQ, "Not able to schedule any instructions.\n");
    }
    if (cpu->resultForwarding)
        cpu->resultForwarding->endIssuePass();
    resourceDeferred.clear();
}

void
InstructionQueue::scheduleNonSpec(const InstSeqNum &inst)
{
    DPRINTF(IQ, "Marking nonspeculative instruction [sn:%llu] as ready "
            "to execute.\n", inst);

    NonSpecMapIt inst_it = nonSpecInsts.find(inst);

    assert(inst_it != nonSpecInsts.end());

    ThreadID tid = (*inst_it).second->threadNumber;

    (*inst_it).second->setAtCommit();

    (*inst_it).second->setCanIssue();

    if (!(*inst_it).second->isMemRef()) {
        addIfReady((*inst_it).second);
    } else {
        memDepUnit[tid].nonSpecInstReady((*inst_it).second);
    }

    (*inst_it).second = NULL;

    nonSpecInsts.erase(inst_it);
}

InstSeqNum
InstructionQueue::oldestReadyDemandLoad(ThreadID tid) const
{
    InstSeqNum oldest = std::numeric_limits<InstSeqNum>::max();
    const auto consider = [&](const DynInstPtr &inst) {
        if (inst->threadNumber == tid && !inst->isSquashed() &&
            inst->isLoad() && !inst->isDataPrefetch() &&
            !inst->isAtomic() && !inst->isNonSpeculative())
            oldest = std::min(oldest, inst->seqNum);
    };
    // Each operation-class head is already dependency-ready. CanIssue alone
    // is not the memory scheduler's readiness contract.
    for (const auto &queue : readyInsts)
        if (!queue.empty())
            consider(queue.top());
    for (const auto &inst : retryMemInsts)
        consider(inst);
    for (const auto &inst : blockedMemInsts)
        consider(inst);
    return oldest;
}

void
InstructionQueue::commit(const InstSeqNum &inst, ThreadID tid)
{
    DPRINTF(IQ, "[tid:%i] Committing instructions older than [sn:%llu]\n",
            tid,inst);

    ListIt iq_it = instList[tid].begin();

    while (iq_it != instList[tid].end() &&
           (*iq_it)->seqNum <= inst) {
        admissionChanged |= !admissionWaitMemInsts.empty();
        ++iq_it;
        instList[tid].pop_front();
    }
}

int
InstructionQueue::wakeDependents(PhysRegIdPtr dest_reg)
{
    int dependents = 0;

    // Serializing fixed-mapping registers do not use the IQ dependency
    // graph.
    if (dest_reg->isAlwaysReady()) {
        DPRINTF(IQ, "Reg %d [%s] is part of a fix mapping, skipping\n",
                dest_reg->index(), dest_reg->className());
        return dependents;
    }

    DPRINTF(IQ, "Waking any dependents on register %i (%s).\n",
            dest_reg->index(), dest_reg->className());

    // Go through the dependency chain, marking the registers as ready within
    // the waiting instructions.
    RegIndex src_index = 0;
    DynInstPtr dep_inst = dependGraph.pop(dest_reg->flatIndex(), src_index);

    while (dep_inst) {
        DPRINTF(IQ, "Waking up a dependent instruction, [sn:%llu] PC %s.\n",
                dep_inst->seqNum, dep_inst->pcState());

        if (dep_inst->sourceSegments(src_index).empty())
            dep_inst->markSrcRegReady(src_index);
        else
            dep_inst->markSegmentSourceReady(src_index, dest_reg);

        addIfReady(dep_inst);

        dep_inst = dependGraph.pop(dest_reg->flatIndex(), src_index);

        ++dependents;
    }

    // Reset the head node now that all of its dependents have been woken up.
    assert(dependGraph.empty(dest_reg->flatIndex()));
    dependGraph.clearInst(dest_reg->flatIndex());

    // Mark the scoreboard as having that register ready.
    regScoreboard[dest_reg->flatIndex()] = true;

    return dependents;
}

int
InstructionQueue::wakeDependents(const DynInstPtr &completed_inst,
                                bool complete_memory)
{
    int dependents = 0;
    DPRINTF(IQ, "Waking dependents of completed instruction.\n");

    assert(!completed_inst->isSquashed());

    // Tell the memory dependence unit to wake any dependents on this
    // instruction if it is a memory instruction.  Also complete the memory
    // instruction at this point since we know it executed without issues.
    ThreadID tid = completed_inst->threadNumber;
    if (complete_memory && completed_inst->isMemRef() &&
        !completed_inst->memOpDone()) {
        memDepUnit[tid].completeInst(completed_inst);

        DPRINTF(IQ, "Completing mem instruction PC: %s [sn:%llu]\n",
                completed_inst->pcState(), completed_inst->seqNum);

        if (completed_inst->isInIQ())
            completed_inst->clearInIQ();
        completed_inst->memOpDone(true);
    } else if (complete_memory && !completed_inst->wereResultsWoken() &&
               (completed_inst->isReadBarrier() ||
                completed_inst->isWriteBarrier())) {
        // Completes a non mem ref barrier
        memDepUnit[tid].completeInst(completed_inst);
    }

    // Speculative value forwarding may already have woken the register graph.
    // It does not complete the LSQ/memory-dependence lifecycle above.
    if (completed_inst->wereResultsWoken())
        return 0;

    if (completed_inst->isFloating())
        iqIOStats.fpInstQueueWakeupAccesses++;
    else if (completed_inst->isVector())
        iqIOStats.vecInstQueueWakeupAccesses++;
    else
        iqIOStats.intInstQueueWakeupAccesses++;
    completed_inst->lastWakeDependents = curTick();

    for (int dest_reg_idx = 0;
         dest_reg_idx < completed_inst->numDestRegs();
         dest_reg_idx++)
    {
        if (completed_inst->divisionManaged &&
            (!completed_inst->hasResultValue(dest_reg_idx) ||
             completed_inst->divideResultWoken(dest_reg_idx)))
            continue;
        PhysRegIdPtr dest_reg =
            completed_inst->renamedDestIdx(dest_reg_idx);

        // Misc register writes become visible at commit, so their dependents
        // are woken by the commit-time path.
        if (dest_reg->is(MiscRegClass)) {
            continue;
        }

        // Serializing fixed-mapping registers do not use the IQ dependency
        // graph or pinned-write accounting.
        if (dest_reg->isAlwaysReady()) {
            DPRINTF(IQ, "Reg %d [%s] is part of a fix mapping, skipping\n",
                    dest_reg->index(), dest_reg->className());
            continue;
        }

        // Avoid waking up dependents if the register is pinned.
        dest_reg->decrNumPinnedWritesToComplete();
        if (dest_reg->isPinned()) {
            completed_inst->setPinnedRegsWritten();
        }

        if (dest_reg->getNumPinnedWritesToComplete() != 0) {
            DPRINTF(IQ, "Reg %d [%s] is pinned, skipping\n",
                    dest_reg->index(), dest_reg->className());
            continue;
        }

        dependents += wakeDependents(dest_reg);
        dest_reg->recordValueReady(curTick());
        if (completed_inst->divisionManaged)
            completed_inst->markDivideResultWoken(dest_reg_idx);
    }
    if (!completed_inst->wasEvaluatedByResource() && cpu->resultForwarding)
        cpu->resultForwarding->release(completed_inst);
    if (!completed_inst->divisionManaged || completed_inst->allDivideResultsWoken())
        completed_inst->setResultsWoken();
    completeValueProjections();
    return dependents;
}

void
InstructionQueue::addReadyMemInst(const DynInstPtr &ready_inst)
{
    if (ready_inst->isSquashed())
        return;
    if (!ready_inst->isInIQ()) {
        auto *iq = findOrReclaimIQ(ready_inst);
        if (!iq) {
            if (std::find(admissionWaitMemInsts.begin(),
                          admissionWaitMemInsts.end(), ready_inst) ==
                admissionWaitMemInsts.end())
                admissionWaitMemInsts.push_back(ready_inst);
            return;
        }
        restoreAllocation(iq, ready_inst);
    }
    OpClass op_class = ready_inst->opClass();

    assert(op_class < Num_OpClasses);

    readyInsts[op_class].push(ready_inst);

    // Will need to reorder the list if either a queue is not on the list,
    // or it has an older instruction than last time.
    if (!queueOnList[op_class]) {
        addToOrderList(op_class);
    } else if (readyInsts[op_class].top()->seqNum  <
               (*readyIt[op_class]).oldestInst) {
        listOrder.erase(readyIt[op_class]);
        addToOrderList(op_class);
    }

    DPRINTF(IQ, "Instruction is ready to issue, putting it onto "
            "the ready list, PC %s opclass:%i [sn:%llu].\n",
            ready_inst->pcState(), op_class, ready_inst->seqNum);
}

void
InstructionQueue::rescheduleMemInst(const DynInstPtr &resched_inst)
{
    DPRINTF(IQ, "Rescheduling mem inst [sn:%llu]\n", resched_inst->seqNum);

    // Reset DTB translation state
    resched_inst->translationStarted(false);
    resched_inst->translationCompleted(false);

    resched_inst->clearCanIssue();
    memDepUnit[resched_inst->threadNumber].reschedule(resched_inst);
}

void
InstructionQueue::replayMemInst(const DynInstPtr &replay_inst)
{
    memDepUnit[replay_inst->threadNumber].replay();
}

bool
InstructionQueue::replayOneMemInst(const DynInstPtr &replay_inst)
{
    return memDepUnit[replay_inst->threadNumber].replayOne(replay_inst);
}

void
InstructionQueue::deferMemInst(const DynInstPtr &deferred_inst)
{
    deferred_inst->waitingForDataTranslation = true;
    deferredMemInsts.push_back(deferred_inst);
}

void
InstructionQueue::translationComplete(const DynInstPtr &inst)
{
    if (!inst->waitingForDataTranslation)
        return;
    deferredTranslationsChanged = true;
    cpu->wakeCPU();
}

void
InstructionQueue::blockMemInst(const DynInstPtr &blocked_inst)
{
    blocked_inst->clearIssued();
    blocked_inst->clearCanIssue();
    blockedMemInsts.push_back(blocked_inst);
    DPRINTF(IQ, "Memory inst [sn:%llu] PC %s is blocked, will be "
            "reissued later\n", blocked_inst->seqNum,
            blocked_inst->pcState());
}

void
InstructionQueue::retryMemInst(const DynInstPtr &retry_inst)
{
    retryMemInsts.push_back(retry_inst);
}

void
InstructionQueue::cacheUnblocked()
{
    DPRINTF(IQ, "Cache is unblocked, rescheduling blocked memory "
            "instructions\n");
    retryMemInsts.splice(retryMemInsts.end(), blockedMemInsts);
    // Get the CPU ticking again
    cpu->wakeCPU();
}

DynInstPtr
InstructionQueue::getBlockedMemInstToExecute()
{
    if (retryMemInsts.empty()) {
        return nullptr;
    } else {
        DynInstPtr mem_inst = std::move(retryMemInsts.front());
        retryMemInsts.pop_front();
        return mem_inst;
    }
}

void
InstructionQueue::violation(const DynInstPtr &store,
        const DynInstPtr &faulting_load)
{
    iqIOStats.intInstQueueWrites++;
    memDepUnit[store->threadNumber].violation(store, faulting_load);
}

unsigned
InstructionQueue::getCount(ThreadID tid) const
{
    unsigned count = 0;
    for (auto iq : iqs) {
        count += iq->getCount(tid);
    }
    return count;
}

unsigned
InstructionQueue::getResidentCount(ThreadID tid) const
{
    unsigned count = 0;
    for (auto iq : iqs) count += iq->getResidentCount(tid);
    return count;
}

void
InstructionQueue::squash(ThreadID tid)
{
    DPRINTF(IQ, "[tid:%i] Starting to squash instructions in "
            "the IQ.\n", tid);

    // Read instruction sequence number of last instruction out of the
    // time buffer.
    squashedSeqNum[tid] = fromCommit->commitInfo[tid].doneSeqNum;

    for (auto it = resultAnnouncements.begin(); it != resultAnnouncements.end();) {
        const auto &producer = it->second.producer;
        if (producer->threadNumber == tid && producer->seqNum > squashedSeqNum[tid])
            it = resultAnnouncements.erase(it);
        else
            ++it;
    }
    for (auto it = stagedCandidates.begin(); it != stagedCandidates.end();) {
        const auto &inst = it->second;
        if (inst->threadNumber == tid && inst->seqNum > squashedSeqNum[tid]) {
            stagedCandidateIndex.erase(inst->seqNum);
            it = stagedCandidates.erase(it);
        } else {
            ++it;
        }
    }
    armOperandSelectionWake();
    cancelReservations(tid, squashedSeqNum[tid]);

    doSquash(tid);
    admissionChanged |= !admissionWaitMemInsts.empty();
    deferredTranslationsChanged |= !deferredMemInsts.empty();

    // Also tell the memory dependence unit to squash.
    memDepUnit[tid].squash(squashedSeqNum[tid], tid);
}

void
InstructionQueue::doSquash(ThreadID tid)
{
    if (instList[tid].empty())
        return;
    // Start at the tail.
    ListIt squash_it = instList[tid].end();
    --squash_it;

    DPRINTF(IQ, "[tid:%i] Squashing until sequence number %i!\n",
            tid, squashedSeqNum[tid]);

    // Squash any instructions younger than the squashed sequence number
    // given.
    while (squash_it != instList[tid].end() &&
           (*squash_it)->seqNum > squashedSeqNum[tid]) {

        DynInstPtr squashed_inst = (*squash_it);
        if (squashed_inst->isFloating()) {
            iqIOStats.fpInstQueueWrites++;
        } else if (squashed_inst->isVector()) {
            iqIOStats.vecInstQueueWrites++;
        } else {
            iqIOStats.intInstQueueWrites++;
        }

        // Only handle the instruction if it actually is in the IQ and
        // hasn't already been squashed in the IQ.
        if (squashed_inst->threadNumber != tid ||
            squashed_inst->isSquashedInIQ()) {
            squash_it = squash_it == instList[tid].begin() ?
                instList[tid].end() : std::prev(squash_it);
            continue;
        }
        if (cpu->resultForwarding && !squashed_inst->isIssued())
            cpu->resultForwarding->release(squashed_inst);

        if ((squashed_inst->staticInst->actionTiming ||
             squashed_inst->fpDividerAdmitted) &&
            (squashed_inst->isIssued() || squashed_inst->executionActionEvent)) {
            for (auto iq : iqs)
                iq->fuPool()->cancelAction(squashed_inst);
            if (auto *event = squashed_inst->executionActionEvent) {
                if (!squashed_inst->fpDividerAdmitted)
                    static_cast<ActionEvent *>(event)->discard();
                if (event->scheduled())
                    cpu->deschedule(event);
                else
                    delete event;
                squashed_inst->executionActionEvent = nullptr;
                if (squashed_inst->fpDividerAdmitted) {
                    cpu->dividerStats.finish(true);
                } else {
                    --wbOutstanding;
                }
            }
        }
        if (!squashed_inst->isIssued() || squashed_inst->divisionManaged ||
            squashed_inst->operandReadPending ||
            (squashed_inst->staticInst->actionTiming &&
             !squashed_inst->readyToIssue()) ||
            (squashed_inst->isMemRef() &&
             !squashed_inst->memOpDone())) {

            DPRINTF(IQ, "[tid:%i] Instruction [sn:%llu] PC %s squashed.\n",
                    tid, squashed_inst->seqNum, squashed_inst->pcState());

            bool is_acq_rel = squashed_inst->isFullMemBarrier() &&
                         (squashed_inst->isLoad() ||
                          (squashed_inst->isStore() &&
                             !squashed_inst->isStoreConditional()));

            // Remove the instruction from the dependency list.
            if (is_acq_rel ||
                (!squashed_inst->isNonSpeculative() &&
                 !squashed_inst->isStoreConditional() &&
                 !squashed_inst->isAtomic() &&
                 !squashed_inst->isReadBarrier() &&
                 !squashed_inst->isWriteBarrier())) {

                for (int src_reg_idx = 0;
                     src_reg_idx < squashed_inst->numSrcRegs();
                     src_reg_idx++)
                {
                    const auto &segments = squashed_inst->sourceSegments(src_reg_idx);
                    if (!segments.empty()) {
                        for (const auto &part : segments)
                            if (!part.ready && !part.reg->isAlwaysReady())
                                dependGraph.remove(part.reg->flatIndex(),
                                                   squashed_inst, src_reg_idx);
                        ++iqStats.squashedOperandsExamined;
                        continue;
                    }
                    PhysRegIdPtr src_reg = squashed_inst->renamedSrcIdx(src_reg_idx);

                    // Only remove it from the dependency graph if it
                    // was placed there in the first place.

                    // Instead of doing a linked list traversal, we
                    // can just remove these squashed instructions
                    // either at issue time, or when the register is
                    // overwritten.  The only downside to this is it
                    // leaves more room for error.

                    if (!squashed_inst->readySrcIdx(src_reg_idx) &&
                        !src_reg->isAlwaysReady()) {
                        dependGraph.remove(src_reg->flatIndex(),
                                           squashed_inst, src_reg_idx);
                    }

                    ++iqStats.squashedOperandsExamined;
                }

            } else if (!squashed_inst->isStoreConditional() ||
                       !squashed_inst->isCompleted()) {
                NonSpecMapIt ns_inst_it =
                    nonSpecInsts.find(squashed_inst->seqNum);

                // we remove non-speculative instructions from
                // nonSpecInsts already when they are ready, and so we
                // cannot always expect to find them
                if (ns_inst_it == nonSpecInsts.end()) {
                    // Non-speculative instructions may already have been
                    // removed from nonSpecInsts after commit releases
                    // them for execution -- a barrier still at the ROB
                    // head is the common case. Memory references may
                    // also have been removed after becoming ready.
                    assert(squashed_inst->getFault() != NoFault ||
                           squashed_inst->isMemRef() ||
                           squashed_inst->isAtCommit());
                } else {

                    (*ns_inst_it).second = NULL;

                    nonSpecInsts.erase(ns_inst_it);

                    ++iqStats.squashedNonSpecRemoved;
                }
            }

            // Might want to also clear out the head of the dependency graph.

            // Mark it as squashed within the IQ.
            squashed_inst->setSquashedInIQ();

            // @todo: Remove this hack where several statuses are set so the
            // inst will flow through the rest of the pipeline.
            squashed_inst->setIssued();
            squashed_inst->setCanCommit();
            if (squashed_inst->isInIQ())
                squashed_inst->clearInIQ();
        }

        // IQ clears out the heads of the dependency graph only when
        // instructions reach writeback stage. If an instruction is squashed
        // before writeback stage, its head of dependency graph would not be
        // cleared out; it holds the instruction's DynInstPtr. This
        // prevents freeing the squashed instruction's DynInst.
        // Thus, we need to manually clear out the squashed instructions'
        // heads of dependency graph.
        for (int dest_reg_idx = 0;
             dest_reg_idx < squashed_inst->numDestRegs();
             dest_reg_idx++)
        {
            if (squashed_inst->isInternalLoadDest(dest_reg_idx) &&
                squashed_inst->internalLoadValue->producerComplete &&
                squashed_inst->internalLoadValue->consumerComplete)
                continue;
            PhysRegIdPtr dest_reg =
                squashed_inst->renamedDestIdx(dest_reg_idx);
            if (dest_reg->isAlwaysReady()) {
                continue;
            }
            if (dest_reg->isPinned() ||
                dependGraph.isProducer(dest_reg->flatIndex(), squashed_inst)) {
                assert(dependGraph.empty(dest_reg->flatIndex()));
                dependGraph.clearInst(dest_reg->flatIndex());
            }
        }
        if (cpu->resultForwarding)
            cpu->resultForwarding->cancel(squashed_inst);
        squashed_inst->clearSourceResults();
        const auto previous = squash_it == instList[tid].begin() ?
            instList[tid].end() : std::prev(squash_it);
        instList[tid].erase(squash_it);
        squash_it = previous;
        ++iqStats.squashedInstsExamined;
    }
}

bool
InstructionQueue::PqCompare::operator()(
        const DynInstPtr &lhs, const DynInstPtr &rhs) const
{
    return lhs->seqNum > rhs->seqNum;
}

bool
InstructionQueue::addToDependents(const DynInstPtr &new_inst)
{
    const auto *forwarding = cpu->resultForwarding;
    if (forwarding)
        new_inst->clearSourceResults();
    // Loop through the instruction's source registers, adding
    // them to the dependency list if they are not ready.
    const size_t total_src_regs = new_inst->numSrcRegs();
    bool return_val = false;

    for (size_t src_reg_idx = 0;
         src_reg_idx < total_src_regs;
         src_reg_idx++)
    {
        const auto &segments = new_inst->sourceSegments(src_reg_idx);
        if (!segments.empty()) {
            if (forwarding) {
                new_inst->bindSegmentSources(src_reg_idx, *forwarding);
                if (segments.size() == 1)
                    new_inst->bindSourceResult(src_reg_idx, segments.front().reg,
                                              *forwarding);
            }
            for (const auto &part : segments) {
                if (part.ready) continue;
                if (part.reg->isAlwaysReady() || regScoreboard[part.reg->flatIndex()])
                    new_inst->markSegmentSourceReady(src_reg_idx, part.reg);
                else {
                    dependGraph.insert(part.reg->flatIndex(), new_inst, src_reg_idx);
                    return_val = true;
                }
            }
            continue;
        }
        const bool ready = new_inst->readySrcIdx(src_reg_idx);
        if (ready && !forwarding)
            continue;
        PhysRegIdPtr src_reg = new_inst->renamedSrcIdx(src_reg_idx);
        // A ready operand can still obtain its value from a live producer.
        if (forwarding)
            new_inst->bindSourceResult(src_reg_idx, src_reg, *forwarding);
        if (!ready) {

            // Check the IQ's scoreboard to make sure the register
            // hasn't become ready while the instruction was in flight
            // between stages.  Only if it really isn't ready should
            // it be added to the dependency graph.
            if (src_reg->isAlwaysReady()) {
                continue;
            } else if (!regScoreboard[src_reg->flatIndex()]) {
                DPRINTF(IQ, "Instruction PC %s has src reg %i (%s) that "
                        "is being added to the dependency chain.\n",
                        new_inst->pcState(), src_reg->index(),
                        src_reg->className());

                dependGraph.insert(src_reg->flatIndex(), new_inst, src_reg_idx);

                // Change the return value to indicate that something
                // was added to the dependency graph.
                return_val = true;
            } else {
                DPRINTF(IQ, "Instruction PC %s has src reg %i (%s) that "
                        "became ready before it reached the IQ.\n",
                        new_inst->pcState(), src_reg->index(),
                        src_reg->className());
                // Mark a register ready within the instruction.
                new_inst->markSrcRegReady(src_reg_idx);
            }
        }
    }

    return return_val;
}

void
InstructionQueue::addToProducers(const DynInstPtr &new_inst)
{
    if (cpu->resultForwarding)
        cpu->resultForwarding->track(new_inst,
            !new_inst->bypassesIQ() &&
            new_inst->iq->fuPool()->usesIntegerResources(new_inst));
    // Nothing really needs to be marked when an instruction becomes
    // the producer of a register's value, but for convenience a ptr
    // to the producing instruction will be placed in the head node of
    // the dependency links.
    int8_t total_dest_regs = new_inst->numDestRegs();

    for (int dest_reg_idx = 0;
         dest_reg_idx < total_dest_regs;
         dest_reg_idx++)
    {
        PhysRegIdPtr dest_reg = new_inst->renamedDestIdx(dest_reg_idx);

        // Some registers have fixed mapping, and there is no need to track
        // dependencies as these instructions must be executed at commit.
        if (dest_reg->isAlwaysReady()) {
            continue;
        }

        if (!dependGraph.empty(dest_reg->flatIndex())) {
            dependGraph.dump();
            panic("Dependency graph %i (%s) (flat: %i) not empty!",
                  dest_reg->index(), dest_reg->className(),
                  dest_reg->flatIndex());
        }

        dependGraph.setInst(dest_reg->flatIndex(), new_inst);

        // Mark the scoreboard to say it's not yet ready.
        regScoreboard[dest_reg->flatIndex()] = false;
    }
}

void
InstructionQueue::recordCompletedProducer(const DynInstPtr &inst)
{
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->isAlwaysReady()) continue;
        panic_if(!dependGraph.empty(reg->flatIndex()),
                 "Completed rename result reused a live destination");
        dependGraph.setInst(reg->flatIndex(), nullptr);
        regScoreboard[reg->flatIndex()] = true;
    }
}

void
InstructionQueue::addIfReady(const DynInstPtr &inst)
{
    if (inst->operandReadPending)
        return;
    if (inst->valueProjection) {
        if (inst->readyToIssue() && !inst->isIssued() &&
            !inst->isSquashed()) {
            inst->setIssued();
            readyValueProjections.push_back(inst);
        }
        return;
    }
    // If the instruction now has all of its source registers
    // available, then add it to the list of ready instructions.
    const bool timed = inst->staticInst->actionTiming &&
        !inst->fusedLeader() && !inst->fusedFollower();
    if (timed && (inst->isIssued() || inst->actionInReadyQueue ||
                  inst->isSquashed()))
        return;
    const auto can_start = [&] {
        if (!timed || inst->actionNeedsActualInputs)
            return false;
        const auto &timing = *inst->staticInst->actionTiming;
        if (timing.named.empty() && !timing.lastRead)
            return inputsReady(inst, stageInputs(inst));

        const auto *action = static_cast<ActionEvent *>(inst->executionActionEvent);
        const auto *pool = inst->iq->fuPool();
        Tick earliest = MaxTick;
        const unsigned count = timing.named.empty() ? 1 : timing.grants.size();
        for (unsigned g = 0; g < count; ++g) {
            if (action && action->hasGrant(g))
                continue;
            const auto ports = timing.named.empty() ?
                timing.ports : timing.grants[g].ports;
            for (uint16_t remaining = ports; remaining; remaining &= remaining - 1)
                earliest = std::min(earliest,
                    pool->actionReadyAt(cpu, inst, findLsbSet(remaining), *this, g));
        }
        if (earliest > curTick()) {
            scheduleStagedCandidate(inst, earliest);
            return false;
        }
        return true;
    };
    if (inst->readyToIssue() || can_start()) {

        //Add the instruction to the proper ready list.
        if (inst->isMemRef()) {

            DPRINTF(IQ, "Checking if memory instruction can issue.\n");

            // Message to the mem dependence unit that this instruction has
            // its registers ready.
            memDepUnit[inst->threadNumber].regsReady(inst);

            return;
        }

        OpClass op_class = inst->opClass();

        assert(op_class < Num_OpClasses);

        DPRINTF(IQ, "Instruction is ready to issue, putting it onto "
                "the ready list, PC %s opclass:%i [sn:%llu].\n",
                inst->pcState(), op_class, inst->seqNum);

        readyInsts[op_class].push(inst);
        inst->actionInReadyQueue = timed;

        // Will need to reorder the list if either a queue is not on the list,
        // or it has an older instruction than last time.
        if (!queueOnList[op_class]) {
            addToOrderList(op_class);
        } else if (readyInsts[op_class].top()->seqNum  <
                   (*readyIt[op_class]).oldestInst) {
            listOrder.erase(readyIt[op_class]);
            addToOrderList(op_class);
        }
    }
}

void
InstructionQueue::dumpLists()
{
    for (int i = 0; i < Num_OpClasses; ++i) {
        cprintf("Ready list %i size: %i\n", i, readyInsts[i].size());

        cprintf("\n");
    }

    cprintf("Non speculative list size: %i\n", nonSpecInsts.size());

    NonSpecMapIt non_spec_it = nonSpecInsts.begin();
    NonSpecMapIt non_spec_end_it = nonSpecInsts.end();

    cprintf("Non speculative list: ");

    while (non_spec_it != non_spec_end_it) {
        cprintf("%s [sn:%llu]", (*non_spec_it).second->pcState(),
                (*non_spec_it).second->seqNum);
        ++non_spec_it;
    }

    cprintf("\n");

    ListOrderIt list_order_it = listOrder.begin();
    ListOrderIt list_order_end_it = listOrder.end();
    int i = 1;

    cprintf("List order: ");

    while (list_order_it != list_order_end_it) {
        cprintf("%i OpClass:%i [sn:%llu] ", i, (*list_order_it).queueType,
                (*list_order_it).oldestInst);

        ++list_order_it;
        ++i;
    }

    cprintf("\n");
}


void
InstructionQueue::dumpInsts()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        int num = 0;
        int valid_num = 0;
        ListIt inst_list_it = instList[tid].begin();

        while (inst_list_it != instList[tid].end()) {
            cprintf("Instruction:%i\n", num);
            if (!(*inst_list_it)->isSquashed()) {
                if (!(*inst_list_it)->isIssued()) {
                    ++valid_num;
                    cprintf("Count:%i\n", valid_num);
                } else if ((*inst_list_it)->isMemRef() &&
                           !(*inst_list_it)->memOpDone()) {
                    // Loads that have not been marked as executed
                    // still count towards the total instructions.
                    ++valid_num;
                    cprintf("Count:%i\n", valid_num);
                }
            }

            cprintf("PC: %s\n[sn:%llu]\n[tid:%i]\n"
                    "Issued:%i\nSquashed:%i\n",
                    (*inst_list_it)->pcState(),
                    (*inst_list_it)->seqNum,
                    (*inst_list_it)->threadNumber,
                    (*inst_list_it)->isIssued(),
                    (*inst_list_it)->isSquashed());

            if ((*inst_list_it)->isMemRef()) {
                cprintf("MemOpDone:%i\n", (*inst_list_it)->memOpDone());
            }

            cprintf("\n");

            inst_list_it++;
            ++num;
        }
    }

    cprintf("Insts to Execute list:\n");

    int num = 0;
    int valid_num = 0;
    ListIt inst_list_it = instsToExecute.begin();

    while (inst_list_it != instsToExecute.end())
    {
        cprintf("Instruction:%i\n",
                num);
        if (!(*inst_list_it)->isSquashed()) {
            if (!(*inst_list_it)->isIssued()) {
                ++valid_num;
                cprintf("Count:%i\n", valid_num);
            } else if ((*inst_list_it)->isMemRef() &&
                       !(*inst_list_it)->memOpDone()) {
                // Loads that have not been marked as executed
                // still count towards the total instructions.
                ++valid_num;
                cprintf("Count:%i\n", valid_num);
            }
        }

        cprintf("PC: %s\n[sn:%llu]\n[tid:%i]\n"
                "Issued:%i\nSquashed:%i\n",
                (*inst_list_it)->pcState(),
                (*inst_list_it)->seqNum,
                (*inst_list_it)->threadNumber,
                (*inst_list_it)->isIssued(),
                (*inst_list_it)->isSquashed());

        if ((*inst_list_it)->isMemRef()) {
            cprintf("MemOpDone:%i\n", (*inst_list_it)->memOpDone());
        }

        cprintf("\n");

        inst_list_it++;
        ++num;
    }
}

} // namespace o3
} // namespace gem5
