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
#include "arch/x86/regs/ccr.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/insts/static_inst.hh"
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
#include "cpu/o3/edge_timing.hh"
#include "cpu/o3/execution_batch.hh"
#include "cpu/o3/fu_pool.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/op_class.hh"
#include "cpu/reg_class.hh"
#include "cpu/o3/stage_link.hh"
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
      ADD_STAT(occupiedSlots, statistics::units::Count::get(),
               "Scheduler slots in use at the endpoint"),
      _fuPool(params.fuPool),
      categoryCapacity{params.vectorEntries, params.loadEntries,
                       params.storeDataEntries, params.mathEntries,
                       params.storeAddressEntries}
{
    occupiedSlots.functor([this] { return _numEntries - _freeEntries; });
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
    if (!inst->iqClaim.reserved())
        reserve(inst);
    assert(inst->iq == this);
    reservations.arrive(inst->iqClaim);
    // The commit-gated LFENCE has an IQ reservation for its eventual
    // grant. It is not a waiting consumer in the reservation station.
    if (inst->waitingForIssue())
        beginWaiting(inst->threadNumber);
    *allocationChanged = true;
}

void
IQUnit::remove(const DynInstPtr &inst)
{
    assert(inst->iq == this && inst->iqClaim.resident());
    if (inst->waitingForIssue())
        endWaiting(inst->threadNumber);
    releaseAllocation(inst);
    inst->iqClaim.release();
    inst->iq = nullptr;
    *allocationChanged = true;
}

// A compound divide keeps the remaining hardware actions in the same
// allocation, releasing the final membership once the last action issues.
unsigned
IQUnit::releaseOneAction(const DynInstPtr &inst)
{
    assert(inst->iq == this && inst->iqClaim.resident());
    unsigned remaining;
    if (const auto group = inst->stageDemand.schedulerGroup) {
        auto &allocation = allocations.at(group);
        assert(allocation.members == 1 && allocation.slots);
        remaining = --allocation.slots;
    } else {
        remaining = inst->iqClaim.releaseOne();
    }
    ++_freeEntries;
    --count[inst->threadNumber];
    *allocationChanged = true;
    return remaining;
}

void
IQUnit::reserve(const DynInstPtr &inst)
{
    assert(!inst->iq && !inst->iqClaim.held());
    const auto tid = inst->threadNumber;
    unsigned slots = inst->iqSlots();
    SchedulerAllocation *shared = nullptr;
    if (const auto group = inst->stageDemand.schedulerGroup) {
        auto [owner, created] = allocations.try_emplace(
            group, SchedulerAllocation{tid, slots, 0});
        shared = &owner->second;
        assert(shared->thread == tid && shared->slots == slots);
        ++shared->members;
        if (!created)
            slots = 0;
    }
    assert(numFreeEntries(tid) >= slots);
    _freeEntries -= slots;
    count[tid] += slots;
    const unsigned categories = categoryMask(inst);
    for (unsigned c = 0; c < NumCategories; ++c) {
        if (!(categories & (1u << c)))
            continue;
        if (!shared || !shared->categoryMembers[c]++) {
            assert(categoryFree(c));
            ++categoryUsed[c];
        }
    }
    reservations.reserve(inst, inst->iqClaim, slots);
    inst->iq = this;
    inst->portBinding = _fuPool->reservePort(inst);
    *allocationChanged = true;
}

unsigned
IQUnit::categoryMask(const DynInstPtr &inst)
{
    const bool load = inst->isLoad() && !inst->isDataPrefetch() &&
                      !inst->isInstPrefetch();
    const bool data = inst->isStoreData() ||
                      (inst->isStore() && !inst->isStoreAddress());
    // A floating register operand does not necessarily use a vector
    // execution port. Keep actual computation in a fused group charged
    // independently from its memory action.
    const bool vector = (inst->isVector() || inst->isFloating()) &&
                        !load && !data;
    // Arithmetic waiters compete across scalar and SIMD instructions.
    // An address or a data operand alone does not imply an ALU operation.
    // A split store can release its address and data at different edges.
    const bool address = inst->isStoreAddress() ||
                         (inst->isStore() && !inst->isStoreData());
    const bool math = (vector || inst->isInteger()) &&
                      !inst->isMemRef() && !address && !data &&
                      !inst->isControl();
    return (vector ? 1u : 0u) | (load ? LoadCategoryMask : 0u) |
           (data ? StoreDataMask : 0u) | (math ? MathCategoryMask : 0u) |
           (address ? StoreAddressMask : 0u);
}

unsigned
IQUnit::groupCategoryMask(InstSeqNum group) const
{
    if (!group)
        return 0;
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
IQUnit::hasBatchRoom(unsigned width) const
{
    for (unsigned i = 0; i < NumCategories; ++i)
        if (categoryFree(i) < std::min(categoryCapacity[i], width))
            return false;
    return true;
}

bool
IQUnit::hasCategoryRoom(const DynInstPtr &inst) const
{
    const unsigned added = categoryMask(inst) &
        ~groupCategoryMask(inst->stageDemand.schedulerGroup);
    for (unsigned c = 0; c < NumCategories; ++c)
        if ((added & (1u << c)) && !categoryFree(c))
            return false;
    return true;
}

unsigned
IQUnit::reservationDemand(const DynInstPtr &inst) const
{
    const auto group = inst->stageDemand.schedulerGroup;
    return group && hasGroup(group) ? 0 : inst->iqSlots();
}

void
IQUnit::releaseAllocation(const DynInstPtr &inst)
{
    if (inst->portBinding.mask) {
        _fuPool->sharedPorts()->backlog.release(
            inst->portBinding, inst->inReadyQueue());
    }
    const auto group = inst->stageDemand.schedulerGroup;
    auto owner = group ? allocations.find(group) : allocations.end();
    assert(!group || (owner != allocations.end() && owner->second.members));
    const unsigned categories = categoryMask(inst);
    for (unsigned c = 0; c < NumCategories; ++c) {
        if (!(categories & (1u << c)))
            continue;
        if (group) {
            auto &members = owner->second.categoryMembers[c];
            assert(members);
            if (--members)
                continue;
        }
        assert(categoryUsed[c]);
        --categoryUsed[c];
    }
    unsigned slots = inst->iqClaim.slots();
    if (group) {
        if (--owner->second.members)
            return;
        slots = owner->second.slots;
        allocations.erase(owner);
    }
    _freeEntries += slots;
    assert(_freeEntries <= _numEntries && count[inst->threadNumber] >= slots);
    count[inst->threadNumber] -= slots;
    DPRINTF(IQ, "Released scheduler allocation [key:%llu] "
            "[slots:%u] [free:%u].\n", inst->schedulerKey(), slots,
            _freeEntries);
}

void
IQUnit::cancelReservation(const DynInstPtr &inst)
{
    if (inst->iq == this && inst->iqClaim.reserved()) {
        releaseAllocation(inst);
        reservations.withdraw(inst->iqClaim);
        inst->iq = nullptr;
        *allocationChanged = true;
    }
}

void
IQUnit::cancelReservations(ThreadID tid, InstSeqNum through)
{
    reservations.cancelAfter(tid, through,
        [this](const DynInstPtr &inst) { cancelReservation(inst); });
}

void
IQUnit::setActiveThreads(list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
IQUnit::resetState()
{
    assert(reservations.empty());
    allocations.clear();
    categoryUsed = {};
    waitingCount = {};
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

void
InstructionQueue::scheduleInteger(IntegerEndpoint endpoint, Tick when)
{
    const auto kind = static_cast<unsigned>(endpoint.kind);
    integerEndpoints.at(kind).append(when, std::move(endpoint));
    nextInteger = std::min(nextInteger, when);
}

void
InstructionQueue::scheduleRead(OperandReadEndpoint endpoint, Tick when)
{
    // Operand validation sees writeback on the next CPU edge.
    auto &head = reads[firstRead];
    auto &batch = head.due == MaxTick || head.due == when ?
        head : reads[firstRead ^ 1];
    panic_if(when == MaxTick ||
             (batch.due != MaxTick && batch.due != when) ||
             (head.due != MaxTick && when < head.due),
             "Early read outside the current and next CPU edges");
    batch.due = when;
    auto &records = batch.records;
    auto pos = std::upper_bound(records.begin(), records.end(),
        endpoint.inst->seqNum, [](auto seq, const auto &entry) {
            return seq < entry.inst->seqNum;
        });
    records.insert(pos, std::move(endpoint));
}

void
InstructionQueue::FUCompletion::process()
{
    queue->processFUCompletion(inst, freePool, index);
}

void
InstructionQueue::scheduleCompletion(const DynInstPtr &inst)
{
    // The value is already usable by bypass paths. Only the final IEW
    // notification is pending.
    ++wbOutstanding;
    resultCompletions.append(inst->completionNotBefore, {inst, this});
}

void
InstructionQueue::ResultCompletion::process()
{
    assert(queue->wbOutstanding);
    --queue->wbOutstanding;
    if (!inst->isSquashed())
        queue->iewStage->instToCommit(inst);
    queue->cpu->wakeCPU();
    queue->cpu->activityThisCycle();
}

// The dynamic instruction owns these inputs and pending effects. Scheduling
// records hold the instruction, so no event is shared with the FP divider.
class TimedAction
{
    friend class InstructionQueue;
    using Step = InstructionQueue::ActionStep;
    std::list<TimedAction>::iterator position;
    InstructionQueue &queue;
    Tick deadline = MaxTick;
    unsigned port = 0;
    unsigned extraResultCycles = 0;
    std::vector<RegVal> inputs;
    uint64_t completedComputations = 0;
    uint64_t capturedComputations = 0;
    uint64_t pendingOutputs = 0;
    struct DeferredEffect
    {
        std::vector<RegVal> inputs;
        Tick due;
        unsigned port;
    };
    std::vector<DeferredEffect> effects;

    static uint64_t maskFor(unsigned count)
    {
        panic_if(count > 64, "Too many timed action endpoints");
        return count == 64 ? ~uint64_t(0) : (uint64_t(1) << count) - 1;
    }

    void schedule(const DynInstPtr &inst, Tick when)
    {
        panic_if(deadline != MaxTick, "Duplicate instruction action deadline");
        deadline = when;
        queue.actionSteps.append(when, Step{inst, this});
    }

    void sample(const DynInstPtr &inst, uint64_t mask)
    {
        for (; mask; mask &= mask - 1) {
            const auto src = findLsbSet(mask);
            if (!inst->renamedSrcIdx(src)->is(MiscRegClass))
                inputs[src] = inst->getRegOperand(inst->staticInst.get(), src);
        }
    }

    // A named computation can capture only a subset of its operands. The
    // IQ owns the reservation until the last missing read succeeds.
    void validate(const DynInstPtr &inst, bool readable)
    {
        auto &read = inst->operandRead;
        read.readDue(readable);
        if (read.executing()) {
            inst->clearInIQ();
            return;
        }
        panic_if(!inst->isInIQ(), "Read miss lost its scheduler allocation");
        ++queue.iqStats.explicitReadMisses;
        inst->clearIssued();
        queue.addIfReady(inst);
    }

    void finish(const DynInstPtr &inst)
    {
        auto &read = inst->operandRead;
        // Earlier latched effects can fault while a sibling waits for
        // another grant. Remove that sibling without refunding its port.
        if (!read.executing() || inst->isSquashed()) {
            read.cancel();
            queue.cancelStagedCandidate(inst);
            if (inst->isInIQ())
                inst->clearInIQ();
            inst->setIssued();
        }
        if (auto *forwarding = queue.cpu->resultForwarding)
            forwarding->release(inst);
        if (!inst->isSquashed())
            inst->setResultsWoken();
        queue.processFUCompletion(inst, nullptr, -1);
    }

    // Check all same-edge destinations before changing a single version.
    // The first publication of a vector is independently observable.
    Tick publish(const DynInstPtr &inst, bool vector)
    {
        Tick next = MaxTick;
        uint64_t ready = 0;
        for (auto mask = pendingOutputs; mask; mask &= mask - 1) {
            const auto d = findLsbSet(mask);
            const Tick due = inst->scheduledResultAt(d);
            if (due > curTick()) {
                next = std::min(next, due);
                continue;
            }
            const auto reg = inst->renamedDestIdx(d);
            if (!reg->isAlwaysReady() && !reg->is(MiscRegClass) &&
                !reg->isPinned() &&
                !queue.dependGraph.isProducer(reg->flatIndex(), inst)) {
                inst->setSquashed();
                return MaxTick;
            }
            ready |= uint64_t(1) << d;
        }
        pendingOutputs &= ~ready;
        for (; ready; ready &= ready - 1) {
            const auto d = findLsbSet(ready);
            const auto reg = inst->renamedDestIdx(d);
            if (reg->isAlwaysReady() || reg->is(MiscRegClass))
                continue;
            panic_if(!inst->hasResultValue(d),
                     "Action %s has no result %d",
                     inst->staticInst->getName(), d);
            inst->writeResultValue(d);
            reg->decrNumPinnedWritesToComplete();
            if (reg->isPinned())
                inst->setPinnedRegsWritten();
            if (!reg->getNumPinnedWritesToComplete()) {
                if (vector && queue.cpu->resultForwarding)
                    queue.cpu->resultForwarding->publishVectorResult(inst, d);
                queue.wakeDependents(reg);
                reg->recordValueReady(curTick());
            }
            inst->lastWakeDependents = curTick();
            if (!inst->staticInst->actionTiming->named.empty())
                queue.completeValueProjections();
        }
        if (inst->staticInst->actionTiming->named.empty()) {
            inst->lastWakeDependents = curTick();
            queue.completeValueProjections();
        }
        return next;
    }

    void processNamed(const DynInstPtr &inst)
    {
        auto *cpu = queue.cpu;
        const auto &steps = inst->staticInst->actionTiming->named;
        const uint64_t all = maskFor(steps.size());
        Tick next = MaxTick;
        bool missed = false;
        bool fault_pending = false;
        for (auto mask = all & ~completedComputations; mask;
             mask &= mask - 1) {
            const unsigned n = findLsbSet(mask);
            const uint64_t bit = uint64_t(1) << n;
            const auto &comp = steps[n];
            if (capturedComputations & bit) {
                const auto &effect = effects[n];
                if (curTick() < effect.due) {
                    next = std::min(next, effect.due);
                } else {
                    inst->setNamedResultPort(comp.outputs, effect.port);
                    inst->evaluateComputation(comp.operation, comp.outputs,
                                              curTick(), effect.inputs);
                    completedComputations |= bit;
                }
            } else if (inst->operandRead.reading()) {
                const bool ready = FUPool::inputsReady(inst, comp.inputs);
                const auto *paths = cpu->resultForwarding;
                const Tick path = ready && comp.inputs && paths ?
                    paths->availableAt(inst, {.port = port,
                        .inputs = comp.inputs, .computation = &comp}) :
                    curTick();
                if (!ready || path > curTick()) {
                    missed = true;
                } else {
                    // The first independent computation starts this
                    // action. Retrying missing inputs does not repeat it.
                    if (!capturedComputations)
                        cpu->recordExecutionStart(inst);
                    sample(inst, comp.inputs);
                    capturedComputations |= bit;
                    const Tick due = curTick() +
                        comp.publishAt * cpu->clockPeriod();
                    if (comp.effects != FunctionalComputation::None) {
                        if (effects.empty())
                            effects.resize(steps.size());
                        effects[n] = {inputs, due, port};
                        next = std::min(next, due);
                    } else {
                        inst->setNamedResultPort(comp.outputs, port);
                        inst->evaluateComputation(comp.operation,
                            comp.outputs, due, inputs);
                        completedComputations |= bit;
                    }
                }
            }
            if (inst->getFault() != NoFault)
                return;
            if (completedComputations & bit) {
                pendingOutputs |= comp.outputs;
            } else if (comp.effects & FunctionalComputation::MayFault) {
                fault_pending = true;
            }
        }
        if (completedComputations == all)
            inst->finishComputations();
        auto &read = inst->operandRead;
        if (read.reading())
            validate(inst, !missed);
        if (!fault_pending) {
            read.resultDue();
            next = std::min(next, publish(inst, false));
        }
        if (!inst->isSquashed() && next != MaxTick)
            schedule(inst, next);
    }

    // A folded input delays each result after the normal input and
    // minimum execution constraints have met.
    void captureEdges(const DynInstPtr &inst, unsigned extra)
    {
        auto *cpu = queue.cpu;
        const auto &timing = *inst->staticInst->actionTiming;
        panic_if(!inst->staticInst->edgeActionIsPure() &&
                 !inst->staticInst->edgeActionDeferred(),
                 "Operand-edge action has no evaluation policy");
        if (cpu->resultForwarding)
            cpu->resultForwarding->dispatched(
                inst, port, Cycles(timing.executionCycles) + Cycles(extra));
        auto outputs = inst->prepareIndependentResults(port);
        operandDeadlines(
            outputs, curTick(), timing.executionCycles,
            cpu->clockPeriod(), timing.edges, [&](unsigned src) {
                Tick available = inst->sourceValueReadyAt(src);
                if (cpu->resultForwarding) {
                    const Tick path = cpu->resultForwarding->availableAt(
                        inst, {.port = port, .inputs = uint64_t(1) << src});
                    available = std::max(available, path);
                }
                return available;
            });
        // An integer projection has already written destination zero.
        // Keep only the remaining flag deadlines in this action.
        const bool flags = inst->renameValue.flagsOnly();
        if (flags) {
            pendingOutputs &= ~uint64_t(1);
            outputs.front().deadline = MaxTick;
            outputs = outputs.subspan(1);
            inst->finishComputations();
        }
        Tick first = MaxTick;
        Tick last = 0;
        const Tick delay = extra * cpu->clockPeriod();
        for (auto &dest : outputs) {
            dest.deadline += delay;
            first = std::min(first, dest.deadline);
            last = std::max(last, dest.deadline);
        }
        const bool deferred = inst->staticInst->edgeActionDeferred();
        panic_if(deferred && first != last,
                 "Effectful operand-edge action requires one deadline");
        if (!deferred) {
            if (!flags)
                inst->evaluateResultValues(MaxTick, &inputs);
            if (inst->getFault() != NoFault)
                return;
        }
        schedule(inst, first);
    }

    void processFixed(const DynInstPtr &inst)
    {
        auto &read = inst->operandRead;
        const auto &timing = *inst->staticInst->actionTiming;
        auto *cpu = queue.cpu;
        if (read.reading()) {
            const auto needed = timing.launchInputs;
            const bool available = FUPool::inputsReady(inst, needed) &&
                (!needed || !cpu->resultForwarding ||
                 cpu->resultForwarding->availableAt(
                     inst, {.port = port, .inputs = needed}) <= curTick());
            validate(inst, available);
            if (!read.executing())
                return;
            cpu->recordExecutionStart(inst);
            if (!inst->renameValue.flagsOnly())
                sample(inst, needed);
            pendingOutputs = maskFor(inst->numDestRegs());
            if (!timing.edges.empty()) {
                captureEdges(inst, extraResultCycles);
            } else {
                const Tick due = cpu->clockEdge(Cycles(timing.publishAt) +
                                                Cycles(extraResultCycles));
                inst->prepareResultValues(port, due, due);
                schedule(inst, due);
            }
            return;
        }
        read.resultDue();
        if (!inst->wasEvaluatedByResource())
            inst->evaluateResultValues(timing.edges.empty() ?
                                       curTick() : MaxTick, &inputs);
        if (inst->getFault() == NoFault) {
            const Tick next = publish(inst, !timing.edges.empty());
            if (next != MaxTick)
                schedule(inst, next);
        }
    }

  public:
    explicit TimedAction(InstructionQueue &q) : queue(q) {}

    static uint64_t capturedSteps(const DynInstPtr &inst)
    {
        return inst->timedAction ?
            inst->timedAction->capturedComputations : 0;
    }

    static bool inputsAvailable(const DynInstPtr &inst)
    {
        const auto &timing = *inst->staticInst->actionTiming;
        if (timing.named.empty())
            return FUPool::inputsReady(inst, timing.launchInputs);

        // A wake can run inside a producer's writeback. Check the
        // forwarding path later in matchAction() with a concrete port.
        auto missing = maskFor(timing.named.size()) & ~capturedSteps(inst);
        for (; missing; missing &= missing - 1) {
            const auto &step = timing.named[findLsbSet(missing)];
            if (FUPool::inputsReady(inst, step.inputs))
                return true;
        }
        return false;
    }

    void withdraw(const DynInstPtr &inst)
    {
        if (deadline != MaxTick) {
            queue.actionSteps.withdraw(deadline, inst);
            deadline = MaxTick;
        }
    }

    void grant(const DynInstPtr &inst, unsigned new_port, unsigned extra)
    {
        port = new_port;
        extraResultCycles = extra;
        if (inst->firstIssue == Tick(-1)) {
            ++queue.wbOutstanding;
            inputs.resize(inst->numSrcRegs());
            if (!inst->staticInst->actionTiming->named.empty())
                inst->prepareIndependentResults(port);
        } else {
            ++queue.iqStats.actionRegrants;
            withdraw(inst);
        }
        schedule(inst, curTick());
    }

    void cancel(const DynInstPtr &inst)
    {
        inst->operandRead.cancel();
        withdraw(inst);
        panic_if(!queue.wbOutstanding, "Canceled action was never granted");
        --queue.wbOutstanding;
    }

    bool process(const DynInstPtr &inst)
    {
        deadline = MaxTick;
        if (!inst->isSquashed() && inst->getFault() == NoFault) {
            if (inst->staticInst->actionTiming->named.empty())
                processFixed(inst);
            else
                processNamed(inst);
        }
        if (!inst->isSquashed() && inst->getFault() == NoFault &&
            (deadline != MaxTick || !inst->operandRead.executing()))
            return false;
        finish(inst);
        return true;
    }
};

void
InstructionQueue::ActionStep::process()
{
    panic_if(inst->timedAction != action, "Stale IQ action endpoint");
    if (action->process(inst))
        action->queue.releaseAction(inst, action);
}

TimedAction &
InstructionQueue::acquireAction(const DynInstPtr &inst)
{
    if (inst->timedAction)
        return *inst->timedAction; // a retry retains earlier computations
    panic_if(inst->firstIssue != Tick(-1), "Lost action before regrant");
    if (spareActions.empty()) {
        auto it = activeActions.emplace(activeActions.end(), *this);
        it->position = it;
    } else {
        activeActions.splice(activeActions.end(), spareActions,
                             spareActions.begin());
    }
    inst->timedAction = &activeActions.back();
    return *inst->timedAction;
}

void
InstructionQueue::releaseAction(const DynInstPtr &inst, TimedAction *action)
{
    panic_if(inst->timedAction != action, "Mismatched IQ action owner");
    panic_if(action->deadline != MaxTick, "Recycling a scheduled action");
    inst->timedAction = nullptr;
    action->inputs.clear();
    action->effects.clear();
    action->completedComputations = action->capturedComputations = 0;
    action->pendingOutputs = 0;
    spareActions.splice(spareActions.begin(), activeActions, action->position);
}

static statistics::Group *
iqStatsOwner(CPU *cpu)
{
    const auto &queues = cpu->params().instQueues;
    if (queues.size() == 1)
        return queues.front();
    return cpu;
}

InstructionQueue::InstructionQueue(CPU *cpu_ptr, IEW *iew_ptr,
                                   const BaseO3CPUParams &params)
    : cpu(cpu_ptr),
      iewStage(iew_ptr),
      iqs(params.instQueues),
      insertionPolicy(params.iqInsertionPolicy),
      dispatchToSelect(params.iew->params().dispatchToSelect),
      redirectFeedback(params.commit->params().fromIEW +
          std::max(Cycles(1), params.iew->params().fromCommit)),
      issueDelay(std::max(Cycles(1), params.iew->params().issueToExecuteDelay)),
      divider(params.executionPorts ?
          params.executionPorts->params().intDivider : nullptr),
      loadWakeupPredictionCycles(params.frontend ?
          params.lsq->params().loadWakeupPredictionCycles : Cycles(0)),
      loadWakeupSelections(params.frontend ?
          params.lsq->params().loadWakeupSelections : 0),
      readyInsts(ReadyOrder::BaseQueues),
      numThreads(params.numThreads),
      totalWidth(params.iew->params().issueWidth),
      rdpmcLatency(params.rdpmcLatency),
      rdpmcIssueInterval(params.rdpmcIssueInterval),
      commitToIEWDelay(params.iew->params().fromCommit),
      iqStats(cpu, totalWidth, params.instQueues.size()),
      iqIOStats(iqStatsOwner(cpu))
{
    fatal_if(params.frontend && (iqs.empty() ||
             (iqs.size() == 1 && !iqs.front()->numEntries())),
             "SPR requires positive shared IQ capacity");
    fatal_if(!rdpmcLatency || !rdpmcIssueInterval,
             "RDPMC latency and issue interval must be positive");
    fatal_if(loadWakeupSelections > 2, "Expected 0-2 load hint selections");
    fatal_if(params.frontend &&
             (!loadWakeupPredictionCycles || !params.lsq->params().loadCompletionWidth ||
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
    // Credits and stats belong to the IQ object. If the parameter list
    // names it more than once, use the first index for all its aliases.
    for (unsigned i = iqs.size(); i > 0; --i)
        iqs[i - 1]->setQueueIndex(i - 1);
    for (auto iq : iqs) {
        iq->setAllocationChangeFlag(admissionChanged);
        if (params.executionPorts)
            iq->fuPool()->bindIntegerResources(
                params.executionPorts, params.resultForwarding);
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
    : statistics::Group(iqStatsOwner(cpu)),
      ADD_STAT(instsAdded, statistics::units::Count::get(),
               "Number of instructions added to the IQ (excludes non-spec)"),
      ADD_STAT(nonSpecInstsAdded, statistics::units::Count::get(),
               "Number of non-speculative instructions added to the IQ"),
      ADD_STAT(instsIssued, statistics::units::Count::get(),
               "Issue slots used, including replays and timestamp actions"),
      ADD_STAT(iqLoadOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by demand load credits"),
      ADD_STAT(iqVectorOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by vector credits"),
      ADD_STAT(iqStoreOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by store data credits"),
      ADD_STAT(iqCapacityOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by total or thread IQ capacity"),
      ADD_STAT(iqUnclassifiedRejects, statistics::units::Count::get(),
               "IQ rejections with multiple causes or no unique classification"),
      ADD_STAT(iqMathOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by arithmetic credits"),
      ADD_STAT(iqStoreAddressOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by store address credits"),
      ADD_STAT(executionFenceBlocked, statistics::units::Count::get(),
               "Ready action offers held by an older execution fence"),
      ADD_STAT(explicitReadMisses, statistics::units::Count::get(),
               "Granted explicit actions missing an actual operand read"),
      ADD_STAT(actionRegrants, statistics::units::Count::get(),
               "Grants after a missed operand read"),
      ADD_STAT(loadHintGrants, statistics::units::Count::get(),
               "Integer port grants on a demand load hint"),
      ADD_STAT(secondLoadHintGrants, statistics::units::Count::get(),
               "Load hint grants on the second selection edge"),
      ADD_STAT(loadHintStarts, statistics::units::Count::get(),
               "Load hint grants validated at the physical read"),
      ADD_STAT(loadHintMisses, statistics::units::Count::get(),
               "Load hint grants missing an input at the physical read"),
      ADD_STAT(loadHintCancels, statistics::units::Count::get(),
               "Load hint grants withdrawn before reading"),
      ADD_STAT(translationResumes, statistics::units::Count::get(),
               "Accepted address actions resumed after translation"),
      ADD_STAT(cacheResumes, statistics::units::Count::get(),
               "Accepted address actions resumed after memory retry"),
      ADD_STAT(iqOccupancyEntryCycles, statistics::units::Count::get(),
               "Occupied slot cycles by IQ, including parked intervals"),
      ADD_STAT(iqObservedCycles, statistics::units::Cycle::get(),
               "Cycles accounted for each IQ, including parked intervals"),
      ADD_STAT(iqAdmissionBlocked, statistics::units::Count::get(),
               "Dispatch head blocked with this compatible IQ full; an attempt may count in multiple queues"),
      ADD_STAT(iqIssuedOps, statistics::units::Count::get(),
               "Issue slots used by each IQ, including speculation and retries"),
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
               "Issue slots used per cycle"),
      ADD_STAT(statFuBusy, statistics::units::Count::get(),
               "attempts to use FU when none available"),
      ADD_STAT(issuedInstType, statistics::units::Count::get(),
               "Issued actions by thread and operation class"),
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

    squashedInstsIssued
        .prereq(squashedInstsIssued);

    squashedInstsExamined
        .prereq(squashedInstsExamined);

    squashedOperandsExamined
        .prereq(squashedOperandsExamined);

    squashedNonSpecRemoved
        .prereq(squashedNonSpecRemoved);

    numIssuedDist
        .init(0,total_width,1)
        .flags(statistics::pdf)
        ;

    issuedInstType.init(cpu->numThreads, enums::Num_OpClass)
        .flags(statistics::total | statistics::pdf | statistics::dist);
    issuedInstType.ysubnames(enums::OpClassStrings);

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
    panic_if(!activeActions.empty(), "Resetting IQ with pending actions");
    panic_if(reads[firstRead].due != MaxTick,
             "Resetting IQ with an outstanding early operand read");
    nextRdpmcGrant = Cycles(0);
    nextTscGrant = Cycles(0);
    //Initialize thread IQ counts
    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        instList[tid].clear();
        executionFences[tid].clear();
        redirects[tid].clear();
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
        repGrant[tid] = {};
        tscGrant[tid] = {};
    }

    for (auto &heap : readyInsts)
        while (!heap.empty())
            heap.pop();
    nonSpecInsts.clear();
    internalAluWork.clear();
    serialWork.clear();
    listOrder.clear();
    zeroSlotReady = 0;
    issued = {};
    predictions.clear();
    admissionWaitMemInsts.clear();
    admissionChanged = false;
    readyValueProjections.clear();
    loadPredictions = {};
    stagedCandidateIndex.clear();
    stagedCandidates.clear();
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
InstructionQueue::setFeedback(StageLink<TimeStruct> *tb_ptr)
{
    feedback = tb_ptr;

    feedback->bindFeedback(fromCommit, commitToIEWDelay);
}

bool
InstructionQueue::isDrained() const
{
    bool drained = dependGraph.empty() &&
                   instsToExecute.empty() &&
                   nextExecutionDeadline() == MaxTick &&
                   admissionWaitMemInsts.empty() &&
                   readyValueProjections.empty() &&
                   loadPredictions.next() == MaxTick &&
                   stagedCandidates.empty() &&
                   activeActions.empty() && wbOutstanding == 0;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        drained = drained && memDepUnit[tid].isDrained() &&
                  executionFences[tid].empty();
    for (auto iq : iqs)
        drained = drained && !iq->pendingAdmissions() &&
                  iq->fuPool()->isDrained();

    return drained;
}

void
InstructionQueue::drainSanityCheck() const
{
    assert(dependGraph.empty());
    assert(instsToExecute.empty());
    assert(readyValueProjections.empty());
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        assert(executionFences[tid].empty());
        memDepUnit[tid].drainSanityCheck();
    }
}

void
InstructionQueue::takeOverFrom()
{
    resetState();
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
    if (iqs.size() == 1)
        return true; // No other IQ. Report NoCapableFU at execution.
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
    return inst->iqClaim.held();
}

InstructionQueue::Placement
InstructionQueue::checkPlacement(const std::vector<DynInstPtr> &batch,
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
    Usage single;
    std::vector<Usage> multiple;
    Usage *used = &single;
    if (iqs.size() > 1) {
        multiple.resize(iqs.size());
        used = multiple.data();
    }
    std::array<Group, MaxWidth> groups;
    unsigned group_count = 0;
    for (size_t i = 0; i < batch.size(); ++i) {
        const auto &inst = batch[i];
        if (inst->bypassesIQ() || hasReservation(inst)) {
            if (selection)
                selection->push_back(nullptr);
            continue;
        }
        const auto group = inst->stageDemand.schedulerGroup;
        const auto group_end = groups.begin() + group_count;
        auto found_group = group_end;
        IQUnit *owner = nullptr;
        unsigned existing = 0;
        if (group) {
            found_group = std::find_if(groups.begin(), group_end,
                [group](const Group &entry) { return entry.key == group; });
            if (found_group != group_end) {
                owner = found_group->owner;
                existing = found_group->categories;
            } else {
                for (auto iq : iqs) {
                    if (iq->hasGroup(group)) {
                        owner = iq;
                        existing = iq->groupCategoryMask(group);
                    }
                }
            }
        }
        // The group takes slots once. Later members may introduce
        // categories not covered by prior reservations or this batch.
        const unsigned slots = owner ? 0 : inst->iqSlots();
        const unsigned added = IQUnit::categoryMask(inst) & ~existing;
        IQUnit *best = nullptr;
        unsigned best_load = 0;
        constexpr unsigned total_limit = 1u << IQUnit::NumCategories;
        unsigned denied = 0;
        for (auto iq : iqs) {
            if (owner && iq != owner) continue;
            if (!iq->allows(inst) || !acceptsFU(iq, inst))
                continue;
            const auto &usage = used[iq->queueIndex()];
            denied = 0;
            for (unsigned c = 0; c < IQUnit::NumCategories; ++c) {
                if ((added & (1u << c)) &&
                    iq->categoryFree(c) <= usage.categories[c])
                    denied |= 1u << c;
            }
            if (iq->numFreeEntries() < usage.total + slots ||
                iq->numFreeEntries(inst->threadNumber) <
                    usage.thread[inst->threadNumber] + slots)
                denied |= total_limit;
            if (!denied) {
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
        if (!best) {
            if (iqs.size() != 1)
                return Placement::Other;
            switch (denied) {
              case IQUnit::LoadCategoryMask: return Placement::LoadFull;
              case 1u: return Placement::VectorFull;
              case IQUnit::StoreDataMask: return Placement::StoreFull;
              case IQUnit::MathCategoryMask: return Placement::MathFull;
              case IQUnit::StoreAddressMask: return Placement::StoreAddressFull;
              case total_limit: return Placement::CapacityFull;
              default: return Placement::Other;
            }
        }
        if (selection)
            selection->push_back(best);

        // Trial usage is read only by subsequent members of this batch.
        if (i + 1 == batch.size())
            break;
        auto &usage = used[best->queueIndex()];
        usage.total += slots;
        usage.thread[inst->threadNumber] += slots;
        for (unsigned c = 0; c < IQUnit::NumCategories; ++c)
            usage.categories[c] += !!(added & (1u << c));
        if (group) {
            if (found_group == group_end)
                groups[group_count++] = {group, best, existing | added};
            else
                found_group->categories |= added;
        }
    }
    return Placement::Ready;
}

void
InstructionQueue::countRejection(Placement why, uint64_t cycles)
{
    // Charge actual allocation attempts, including a run of identical
    // retries. A read-only placement query never consumes an attempt.
    switch (why) {
      case Placement::LoadFull: iqStats.iqLoadOnlyRejects += cycles; break;
      case Placement::VectorFull: iqStats.iqVectorOnlyRejects += cycles; break;
      case Placement::StoreFull: iqStats.iqStoreOnlyRejects += cycles; break;
      case Placement::CapacityFull: iqStats.iqCapacityOnlyRejects += cycles; break;
      case Placement::MathFull:
        iqStats.iqMathOnlyRejects += cycles;
        break;
      case Placement::StoreAddressFull:
        iqStats.iqStoreAddressOnlyRejects += cycles;
        break;
      case Placement::Other: iqStats.iqUnclassifiedRejects += cycles; break;
      case Placement::Ready: panic("Successful placement counted as rejected");
    }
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
InstructionQueue::cancelReservation(const DynInstPtr &inst)
{
    if (inst->iqClaim.reserved())
        inst->iq->cancelReservation(inst);
}

void
InstructionQueue::cancelReservations(ThreadID tid, InstSeqNum through)
{
    for (auto iq : iqs)
        iq->cancelReservations(tid, through);
}

void
InstructionQueue::sampleQueueOccupancy(uint64_t cycles)
{
    for (unsigned i = 0; i < iqs.size(); ++i) {
        iqStats.iqOccupancyEntryCycles[i] +=
            (iqs[i]->numEntries() - iqs[i]->numFreeEntries()) * cycles;
        iqStats.iqObservedCycles[i] += cycles;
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
InstructionQueue::hasLocalWork() const
{
    return !internalAluWork.empty() || !serialWork.empty() ||
        (admissionChanged && !admissionWaitMemInsts.empty());
}

bool
InstructionQueue::hasReadyInsts() const
{
    return !listOrder.empty() || hasLocalWork();
}

Tick
InstructionQueue::nextCandidate()
{
    if (hasLocalWork())
        return curTick();
    if (listOrder.empty())
        return MaxTick;
    if (numThreads != 1)
        return curTick();

    // A held port class does not stop unrelated classes. The first
    // unheld class bounds the rest by dispatch age, as does an LFENCE.
    // A stale head must be reclaimed even while its port is busy.
    const Tick wait = uint64_t(dispatchToSelect) * cpu->clockPeriod();
    Tick earliest = MaxTick;
    for (const auto &entry : listOrder) {
        const auto &head = readyInsts[entry.queue].top();
        if (head->isSquashed() || head->isIssued() ||
            head->dispatchTick == MaxTick)
            return curTick();
        if (executionFenceBlocks(head))
            break;
        const Tick arrival = std::max(curTick(), head->dispatchTick + wait);
        if (!entry.held(cpu->curCycle()))
            return std::min(earliest, arrival);
        const auto delay = *entry.serviceReady - cpu->curCycle();
        earliest = std::min(earliest,
            std::max(arrival, cpu->clockEdge(delay)));
    }
    return earliest;
}

IQUnit *
InstructionQueue::findIQ(const DynInstPtr &inst)
{
    if (inst->iqClaim.held())
        return inst->iq;
    if (const auto group = inst->stageDemand.schedulerGroup) {
        for (auto iq : iqs)
            if (iq->hasGroup(group))
                return iq->allows(inst) && iq->hasCategoryRoom(inst) &&
                    acceptsFU(iq, inst) ? iq : nullptr;
    }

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
                categories |= iq->categoryMask(member);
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
        const auto wanted = victim->stageDemand.schedulerGroup ?
            owner->groupMembers(key) : 1;
        if (!suspendable || members.size() != wanted)
            continue;
        for (const auto &member : members) {
            if (member->inReadyQueue())
                listOrder.invalidateService(member->readyQueue);
            member->clearInIQ();
        }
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
        if (new_inst->renameValue.offsetQueued())
            completeValueProjections();
    }

    ++iqStats.instsAdded;
}

void
InstructionQueue::insertValueProjection(const DynInstPtr &inst)
{
    panic_if(!inst->renameValue.deferred() || inst->isMemRef(),
             "Invalid rename-result dependency projection");
    instList[inst->threadNumber].push_back(inst);
    addToDependents(inst);
    addToProducers(inst);
    addIfReady(inst);
    completeValueProjections();
}

void
InstructionQueue::reserveExecutionFence(const DynInstPtr &inst)
{
    assert(cpu->frontend && inst->staticInst->isArchitecturalLfence());
    auto &fences = executionFences[inst->threadNumber];
    panic_if(!fences.empty() && fences.back()->seqNum >= inst->seqNum,
             "Execution fences must be reserved in program order");
    fences.push_back(inst);
}

void
InstructionQueue::releaseExecutionFences(ThreadID tid)
{
    auto &fences = executionFences[tid];
    while (!fences.empty() &&
           (fences.front()->isExecuted() || fences.front()->isSquashed()))
        fences.pop_front();
}

bool
InstructionQueue::executionFenceBlocks(const DynInstPtr &inst)
{
    const auto tid = inst->threadNumber;
    releaseExecutionFences(tid);
    const auto &fences = executionFences[tid];
    return !fences.empty() && fences.front()->seqNum < inst->seqNum;
}

void
InstructionQueue::completeValueProjections()
{
    if (readyValueProjections.empty() || processingValueProjections)
        return;
    processingValueProjections = true;
    // A wake may append to this same queue. Keep only blocked entries
    // in the consumed prefix and never hold a vector reference across it.
    size_t kept = 0;
    for (size_t i = 0; i < readyValueProjections.size(); ++i) {
        auto inst = std::move(readyValueProjections[i]);
        if (inst->isSquashed() || inst->isSquashedInIQ())
            continue;
        if (executionFenceBlocks(inst)) {
            readyValueProjections[kept++] = std::move(inst);
            continue;
        }
        // A bypass binding can read an early result before PRF writeback.
        const bool split = inst->renameValue.offsetQueued();
        const Tick available = split ? MaxTick : curTick();
        inst->prepareResultValues(12, available);
        inst->evaluateResultValues(available);
        panic_if(inst->getFault() != NoFault,
                 "Rename-result dependency projection faulted");
        if (split) {
            // One functional evaluation. The integer value becomes a
            // normal PRF source now. Its flags remain private until their
            // port-served action publishes the other destinations.
            const auto reg = inst->renamedDestIdx(0);
            panic_if(!reg->is(IntRegClass) || reg->isPinned() ||
                     !dependGraph.isProducer(reg->flatIndex(), inst) ||
                     !inst->hasResultValue(0) || inst->numDestRegs() < 2,
                     "Invalid projected integer destination");
            inst->writeResultValue(0);
            reg->decrNumPinnedWritesToComplete();
            inst->renameValue.publish();
            wakeDependents(reg);
            reg->recordValueReady(curTick());
            addIfReady(inst);
            continue;
        }
        inst->writeResultValues();
        inst->renameValue.publish();
        inst->setExecuted();
        wakeDependents(inst);
        iewStage->instToCommit(inst);
        cpu->wakeCPU();
        cpu->activityThisCycle();
    }
    readyValueProjections.resize(kept);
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

    // An early locked address needs the normal source dependency graph.
    // Keep the ROB's non-speculative grant independently of the IQ slot.
    auto &mem_dep = memDepUnit[new_inst->threadNumber];
    if (mem_dep.canProbeLockedAddress(new_inst)) {
        new_inst->lockedAddressProbe = true;
        insert(new_inst);
        return;
    }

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

unsigned
InstructionQueue::openExecution()
{
    // Merge translated addresses, FU releases and issued instructions.
    // Execution can enqueue further work, which is outside this snapshot.
    if (instsToExecute.size() > 1) {
        auto older = [](const auto &a, const auto &b) {
            return a->seqNum < b->seqNum;
        };
        if (!std::is_sorted(instsToExecute.begin(), instsToExecute.end(), older))
            std::sort(instsToExecute.begin(), instsToExecute.end(), older);
    }
    return readyCount();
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

unsigned
InstructionQueue::readyQueueFor(const DynInstPtr &inst)
{
    // AllocationGroup can be truncated on recovery. The dispatched
    // demand retains the original grouping while the member is queued.
    const auto &si = inst->staticInst;
    return listOrder.queueFor(inst->opClass(), si->executionService(),
        inst->issueSlots() && !inst->stageDemand.allocationGroup,
        si->actionTiming ? si->actionTiming->ports : 0,
        inst->portBinding.mask);
}

void
InstructionQueue::popCandidate(ListOrderIt &it)
{
    auto &heap = readyInsts[it->queue];
    if (!heap.top()->issueSlots()) {
        assert(zeroSlotReady);
        --zeroSlotReady;
    }
    assert(heap.top()->readyQueue == it->queue);
    if (const auto &inst = heap.top(); inst->portBinding.mask) {
        inst->iq->fuPool()->sharedPorts()->backlog.setCandidate(
            inst->portBinding.mask, false);
    }
    heap.top()->readyQueue = DynInst::NoReadyQueue;
    heap.pop();
    it = heap.empty() ? listOrder.advance(it, std::nullopt) :
        listOrder.advance(it, heap.top()->seqNum);
}

void
InstructionQueue::queueCandidate(const DynInstPtr &inst)
{
    if (inst->inReadyQueue() || inst->isSquashed())
        return;
    if (selecting) {
        // This wake was generated by a grant. It cannot alter a visible
        // heap head or take another slot in the current selection round.
        resourceDeferred.push_back(inst);
        return;
    }
    if (!stagedCandidateIndex.empty())
        cancelStagedCandidate(inst);
    const auto queue = readyQueueFor(inst);
    if (queue == readyInsts.size())
        readyInsts.emplace_back();
    assert(queue < readyInsts.size());
    panic_if(queue >= DynInst::NoReadyQueue, "Too many ready heaps");
    inst->readyQueue = queue;
    if (inst->portBinding.mask) {
        inst->iq->fuPool()->sharedPorts()->backlog.setCandidate(
            inst->portBinding.mask, true);
    }
    if (!inst->issueSlots())
        ++zeroSlotReady;
    // The op class alone says nothing about an override's ports, a
    // functional follower, or an action that needs its IQ credit back.
    // A common stop requires identical port and lane requirements. The
    // interval a successful grant would consume can vary by input.
    auto &heap = readyInsts[queue];
    bool compatible = false;
    if (heap.empty() || listOrder.uniform(queue)) {
        const auto &si = inst->staticInst;
        compatible = iqs.size() == 1 && inst->isInIQ() &&
            inst->issueSlots() && !inst->repFunctional() &&
            !inst->fusedLeader() && !inst->fusedFollower();
        if (compatible && !heap.empty() &&
            inst->portBinding.mask != heap.top()->portBinding.mask)
            compatible = false;
        if (compatible && !heap.empty()) {
            const auto &head = heap.top()->staticInst;
            if (si->actionTiming || head->actionTiming) {
                const auto &a = si->actionTiming;
                const auto &b = head->actionTiming;
                compatible = a && b && a->ports == b->ports &&
                    a->unit == b->unit && a->shared == b->shared;
            } else {
                const auto *a = si->nativeServiceTiming;
                const auto *b = head->nativeServiceTiming;
                compatible =
                    si->executionService() == head->executionService() &&
                    si->intExecutionFamily() == head->intExecutionFamily() &&
                    (a ? a->ports : 0) == (b ? b->ports : 0) &&
                    (a ? a->interval : 0) == (b ? b->interval : 0) &&
                    si->servicePortMask() == head->servicePortMask() &&
                    si->targetPort() == head->targetPort();
            }
        }
    }
    listOrder.offer(queue, inst->seqNum, heap.empty(), compatible);
    heap.push(inst);
}

void
InstructionQueue::processFUCompletion(const DynInstPtr &inst, FUPool *fu_pool,
                                      int fu_idx)
{
    DPRINTF(IQ, "Processing FU completion [sn:%llu]\n", inst->seqNum);
    assert(!cpu->switchedOut());
    // The CPU could have been sleeping until this op completed (*extremely*
    // long latency op).  Wake it if it was.  This may be overkill.
    panic_if(!wbOutstanding, "Execution completion without a grant");
    if (!internalAluWork.empty()) {
        auto it = internalAluWork.find(inst->seqNum);
        if (it != internalAluWork.end()) {
            if (!inst->isSquashed() && it->second.service.needsPort()) {
                completions.append(cpu->clockEdge(Cycles(1)),
                                   {inst, fu_pool, fu_idx, this});
                return;
            }
            internalAluWork.erase(it);
        }
    }
    --wbOutstanding;
    iewStage->wakeCPU();

    if (fu_pool) {
        assert(fu_idx > -1);
        fu_pool->freeUnitNextCycle(fu_idx);
    }

    // Delivery before Execute participates now. Post-selection work
    // remains in this receiver until the next execution point.
    readyForExecution(inst);
}

void
InstructionQueue::readyForExecution(const DynInstPtr &inst)
{
    auto &read = inst->operandRead;
    if (read.executing())
        read.complete();
    // Memory replay or a canceled endpoint still owes IEW.
    instsToExecute.push_back(inst);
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
    const auto last = loadWakeupSelections == 2 ?
        cpu->clockEdge(loadWakeupPredictionCycles + Cycles(1)) : first;
    loadPredictions.append(first, {inst, request, last});
    cpu->refreshPipelineWake();
}

bool
InstructionQueue::canSelectEarly(const DynInstPtr &inst) const
{
    return inst->isInIQ() && !inst->isSquashed() && !inst->isIssued() &&
        !inst->inReadyQueue() &&
        !inst->isExecuted() && inst->getFault() == NoFault &&
        !inst->isMemRef() && !inst->isControl() && !inst->isNonSpeculative() &&
        !inst->fusedLeader() && !inst->fusedFollower() &&
        !inst->renameValue.active() && !inst->hasMultipleSourceVersions() &&
        !inst->staticInst->intDivide().bytes &&
        inst->iq->fuPool()->route(inst) == FUPool::Route::Integer &&
        inst->iq->fuPool()->portMask(inst);
}

Tick
InstructionQueue::nextHint() const
{
    const Tick staged = stagedCandidates.empty() ? MaxTick :
        stagedCandidates.begin()->first;
    return std::min(loadPredictions.next(), staged);
}

Tick
InstructionQueue::nextSelectionDeadline()
{
    return std::min(nextCandidate(), nextHint());
}

Tick
InstructionQueue::nextExecutionDeadline() const
{
    return std::min({issued.next(), nextInteger,
        actionSteps.next(), reads[firstRead].due, completions.next(),
        resultCompletions.next(), arithmeticEnds.next(),
        divider ? divider->nextDeadline() : MaxTick});
}

void
InstructionQueue::scheduleFpEnd(const DynInstPtr &inst, Tick when)
{
    inst->fpDividerEnd = when;
    arithmeticEnds.append(when, {inst, cpu});
}

void
InstructionQueue::FpEnd::process()
{
    inst->fpDividerEnd = MaxTick;
    cpu->dividerStats.finish(true);
}

void
InstructionQueue::publishInteger()
{
    // Value bypass, completion and PRF write are separate observations.
    if (nextInteger > curTick())
        return;
    for (auto &queue : integerEndpoints) {
        if (queue.next() <= curTick())
            queue.drain(curTick());
    }
    // A callback can have appended to a previously visited queue.
    nextInteger = MaxTick;
    for (const auto &queue : integerEndpoints)
        nextInteger = std::min(nextInteger, queue.next());
}

void
InstructionQueue::deliver()
{
    const Tick now = curTick();
    if (divider)
        divider->deliver(now);
    publishInteger();
    arithmeticEnds.drain(now);
    resultCompletions.drain(now);
    actionSteps.drain(now);
    completions.drain(now);
    while (issued.next() <= now)
        readyForExecution(issued.take().inst);
}

bool
InstructionQueue::oneCycleResult(const DynInstPtr &inst, RegIndex source,
                                 RegIndex dest) const
{
    const auto *timing = inst->staticInst->actionTiming.get();
    if (!timing)
        return inst->iq->fuPool()->getOpLatency(inst) == Cycles(1);
    if (timing->resultLatency(source, dest) != 1)
        return false;
    // A second, slower edge to this result may already have consumed
    // part of its latency. Ignore inputs used only by other results.
    for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
        if (i == source || inst->renamedSrcIdx(i)->isAlwaysReady())
            continue;
        const auto latency = timing->resultLatency(i, dest);
        if (!latency)
            continue;
        const Tick ready = inst->sourceValueReadyAt(i);
        if (!inst->readySrcIdx(i) || ready > curTick() ||
            curTick() - ready < (latency - 1) * cpu->clockPeriod())
            return false;
    }
    return true;
}

void
InstructionQueue::probeForwardConsumers(const DynInstPtr &load, bool &indirect)
{
    if (load->numDestRegs() != 1 || load->isSquashed() ||
        load->wereResultsWoken() || load->getFault() != NoFault)
        return;
    const auto dest = load->renamedDestIdx(0);
    if (!dest->is(IntRegClass) || dest->isAlwaysReady() || dest->isPinned())
        return;
    auto issue = [this](const DynInstPtr &inst, RegIndex source) {
        if (!inst->isInIQ() || inst->isSquashed() || inst->isIssued() ||
            inst->isExecuted() || inst->inReadyQueue() ||
            !inst->operandRead.fresh() || inst->readySrcIdx(source) ||
            inst->getFault() != NoFault || inst->repFunctional() ||
            !inst->issueSlots() || inst->hasMultipleSourceVersions())
            return false;
        for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
            if (i != source && inst->srcRegIdx(i).is(IntRegClass) &&
                !inst->readySrcIdx(i) &&
                !inst->renamedSrcIdx(i)->isAlwaysReady())
                return false;
        }
        if (!inst->iq->fuPool()->grantForwardRead(cpu, inst))
            return false;
        auto &s = cpu->uopsDispatchedStats;
        ++(inst->isStoreData() ? s.modelForwardStore : s.modelForwardInteger);
        return true;
    };
    dependGraph.forEachDependent(dest->flatIndex(), load,
        [&](const DynInstPtr &inst, RegIndex source) {
            if (inst->isStoreData()) {
                issue(inst, source);
                return;
            }
            const auto &si = inst->staticInst;
            const auto *timing = si->actionTiming.get();
            const bool integer = timing ?
                inst->isInteger() && !inst->isFloating() &&
                !inst->isVector() &&
                (timing->launchInputs & (uint64_t(1) << source)) :
                si->executionService() == ExecutionService::IntegerAlu ||
                canSelectEarly(inst);
            if (!integer || inst->isMemRef() || si->intDivide().bytes ||
                inst->isControl() || inst->isNonSpeculative() ||
                inst->fusedLeader() || inst->fusedFollower() ||
                inst->renameValue.active() || !issue(inst, source))
                return;
            // One indirect grant per core edge. Follow the bound input
            // to each physical result, including sparse multi-output ops.
            if (!indirect || (timing && timing->foldedInputCycles &&
                cpu->usesFoldedInput(inst, timing->launchInputs)))
                return;
            for (RegIndex i = 0; indirect && i < inst->numDestRegs(); ++i) {
                const auto result = inst->renamedDestIdx(i);
                if (!result->is(IntRegClass) || result->isAlwaysReady() ||
                    result->isPinned())
                    continue;
                if (!oneCycleResult(inst, source, i))
                    continue;
                dependGraph.forEachDependent(result->flatIndex(), inst,
                    [&](const DynInstPtr &store, RegIndex input) {
                        if (indirect && store->isStoreData() &&
                            issue(store, input))
                            indirect = false;
                    });
            }
        });
}

void
InstructionQueue::validateReads()
{
    if (probesForwarding())
        iewStage->ldstQueue.probeForwarding(
            cpu->cyclesToTicks(loadWakeupPredictionCycles));
    // Grants can launch zero-delay work. No second selection this edge.
    if (actionSteps.next() <= curTick())
        actionSteps.drain(curTick());
    publishInteger();
    while (reads[firstRead].due <= curTick()) {
        auto &batch = reads[firstRead];
        for (auto &record : batch.records)
            validateOperand(record);
        batch.records.clear();
        batch.due = MaxTick;
        firstRead ^= 1;
        publishInteger();
    }
}

bool
InstructionQueue::selectionReady()
{
    return nextSelectionDeadline() <= curTick();
}

void
InstructionQueue::noIssue(uint64_t cycles)
{
    while (cycles) {
        const auto count = std::min<uint64_t>(
            cycles, std::numeric_limits<int>::max());
        iqStats.numIssuedDist.sample(0, count);
        cycles -= count;
    }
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
    cpu->refreshPipelineWake();
}

void
InstructionQueue::cancelStagedCandidate(const DynInstPtr &inst)
{
    const auto found = stagedCandidateIndex.find(inst->seqNum);
    if (found == stagedCandidateIndex.end())
        return;
    stagedCandidates.erase(found->second);
    stagedCandidateIndex.erase(found);
    cpu->refreshPipelineWake();
}

void
InstructionQueue::collectPredictedConsumers()
{
    assert(predictions.empty());
    const Tick now = curTick();
    while (loadPredictions.next() <= now) {
        auto hint = loadPredictions.take();
        const auto &producer = hint.inst;
        if (producer->isSquashed() || producer->getFault() != NoFault ||
            producer->wereResultsWoken() || now > hint.lastSelection ||
            !producer->savedRequest ||
            producer->savedRequest->mainReq() != hint.request)
            continue;

        const auto dest = producer->renamedDestIdx(0);
        const bool second = loadWakeupSelections == 2 && now == hint.lastSelection;
        dependGraph.forEachDependent(dest->flatIndex(), producer,
            [&](const DynInstPtr &inst, RegIndex source) {
                auto &read = inst->operandRead;
                if (!read.fresh() || inst->readySrcIdx(source) ||
                    !canSelectEarly(inst))
                    return;
                // Only one missing input can be predicted. Reserving its
                // hint also rejects a duplicate notice for this operation.
                for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
                    if (i != source && !inst->readySrcIdx(i) &&
                        !inst->renamedSrcIdx(i)->isAlwaysReady())
                        return;
                }
                if (read.hint())
                    predictions.push_back({inst, source, second});
            });

        if (now < hint.lastSelection) {
            const Tick last = hint.lastSelection;
            loadPredictions.append(last, std::move(hint));
        }
    }
    std::sort(predictions.begin(), predictions.end(),
        [](const auto &a, const auto &b) {
            return a.consumer->seqNum < b.consumer->seqNum;
        });
}

void
InstructionQueue::validateOperand(OperandReadEndpoint &endpoint)
{
    const auto &inst = endpoint.inst;
    auto &read = inst->operandRead;
    panic_if(!wbOutstanding,
             "Read endpoint without a matching grant");
    auto release = [&] {
        --wbOutstanding;
        endpoint.resource->finishOperation();
        if (!inst->isSquashedInIQ())
            inst->clearIssued();
    };
    if (inst->isSquashed() || read.cancelled()) {
        ++iqStats.loadHintCancels;
        if (!read.cancelled())
            read.cancel();
        release();
        return;
    }

    const bool available = inst->readyToIssue() &&
        endpoint.forwarding->availableAt(
            inst, {.port = endpoint.port}) <= curTick();
    read.readDue(available);
    if (read.executing()) {
        ++iqStats.loadHintStarts;
        inst->clearInIQ();
        endpoint.resource->startExecution(cpu, endpoint.forwarding, inst,
            endpoint.port, this, endpoint.start, endpoint.latency);
    } else {
        // Keep the consumed port cost and the original dependencies.
        release();
        ++iqStats.loadHintMisses;
        cpu->wakeCPU();
        addIfReady(inst);
    }
}

InstructionQueue::ActiveAluWork::ActiveAluWork(
    const DynInstPtr &owner, unsigned actions, unsigned lanes, FUPool *alu)
    : inst(owner), pool(alu ? alu : owner->iq->fuPool()), service(actions, lanes)
{}

bool
InstructionQueue::directionReady(const DynInstPtr &inst, bool early)
{
    const auto &op = static_cast<const X86ISA::X86StaticInst &>(*inst->macroop);
    const bool set = op.machInst.iclass == XED_ICLASS_STD;
    if (!set && op.machInst.iclass != XED_ICLASS_CLD)
        return true;
    if (early)
        return false;
    const auto it = serialWork.find(inst->seqNum);
    if (it != serialWork.end())
        return it->second.service.done();
    // Read the old renamed DF at the first member (Rddf). A write
    // of the same value has no extra serial interval or recovery.
    for (int i = 0; i < inst->numSrcRegs(); ++i) {
        if (inst->srcRegIdx(i) != X86ISA::cc_reg::Df)
            continue;
        const bool old = inst->getRegOperand(inst->staticInst.get(), i) &
                         X86ISA::DFBit;
        if (old == set)
            break;
        // Wait for the old direction's operations. Gate the read
        // itself so the younger string cannot consume DF before the
        // update's serial interval completes.
        const auto tid = inst->threadNumber;
        if (cpu->rob.isEmpty(tid) || cpu->rob.readHeadInst(tid) != inst)
            return false;
        for (auto *iq : iqs) {
            auto *pool = iq->fuPool();
            if (!pool->hasInternalAlu())
                continue;
            serialWork.emplace(inst->seqNum, ActiveSerial{
                inst, pool, SerialService(directionTransition(set)), true});
            return false;
        }
        panic("Direction update requires an integer execution pool");
    }
    return true;
}

InstructionQueue::AssistState
InstructionQueue::serviceAtHead(const DynInstPtr &inst, SerialProgram program)
{
    assert(!inst->isSquashed() && inst->isExecuted() && !inst->getFault());
    auto it = serialWork.find(inst->seqNum);
    if (it != serialWork.end()) {
        if (!it->second.service.done())
            return AssistState::Waiting;
        serialWork.erase(it);
        return AssistState::Done;
    }
    // The original operation released its queue entry at execution. Reserve
    // the sequencer only for a live, fault-free operation at the ROB head.
    for (auto *iq : iqs) {
        auto *pool = iq->fuPool();
        if (!pool->hasInternalAlu())
            continue;
        serialWork.emplace(inst->seqNum, ActiveSerial{
            inst, pool, SerialService(program)});
        return AssistState::Start;
    }
    panic("Serial service requires an integer execution pool");
}

const SerialService *
InstructionQueue::serialService(ThreadID tid) const
{
    for (const auto &[seq, work] : serialWork)
        if (work.inst->threadNumber == tid && !work.inst->isSquashed() &&
            !work.service.done())
            return &work.service;
    return nullptr;
}

bool
InstructionQueue::serialBlocked(ThreadID tid) const
{
    const auto *service = serialService(tid);
    return service && service->blocked();
}

bool
InstructionQueue::timestampReady(InstSeqNum seq, Tick deadline)
{
    panic_if(!nonSpecInsts.count(seq),
             "RDTSCP service requires a live non-speculative IQ entry");
    // RDTSCP executes 21 actions, including six functional members.
    const auto it = internalAluWork.try_emplace(seq, nonSpecInsts.at(seq), 15).first;
    if (!it->second.service.ready(curTick(), deadline))
        return false;
    internalAluWork.erase(it);
    return true;
}

void
InstructionQueue::collectCandidates()
{
    // Wake elapsed forwarding paths before merging predicted consumers
    // and replays. Only a change in IQ capacity can unblock re-admission.
    while (!stagedCandidates.empty() &&
           stagedCandidates.begin()->first <= curTick()) {
        auto it = stagedCandidates.begin();
        auto inst = it->second;
        stagedCandidateIndex.erase(inst->seqNum);
        stagedCandidates.erase(it);
        if (inst->isSquashed() || inst->isIssued())
            continue;
        if (FUPool::explicitAction(inst)) {
            addIfReady(inst);
            continue;
        }
        // The path already passed the memory-dependence check.
        auto &read = inst->operandRead;
        if (!read.waiting() || read.inputsReady())
            queueCandidate(inst);
    }
    collectPredictedConsumers();

    if (!admissionChanged)
        return;
    admissionChanged = false;
    size_t waiting = admissionWaitMemInsts.size();
    if (waiting > 1)
        admissionWaitMemInsts.sort([](const auto &a, const auto &b) {
            return a->seqNum < b->seqNum;
        });
    // A rejected candidate may rejoin at the tail. Visit it once per pass.
    while (waiting) {
        auto replay = std::move(admissionWaitMemInsts.front());
        admissionWaitMemInsts.pop_front();
        --waiting;
        addReadyMemInst(replay);
    }
}

void
InstructionQueue::resolveRedirect(ThreadID tid, InstSeqNum branch)
{
    if (cpu->frontend)
        redirects[tid].resolve(branch, curTick(),
                               cpu->clockEdge(redirectFeedback));
}

void
InstructionQueue::deferCandidate(ListOrderIt &order)
{
    resourceDeferred.push_back(readyInsts[order->queue].top());
    popCandidate(order);
}

int
InstructionQueue::matchSpecial(const DynInstPtr &inst, Tick &next,
                               Cycles &retry, Cycles &latency,
                               Cycles &repInterval)
{
    int unit = FUPool::NoNeedFU;
    const auto service = inst->staticInst->executionService();
    const bool counter = service == ExecutionService::PerfCounterRead;
    const bool clock_read = cpu->frontend &&
                            service == ExecutionService::TimestampRead;
    if (cpu->resultForwarding)
        next = cpu->resultForwarding->availableAt(inst, {.port = 12});
    if (cpu->resultForwarding && next > curTick()) {
        unit = FUPool::NoFreeFU;
    } else if (cpu->frontend && inst->macroop && inst->isFirstMicroop() &&
               inst->staticInst->microopRole() == MicroopRole::RepControl) {
        const auto &grant = repGrant[inst->threadNumber];
        if (inst->seqNum > grant.owner && cpu->curCycle() < grant.next) {
            unit = FUPool::ServiceBusy;
            retry = grant.next;
        } else {
            latency = inst->repSetupLatency(repInterval);
        }
    } else if (clock_read) {
        const auto &grant = tscGrant[inst->threadNumber];
        const auto nextRead = std::max(nextTscGrant, grant.next);
        if (cpu->curCycle() < nextRead) {
            unit = FUPool::ServiceBusy;
            retry = nextRead;
        } else if (grant.owner && inst->seqNum > grant.owner) {
            unit = FUPool::ServiceBusy;
            retry = cpu->curCycle() + Cycles(1);
        } else {
            latency = Cycles(19);
        }
    } else if (counter) {
        if (cpu->curCycle() < nextRdpmcGrant) {
            unit = FUPool::ServiceBusy;
            retry = nextRdpmcGrant;
        } else {
            latency = rdpmcLatency;
        }
    }
    return unit;
}

void
InstructionQueue::launchUnit(const DynInstPtr &inst, int unit, Cycles latency,
                             Cycles repInterval)
{
    auto *pool = inst->iq->fuPool();
    const auto service = inst->staticInst->executionService();
    const bool counter = service == ExecutionService::PerfCounterRead;
    const bool clock_read = cpu->frontend &&
                            service == ExecutionService::TimestampRead;
    if (repInterval)
        repGrant[inst->threadNumber] = {
            inst->seqNum, cpu->curCycle() + repInterval};
    if (cpu->frontend && inst->macroop && inst->isFirstMicroop() &&
        inst->staticInst->microopRole() == MicroopRole::RepControl) {
        const auto path = inst->repService();
        const unsigned actions = path.steeringActions();
        if (actions) {
            assert(latency > Cycles(1));
            // Concurrent steering lanes can overlap the select latency.
            // The completion event cannot publish before the last grant.
            const auto lanes = divCeil(actions, unsigned(latency) - 1);
            for (auto *iq : iqs) {
                auto *alu = iq->fuPool();
                if (!alu->hasInternalAlu())
                    continue;
                auto &work = internalAluWork.try_emplace(
                    inst->seqNum, inst, actions, lanes, alu).first->second;
                work.descendingString = path.backwards;
                break;
            }
            panic_if(!internalAluWork.count(inst->seqNum),
                     "String setup requires an integer execution pool");
        }
    }
    if (counter)
        nextRdpmcGrant = cpu->curCycle() + rdpmcIssueInterval;
    if (clock_read) {
        // The clock read itself has no ALU port. The four half-word
        // operations and twelve internal grants account for 16 actions.
        nextTscGrant = cpu->curCycle() + Cycles(26);
        internalAluWork.try_emplace(inst->seqNum, inst, 12);
        // Allow one timestamp to issue ahead of older unretired
        // work. A subsequent read needs this sample's turn in order.
        const auto tid = inst->threadNumber;
        const auto &members = instList[tid];
        tscGrant[tid].owner =
            !members.empty() && members.front()->seqNum < inst->seqNum ?
            inst->seqNum : 0;
    }
    if (unit >= 0 && cpu->resultForwarding) {
        cpu->resultForwarding->dispatched(inst, unit, latency);
        // Fast Adder bypass precedes ordinary completion by one edge.
        if (inst->staticInst->usesFpAddService() && latency == Cycles(3) &&
            !inst->staticInst->isArchitecturalX87()) {
            inst->completionNotBefore = cpu->clockEdge(latency);
            latency = Cycles(2);
        }
    }
    if (latency == Cycles(1)) {
        issued.append(cpu->clockEdge(issueDelay), {inst});
        if (unit >= 0)
            pool->freeUnitNextCycle(unit);
        if (unit == FUPool::NoCapableFU)
            inst->setNoCapableFU();
    } else {
        ++wbOutstanding;
        FUPool *release = nullptr;
        if (unit >= 0) {
            if (pool->isPipelined(inst))
                pool->freeUnitNextCycle(unit);
            else
                release = pool;
        }
        completions.append(cpu->clockEdge(latency),
                           {inst, release, unit, this});
    }
}

void
InstructionQueue::finishSelection(unsigned total_issued)
{
    selecting = false;
    for (auto &offer : predictions) {
        auto &progress = offer.consumer->operandRead;
        if (progress.predicted()) {
            progress.expire();
            if (offer.consumer->readyToIssue())
                addIfReady(offer.consumer);
        }
    }
    predictions.clear();
    // A memory candidate has already passed the dependence check.
    // Preserve that decision even if a different age reclaimed its IQ.
    for (const auto &deferred : resourceDeferred) {
        if (deferred->isMemRef() && !deferred->isInIQ())
            addReadyMemInst(deferred);
        else
            queueCandidate(deferred);
    }
    resourceDeferred.clear();
    iqStats.numIssuedDist.sample(total_issued);
    if (total_issued || (admissionChanged && !admissionWaitMemInsts.empty()))
        cpu->activityThisCycle();
}

std::optional<InstructionQueue::IssueWait>
InstructionQueue::tryIssue(const DynInstPtr &inst,
                           const PredictedConsumer *hint)
{
    using Route = FUPool::Route;
    const bool early = hint != nullptr;
    const bool serial = cpu->frontend && inst->isFirstMicroop() &&
        inst->macroop && inst->macroop->usesMicrocodeService();
    if (serial && !directionReady(inst, early)) {
        cpu->activityThisCycle();
        return IssueWait{};
    }
    // Match once. The divider and getUnit may already consume a
    // resource on success, so there is no speculative second pass.
    auto *pool = inst->iq->fuPool();
    const auto route = pool->route(inst);
    FUPool::IntegerMatch match;
    int unit = FUPool::NoNeedFU;
    Tick next = MaxTick;
    Cycles retry(0), latency(1), repInterval(0);
    if (route == Route::Explicit) {
        unit = pool->matchAction(cpu, inst,
            TimedAction::capturedSteps(inst), next);
    } else if (route == Route::Integer) {
        const auto source = early ? hint->source :
            std::numeric_limits<RegIndex>::max();
        match = pool->matchInteger(cpu, inst, next, source);
        if (!early || match.resource)
            ++iqIOStats.intAluAccesses;
        if (!match.resource)
            unit = match.serviceBusy ? FUPool::ServiceBusy : FUPool::NoFreeFU;
    } else if (route == Route::Divide) {
        ++iqIOStats.intAluAccesses;
        unit = pool->grantDivide(cpu, inst, this, inst->iq->queueIndex(),
                                 retry);
    } else if (pool->needsUnit(inst) && !inst->repFunctional()) {
        unit = pool->getUnit(cpu, inst, cpu->curCycle(), latency,
            next, retry, inst->isStore() && !inst->isStoreAddress(),
            inst->isControl() && inst->opClass() == IntAluOp);
        if (inst->isFloating())
            ++iqIOStats.fpAluAccesses;
        else if (inst->isVector())
            ++iqIOStats.vecAluAccesses;
        else
            ++iqIOStats.intAluAccesses;
    } else {
        unit = matchSpecial(inst, next, retry, latency, repInterval);
    }

    if (unit == FUPool::NoFreeFU || unit == FUPool::ServiceBusy) {
        IssueWait wait;
        if (unit == FUPool::ServiceBusy) {
            if (route == Route::Explicit) {
                assert(next != MaxTick && next > curTick());
                retry = cpu->curCycle() + cpu->ticksToCycles(next - curTick());
            }
            wait.service = retry;
        }
        if (next != MaxTick && next > curTick() &&
            (route != Route::Explicit || next > cpu->clockEdge(Cycles(1)))) {
            wait.candidate = next;
            wait.forwarding = route != Route::Explicit;
        }
        return wait;
    }

    // Grant now. A later failed read cannot refund this port.
    if (serial) {
        auto it = serialWork.find(inst->seqNum);
        if (it != serialWork.end() && it->second.direction)
            serialWork.erase(it);
    }
    if (route == Route::Explicit) {
        inst->operandRead.reserveRead();
        const unsigned extra = pool->grantAction(cpu, inst, unit);
        cancelStagedCandidate(inst);
        acquireAction(inst).grant(inst, unit, extra);
    } else if (route == Route::Integer) {
        if (early) {
            ++iqStats.loadHintGrants;
            if (hint->secondChance)
                ++iqStats.secondLoadHintGrants;
            inst->operandRead.reserveRead();
        } else {
            inst->operandRead.launch();
            if (inst->firstIssue != Tick(-1))
                ++iqStats.actionRegrants;
        }
        ++wbOutstanding;
        pool->grantInteger(cpu, inst, this, match);
    } else if (route == Route::Divide) {
        inst->operandRead.launch();
        ++wbOutstanding;
    } else {
        // LSQ / MemDepUnit own repeatable address grants.
        if (!inst->isMemRef())
            inst->operandRead.launch();
        launchUnit(inst, unit, latency, repInterval);
    }

    return std::nullopt;
}

void
InstructionQueue::retainCandidate(ListOrderIt &order, const DynInstPtr &inst,
                                 const IssueWait &wait)
{
    ++iqStats.statFuBusy[inst->opClass()];
    ++iqStats.fuBusy[inst->threadNumber];
    if (wait.service && order->serviceReady) {
        order->serviceReady = wait.service;
        ++order;
    } else if (wait.candidate != MaxTick) {
        if (wait.forwarding)
            cpu->resultForwarding->recordDeferred();
        if (inst->operandRead.candidate())
            inst->operandRead.delay();
        scheduleStagedCandidate(inst, wait.candidate);
        popCandidate(order);
    } else {
        deferCandidate(order);
    }
}

unsigned
InstructionQueue::recordGrant(const DynInstPtr &inst)
{
    inst->setIssued();
    const unsigned slots = inst->issueSlots();
    iqStats.instsIssued += slots;
    iqStats.iqIssuedOps[inst->iq->queueIndex()] += slots;
    ++iqStats.issuedInstType[inst->threadNumber][inst->opClass()];
    cpu->recoveryStats.issued(inst);
    if (inst->firstIssue != Tick(-1))
        ++cpu->uopsIssuedStats.iqReissues;
#if TRACING_ON
    inst->issueTick = curTick() - inst->fetchTick;
#endif
    if (inst->firstIssue == Tick(-1))
        inst->firstIssue = curTick();
    const bool retain = inst->operandRead.reading() ||
        inst->divisionManaged || (cpu->frontend &&
        (inst->iq->categoryMask(inst) & IQUnit::LoadCategoryMask));
    if (!retain)
        inst->clearInIQ();
    return slots;
}

void
InstructionQueue::scheduleReadyInsts()
{
    collectCandidates();
    if (!hasReadyInsts() && predictions.empty()) {
        noIssue();
        return;
    }

    // Freeze the frontier before the first port grant. New wakes wait
    // until finishSelection, even when a grant produces a value now.
    resourceDeferred.clear();
    selecting = true;
    auto order = listOrder.begin();
    const auto end = listOrder.end();
    auto prediction = predictions.begin();
    const Tick residence = uint64_t(dispatchToSelect) * cpu->clockPeriod();

    unsigned total_issued = 0;
    for (auto &[seq, work] : internalAluWork) {
        if (total_issued >= totalWidth)
            break;
        if (!work.service.needsPort() || work.inst->isSquashed())
            continue;
        for (unsigned lane = 0; lane < work.service.width &&
             total_issued < totalWidth && work.service.needsPort(); ++lane) {
            const auto ports = work.descendingString ?
                work.service.descendingPorts() : 0;
            const int port = work.pool->grantInternalAlu(cpu, ports);
            if (port < 0)
                break;
            work.service.grant();
            ++total_issued;
            ++iqStats.instsIssued;
            ++iqIOStats.intAluAccesses;
            cpu->recordPortGrant(work.inst, port, true);
            cpu->recordExecutionStart(work.inst);
        }
    }
    for (auto &[seq, work] : serialWork) {
        if (work.inst->isSquashed() || work.service.done())
            continue;
        auto p = work.service.advance();
        cpu->recordMicrocodeProgress(work.inst->threadNumber, p);
        while (work.service.needsPort() && total_issued < totalWidth) {
            const int port = work.pool->grantInternalAlu(
                cpu, work.service.portMask());
            if (port < 0)
                break;
            work.service.grant();
            ++total_issued;
            ++iqStats.instsIssued;
            ++iqIOStats.intAluAccesses;
            cpu->recordPortGrant(work.inst, port, true);
            cpu->recordExecutionStart(work.inst);
        }
    }

    while ((prediction != predictions.end() || order != end) &&
           (total_issued < totalWidth || zeroSlotReady)) {
        // A prediction is a one-pass offer. Only a regular candidate
        // owns a heap position and can be deferred or stop its class.
        const PredictedConsumer *hint = nullptr;
        if (prediction != predictions.end() && (order == end ||
            prediction->consumer->seqNum < order->oldestInst)) {
            hint = &*prediction++;
        }
        const bool early = hint != nullptr;
        DynInstPtr inst = early ? hint->consumer :
            readyInsts[order->queue].top();
        assert(early || inst->seqNum == order->oldestInst);
        if (!early && order->held(cpu->curCycle()) &&
            !inst->isSquashed() && !inst->isIssued()) {
            ++order;
            continue;
        }
        if (!early) {
            if (inst->isFloating())
                ++iqIOStats.fpInstQueueReads;
            else if (inst->isVector())
                ++iqIOStats.vecInstQueueReads;
            else
                ++iqIOStats.intInstQueueReads;
        }
        if (inst->isSquashed() || inst->isIssued() ||
            (early && !inst->isInIQ())) {
            if (!early) {
                popCandidate(order);
                if (inst->isSquashed())
                    ++iqStats.squashedInstsIssued;
            }
            continue;
        }

        if (residence && inst->dispatchTick != MaxTick &&
            curTick() - inst->dispatchTick < residence) {
            // Only a single thread has a common dispatch frontier.
            if (numThreads == 1)
                break;
            if (!early)
                deferCandidate(order);
            continue;
        }
        if (inst->isLoad() &&
            redirects[inst->threadNumber].blocks(inst->seqNum, curTick())) {
            if (!early)
                deferCandidate(order);
            continue;
        }
        if (executionFenceBlocks(inst)) {
            ++iqStats.executionFenceBlocked;
            // Predictions and ordinary heads are merged in age order.
            // finishSelection still expires unused predictions.
            if (numThreads == 1)
                break;
            if (!early)
                deferCandidate(order);
            continue;
        }
        if (total_issued + inst->issueSlots() > totalWidth) {
            if (!early)
                deferCandidate(order);
            continue;
        }
        if (!inst->isInIQ()) {
            if (auto *replacement = findOrReclaimIQ(inst))
                restoreAllocation(replacement, inst);
            if (!inst->isInIQ()) {
                if (!early)
                    deferCandidate(order);
                continue;
            }
        }

        if (const auto wait = tryIssue(inst, hint)) {
            if (!early)
                retainCandidate(order, inst, *wait);
            continue;
        }
        if (!early)
            popCandidate(order);
        total_issued += recordGrant(inst);
    }
    finishSelection(total_issued);
}

bool
InstructionQueue::completeLockedBarrier(const DynInstPtr &inst)
{
    // Commit already checked the ROB head and the store drain. This is
    // the no-operand mfence micro-op in a locked sequence. Complete its
    // ordinary dependency lifecycle here without a second grant to IEW.
    auto it = nonSpecInsts.find(inst->seqNum);
    panic_if(it == nonSpecInsts.end() || it->second != inst ||
             !inst->isInternalLockedBarrier() || inst->numSrcRegs() ||
             inst->numDestRegs() || inst->memOpDone() || inst->isIssued(),
             "Invalid locked barrier [sn:%llu] registered=%d operands=%u/%u "
             "done=%d resident=%d issued=%d",
             inst->seqNum, it != nonSpecInsts.end() && it->second == inst,
             inst->numSrcRegs(), inst->numDestRegs(), inst->memOpDone(),
             inst->isInIQ(), inst->isIssued());
    // The lock controller consumes an entry and a release action. Use
    // the same physical ports as sequencer work. Failure to reserve a
    // lane leaves the instruction and all its dependencies untouched.
    for (auto *iq : iqs) {
        auto *pool = iq->fuPool();
        if (!pool->hasInternalAlu())
            continue;
        const int port = pool->grantInternalAlu(
            cpu, inst->isFirstMicroop() ? 1u << 6 : 0);
        if (port < 0)
            return false;
        cpu->recordPortGrant(inst, port, true);
        cpu->recordExecutionStart(inst);
        break;
    }
    nonSpecInsts.erase(it);
    inst->setAtCommit();
    inst->setIssued();
    // An older replay can reclaim the scheduler allocation before the
    // barrier reaches the ROB head. It then holds only its grant and
    // dependency records.
    if (inst->isInIQ())
        inst->clearInIQ();
    inst->execute();
    inst->setExecuted();
    wakeDependents(inst);
    return true;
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

    if ((*inst_it).second->lockedAddressProbe) {
        // No early issue, or still translating? The original issue sees
        // isAtCommit() and now performs the ordered read itself. Only a
        // discarded probe needs to re-enter the scheduler.
        memDepUnit[tid].replayOne((*inst_it).second);
    } else if (!(*inst_it).second->isMemRef()) {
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
    // Only active heaps have dependency-ready heads. Memory operations
    // retain their original OpClass grouping.
    for (const auto &head : listOrder)
        consider(readyInsts[head.queue].top());
    return std::min(oldest, iewStage->ldstQueue.oldestPendingLoad(tid));
}

void
InstructionQueue::commit(const InstSeqNum &inst, ThreadID tid)
{
    DPRINTF(IQ, "[tid:%i] Committing instructions older than [sn:%llu]\n",
            tid,inst);

    auto &members = instList[tid];
    while (!members.empty() && members.front()->seqNum <= inst) {
        admissionChanged |= !admissionWaitMemInsts.empty();
        members.pop_front();
    }
    auto &grant = tscGrant[tid];
    if (grant.owner && (members.empty() ||
                        members.front()->seqNum >= grant.owner)) {
        grant.owner = 0;
        // With one read in flight, the next sampling opportunity is
        // nine cycles after the older work clears the commit frontier.
        grant.next = cpu->curCycle() + Cycles(9);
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
    assert(!completed_inst->isSquashed());

    // Tell the memory dependence unit to wake any dependents on this
    // instruction if it is a memory instruction.  Also complete the memory
    // instruction at this point since we know it executed without issues.
    ThreadID tid = completed_inst->threadNumber;
    releaseExecutionFences(tid);
    if (complete_memory && completed_inst->isMemRef() &&
        !completed_inst->memOpDone()) {
        memDepUnit[tid].completeInst(completed_inst);

        DPRINTF(IQ, "Completing mem instruction PC: %s [sn:%llu]\n",
                completed_inst->pcState(), completed_inst->seqNum);

        if (completed_inst->isInIQ())
            completed_inst->clearInIQ();
        completed_inst->memOpDone(true);
    } else if (complete_memory && !completed_inst->memOpDone() &&
               (completed_inst->isReadBarrier() ||
                completed_inst->isWriteBarrier())) {
        // A fence may have published all its register results (including
        // an empty destination list) before writeback. Barrier release
        // belongs to the memory dependency lifecycle, exactly once.
        memDepUnit[tid].completeInst(completed_inst);
        completed_inst->memOpDone(true);
    }

    int dependents = 0;
    // A previous speculative wakeup does not complete memory dependencies.
    if (completed_inst->wereResultsWoken()) {
        completeValueProjections();
        return 0;
    }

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
    if (ready_inst->isMemRef() || ready_inst->operandRead.candidate() ||
        ready_inst->operandRead.inputsReady())
        queueCandidate(ready_inst);
}

void
InstructionQueue::rescheduleMemInst(const DynInstPtr &resched_inst)
{
    DPRINTF(IQ, "Rescheduling mem inst [sn:%llu]\n", resched_inst->seqNum);

    // Reset DTB translation state
    resched_inst->translationTicket = 0;
    resched_inst->translationStarted(false);
    resched_inst->translationCompleted(false);

    resched_inst->clearCanIssue();
    memDepUnit[resched_inst->threadNumber].reschedule(resched_inst);
}

void
InstructionQueue::replayMemInst(const DynInstPtr &replay_inst)
{
    replayOneMemInst(replay_inst);
}

bool
InstructionQueue::replayOneMemInst(const DynInstPtr &replay_inst)
{
    return memDepUnit[replay_inst->threadNumber].replayOne(replay_inst);
}

void
InstructionQueue::resumeTranslation(const DynInstPtr &inst)
{
    inst->setIssued();
    instsToExecute.push_back(inst);
    ++iqStats.translationResumes;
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
InstructionQueue::getWaitingCount(ThreadID tid) const
{
    unsigned count = 0;
    for (auto iq : iqs) count += iq->getWaitingCount(tid);
    return count;
}

void
InstructionQueue::squash(ThreadID tid)
{
    DPRINTF(IQ, "[tid:%i] Starting to squash instructions in "
            "the IQ.\n", tid);

    // Read instruction sequence number of last instruction out of the
    // stage link.
    squashedSeqNum[tid] = fromCommit->commitInfo[tid].doneSeqNum;
    redirects[tid].squashAfter(squashedSeqNum[tid]);
    if (repGrant[tid].owner > squashedSeqNum[tid])
        repGrant[tid] = {};
    if (tscGrant[tid].owner > squashedSeqNum[tid])
        tscGrant[tid] = {};
    auto &fences = executionFences[tid];
    while (!fences.empty() && fences.back()->seqNum > squashedSeqNum[tid])
        fences.pop_back();
    for (auto it = internalAluWork.upper_bound(squashedSeqNum[tid]);
         it != internalAluWork.end();) {
        if (it->second.inst->threadNumber == tid)
            it = internalAluWork.erase(it);
        else
            ++it;
    }
    for (auto it = serialWork.upper_bound(squashedSeqNum[tid]);
         it != serialWork.end();) {
        if (it->second.inst->threadNumber == tid)
            it = serialWork.erase(it);
        else
            ++it;
    }

    loadPredictions.discardIf([tid, cutoff = squashedSeqNum[tid]](
            const LoadPrediction &hint) {
        return hint.inst->threadNumber == tid && hint.inst->seqNum > cutoff;
    });
    for (auto it = stagedCandidates.begin(); it != stagedCandidates.end();) {
        const auto &inst = it->second;
        if (inst->threadNumber == tid && inst->seqNum > squashedSeqNum[tid]) {
            stagedCandidateIndex.erase(inst->seqNum);
            it = stagedCandidates.erase(it);
        } else {
            ++it;
        }
    }
    cpu->refreshPipelineWake();
    cancelReservations(tid, squashedSeqNum[tid]);

    doSquash(tid);
    admissionChanged |= !admissionWaitMemInsts.empty();

    // Also tell the memory dependence unit to squash.
    memDepUnit[tid].squash(squashedSeqNum[tid], tid);
}

void
InstructionQueue::doSquash(ThreadID tid)
{
    auto &members = instList[tid];
    size_t index = members.size();

    DPRINTF(IQ, "[tid:%i] Squashing until sequence number %i!\n",
            tid, squashedSeqNum[tid]);

    // Squash any instructions younger than the squashed sequence number
    // given.
    while (index && members[index - 1]->seqNum > squashedSeqNum[tid]) {
        DynInstPtr squashed_inst = members[--index];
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
            squashed_inst->isSquashedInIQ())
            continue;
        if (cpu->resultForwarding && !squashed_inst->isIssued())
            cpu->resultForwarding->release(squashed_inst);

        squashed_inst->translationTicket = 0;
        if (squashed_inst->lockedAddressProbe &&
            nonSpecInsts.erase(squashed_inst->seqNum)) {
            ++iqStats.squashedNonSpecRemoved;
        }
        auto &read = squashed_inst->operandRead;
        const bool pendingRead = read.reading();
        if (auto *action = squashed_inst->timedAction) {
            action->cancel(squashed_inst);
            releaseAction(squashed_inst, action);
        } else if (!read.cancelled() && !read.completed()) {
            // A granted integer read still owns its endpoint. It returns
            // the in-flight and writeback credits when the endpoint drains.
            read.cancel();
        }
        // End arithmetic activity. The divider interval and execution
        // port grants remain consumed.
        if (squashed_inst->fpDividerEnd != MaxTick) {
            arithmeticEnds.withdraw(squashed_inst->fpDividerEnd, squashed_inst);
            squashed_inst->fpDividerEnd = MaxTick;
            cpu->dividerStats.finish(true);
        }
        if (!squashed_inst->isIssued() || squashed_inst->divisionManaged ||
            pendingRead ||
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
            if (is_acq_rel || squashed_inst->lockedAddressProbe ||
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
        // A skipped suffix must stay intact. A numeric cursor also works
        // after deque erasure invalidates the iterators.
        if (index + 1 == members.size())
            members.pop_back();
        else
            members.erase(members.begin() + index);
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
            if (forwarding)
                new_inst->bindSegmentSources(src_reg_idx, *forwarding);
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
    if (inst->operandRead.reading() || inst->operandRead.cancelled())
        return;
    auto &value = inst->renameValue;
    if (value.active() && !value.flagsOnly()) {
        const bool split = value.offsetWaiting();
        if ((value.deferred() || split) && inst->readyToIssue() &&
            !inst->isSquashed()) {
            value.wake();
            if (!split)
                inst->setIssued();
            readyValueProjections.push_back(inst);
        }
        return;
    }
    if (inst->isSquashed() || inst->isIssued() || inst->inReadyQueue())
        return;

    if (FUPool::explicitAction(inst)) {
        if (!TimedAction::inputsAvailable(inst))
            return;
    } else if (!inst->readyToIssue()) {
        return;
    }
    if (inst->isMemRef()) {
        memDepUnit[inst->threadNumber].regsReady(inst);
        return;
    }
    if (inst->operandRead.inputsReady())
        queueCandidate(inst);
}

void
InstructionQueue::dumpLists()
{
    for (const auto &head : listOrder)
        cprintf("Ready list %u size: %i\n", head.queue,
                readyInsts[head.queue].size());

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
        cprintf("%i heap:%u OpClass:%i [sn:%llu] ", i, list_order_it->queue,
                readyInsts[list_order_it->queue].top()->opClass(),
                list_order_it->oldestInst);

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
