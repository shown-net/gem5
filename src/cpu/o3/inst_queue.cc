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
      ADD_STAT(reservedSlots, statistics::units::Count::get(),
               "Scheduler slots reserved, counting a shared entry once"),
      ADD_STAT(releasedSlots, statistics::units::Count::get(),
               "Scheduler slots released by issue or cancellation"),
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
    ++residentCount[inst->threadNumber];
    *allocationChanged = true;
}

void
IQUnit::remove(const DynInstPtr &inst)
{
    assert(inst->iq == this && inst->iqClaim.resident());
    assert(residentCount[inst->threadNumber]);
    --residentCount[inst->threadNumber];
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
    ++releasedSlots;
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
    reservedSlots += slots;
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
    *allocationChanged = true;
}

unsigned
IQUnit::categoryMask(const DynInstPtr &inst) const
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
           (data ? 4u : 0u) | (math ? 8u : 0u) | (address ? 16u : 0u);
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
    releasedSlots += slots;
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

void
InstructionQueue::scheduleInteger(IntegerEndpoint endpoint, Tick when)
{
    const auto kind = static_cast<unsigned>(endpoint.kind);
    integerEndpoints.at(kind).append(when, std::move(endpoint));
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
    std::optional<Tick> deadline;
    unsigned port = 0;
    std::vector<RegVal> inputs;
    uint64_t completedComputations = 0;
    uint64_t capturedComputations = 0;
    uint64_t pendingOutputs = 0;
    uint64_t unannounced = 0;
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
        panic_if(deadline, "Duplicate instruction action deadline");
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
        ++queue.iqStats.actionReadMisses;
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
                    paths->availableAt(inst, port, nullptr,
                        std::numeric_limits<RegIndex>::max(), comp.inputs,
                        false, &comp) : curTick();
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
                unannounced |= comp.outputs;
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
            auto emit = [&] {
                if (unannounced) {
                    queue.announceFixedResults(inst, unannounced);
                    unannounced = 0;
                }
                next = std::min(next, publish(inst, false));
            };
            read.resultDue();
            emit();
        }
        if (!inst->isSquashed() && next != MaxTick)
            schedule(inst, next);
    }

    void captureEdges(const DynInstPtr &inst)
    {
        auto *cpu = queue.cpu;
        const auto &timing = *inst->staticInst->actionTiming;
        panic_if(!inst->staticInst->edgeActionIsPure() &&
                 !inst->staticInst->edgeActionDeferred(),
                 "Operand-edge action has no evaluation policy");
        if (cpu->resultForwarding)
            cpu->resultForwarding->dispatched(
                inst, port, Cycles(timing.executionCycles));
        auto times = operandDeadlines(
            inst->numDestRegs(), curTick(), timing.executionCycles,
            cpu->clockPeriod(), timing.edges, [&](unsigned src) {
                Tick available = inst->sourceValueReadyAt(src);
                if (cpu->resultForwarding) {
                    const Tick path = cpu->resultForwarding->availableAt(
                        inst, port, nullptr,
                        std::numeric_limits<RegIndex>::max(),
                        uint64_t(1) << src);
                    available = std::max(available, path);
                }
                return available;
            });
        const Tick first = *std::min_element(times.begin(), times.end());
        const bool deferred = inst->staticInst->edgeActionDeferred();
        panic_if(deferred && !std::all_of(times.begin(), times.end(),
                 [first](Tick tick) { return tick == first; }),
                 "Effectful operand-edge action requires one deadline");
        inst->prepareEdgeResultValues(port, std::move(times));
        if (!deferred) {
            inst->evaluateResultValues(MaxTick, &inputs);
            if (inst->getFault() != NoFault)
                return;
            queue.announceFixedResults(inst);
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
                 cpu->resultForwarding->availableAt(inst, port, nullptr,
                    std::numeric_limits<RegIndex>::max(), needed) <= curTick());
            validate(inst, available);
            if (!read.executing())
                return;
            cpu->recordExecutionStart(inst);
            sample(inst, needed);
            pendingOutputs = maskFor(inst->numDestRegs());
            if (!timing.edges.empty()) {
                captureEdges(inst);
            } else {
                const Tick due = cpu->clockEdge(Cycles(timing.publishAt));
                inst->prepareResultValues(port, due, due);
                queue.announceFixedResults(inst);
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

    uint64_t capturedSteps() const { return capturedComputations; }

    bool inputsAvailable(const DynInstPtr &inst) const
    {
        const auto &timing = *inst->staticInst->actionTiming;
        if (timing.named.empty()) {
            if (!FUPool::inputsReady(inst, timing.launchInputs))
                return false;
        } else {
            // The last source wake can run inside a producer's writeback,
            // before it updates its forwarding path. Check the path in
            // matchAction(), after writeback and with a concrete port.
            auto missing = maskFor(timing.named.size()) &
                ~capturedComputations;
            while (missing) {
                const auto &step = timing.named[findLsbSet(missing)];
                if (FUPool::inputsReady(inst, step.inputs))
                    break;
                missing &= missing - 1;
            }
            if (!missing)
                return false;
        }
        return true;
    }

    void grant(const DynInstPtr &inst, unsigned new_port)
    {
        port = new_port;
        if (inst->firstIssue == Tick(-1)) {
            ++queue.wbOutstanding;
            inputs.resize(inst->numSrcRegs());
            if (!inst->staticInst->actionTiming->named.empty())
                inst->prepareNamedResultValues(port);
        } else {
            ++queue.iqStats.actionRegrants;
            if (deadline) {
                queue.actionSteps.withdrawIf(*deadline,
                [this](const Step &step) { return step.action == this; });
                deadline.reset();
            }
        }
        schedule(inst, curTick());
    }

    void cancel(const DynInstPtr &inst)
    {
        inst->operandRead.cancel();
        if (deadline)
            queue.actionSteps.withdrawIf(*deadline,
                [this](const Step &step) { return step.action == this; });
        if (inst->firstIssue != Tick(-1)) {
            panic_if(!queue.wbOutstanding, "Canceled action was never granted");
            --queue.wbOutstanding;
        }
    }

    bool process(const DynInstPtr &inst)
    {
        deadline.reset();
        if (!inst->isSquashed() && inst->getFault() == NoFault) {
            if (inst->staticInst->actionTiming->named.empty())
                processFixed(inst);
            else
                processNamed(inst);
        }
        if (!inst->isSquashed() && inst->getFault() == NoFault &&
            (deadline || !inst->operandRead.executing()))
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

void
InstructionQueue::releaseAction(const DynInstPtr &inst, TimedAction *action)
{
    panic_if(inst->timedAction != action, "Mismatched IQ action owner");
    inst->timedAction = nullptr;
    activeActions.erase(action->position);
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
      loadWakeupPredictionCycles(params.lsq->params().loadWakeupPredictionCycles),
      loadWakeupPredictionActive(params.frontend != nullptr),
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
    fatal_if(predictsLoadWakeup() &&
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
    for (unsigned i = iqs.size(); i > 0; --i)
        iqs[i - 1]->setStatsIndex(i - 1);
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
               "Independent execution actions accepted by execution ports, including replays"),
      ADD_STAT(executionEndpoints, statistics::units::Count::get(),
               "Execution records delivered at core observation points"),
      ADD_STAT(executionChecks, statistics::units::Count::get(),
               "Candidate visits in IQ selection, including refusals"),
      ADD_STAT(executionWidthStops, statistics::units::Count::get(),
               "Selection passes leaving candidates at exhausted width"),
      ADD_STAT(executionClassStops, statistics::units::Count::get(),
               "Exhausted ports or lanes stopping a uniform ready heap"),
      ADD_STAT(iqLoadOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by demand load credits"),
      ADD_STAT(iqVectorOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by vector credits"),
      ADD_STAT(iqStoreOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by store data credits"),
      ADD_STAT(iqCapacityOnlyRejects, statistics::units::Count::get(),
               "Rename batches denied only by total or thread IQ capacity"),
      ADD_STAT(iqOtherRejects, statistics::units::Count::get(),
               "Other IQ rejections including multiple causes or multiple queues"),
      ADD_STAT(executionHeldClasses, statistics::units::Count::get(),
               "Ready heaps skipped before their first possible service cycle"),
      ADD_STAT(selectionDeadlineTicks, statistics::units::Count::get(),
               "IQ selections visiting at least one due deadline"),
      ADD_STAT(executionFenceBlocked, statistics::units::Count::get(),
               "Ready action offers held by an older execution fence"),
      ADD_STAT(actionReadMisses, statistics::units::Count::get(),
               "Granted actions missing an actual operand read"),
      ADD_STAT(actionRegrants, statistics::units::Count::get(),
               "Grants after a missed operand read"),
      ADD_STAT(translationResumes, statistics::units::Count::get(),
               "Accepted address actions resumed after translation"),
      ADD_STAT(cacheResumes, statistics::units::Count::get(),
               "Accepted address actions resumed after memory retry"),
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
    timestampWork.clear();
    listOrder.clear();
    zeroSlotReady = 0;
    issued.clear();
    predictions.clear();
    admissionWaitMemInsts.clear();
    admissionChanged = false;
    readyValueProjections.clear();
    resultAnnouncements.clear();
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
                   resultAnnouncements.empty() &&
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
    Usage single;
    std::vector<Usage> multiple;
    Usage *used = &single;
    if (iqs.size() > 1) {
        multiple.resize(iqs.size());
        used = multiple.data();
    }
    std::array<Group, MaxWidth> groups;
    unsigned group_count = 0;
    for (const auto &inst : batch) {
        if (inst->bypassesIQ() || hasReservation(inst)) {
            if (selection)
                selection->push_back(nullptr);
            continue;
        }
        const auto group = inst->stageDemand.schedulerGroup;
        const auto group_end = groups.begin() + group_count;
        auto found_group = group_end;
        IQUnit *owner = nullptr;
        if (group) {
            found_group = std::find_if(groups.begin(), group_end,
                [group](const Group &entry) { return entry.key == group; });
            if (found_group != group_end)
                owner = found_group->owner;
            else
                for (auto iq : iqs)
                    if (iq->hasGroup(group))
                        owner = iq;
        }
        IQUnit *best = nullptr;
        unsigned best_load = 0;
        constexpr unsigned total_limit = 1u << IQUnit::NumCategories;
        unsigned denied = 0;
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
            const unsigned added = iq->categoryMask(inst) & ~existing;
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
        if (best) {
            auto &usage = used[std::distance(
                iqs.begin(), std::find(iqs.begin(), iqs.end(), best))];
            const unsigned slots = found_group != group_end ?
                0 : best->reservationDemand(inst);
            const unsigned existing = best->groupCategoryMask(group) |
                (found_group != group_end ? found_group->categories : 0);
            const unsigned added = best->categoryMask(inst) & ~existing;
            usage.total += slots;
            usage.thread[inst->threadNumber] += slots;
            for (unsigned c = 0; c < IQUnit::NumCategories; ++c)
                usage.categories[c] += !!(added & (1u << c));
            if (group) {
                if (found_group == group_end)
                    groups[group_count++] = {group, best, added};
                else
                    found_group->categories |= added;
            }
        } else {
            // Only the actual rename attempt supplies a selection vector.
            // Readiness probes must not be charged again. In the shared IQ
            // distinguish a failed placement from a lack of total credits.
            if (selection) {
                if (iqs.size() == 1 && denied == IQUnit::LoadCategoryMask) {
                    ++iqStats.iqLoadOnlyRejects;
                } else if (iqs.size() == 1 && denied == 1u) {
                    ++iqStats.iqVectorOnlyRejects;
                } else if (iqs.size() == 1 && denied == 4u) {
                    ++iqStats.iqStoreOnlyRejects;
                } else if (iqs.size() == 1 && denied == total_limit) {
                    ++iqStats.iqCapacityOnlyRejects;
                } else {
                    ++iqStats.iqOtherRejects;
                }
            }
            return false;
        }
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
    return !timestampWork.empty() ||
        (admissionChanged && !admissionWaitMemInsts.empty());
}

bool
InstructionQueue::hasReadyInsts() const
{
    return !listOrder.empty() || hasLocalWork();
}

Tick
InstructionQueue::nextCandidate() const
{
    if (hasLocalWork())
        return curTick();
    if (listOrder.empty())
        return MaxTick;
    if (!dispatchToSelect || numThreads != 1)
        return curTick();

    // Each ready heap contributes its oldest member. In-order dispatch
    // bounds every live candidate by the globally oldest one's arrival.
    const auto &head = readyInsts[listOrder.begin()->queue].top();
    if (head->isSquashed() || head->isIssued() ||
        head->dispatchTick == MaxTick)
        return curTick();
    const Tick wait = uint64_t(dispatchToSelect) * cpu->clockPeriod();
    return std::max(curTick(), head->dispatchTick + wait);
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
            if (member->inReadyQueue)
                listOrder.invalidateService(readyQueueFor(member));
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
    if (processingValueProjections)
        return;
    processingValueProjections = true;
    std::deque<DynInstPtr> held;
    while (!readyValueProjections.empty()) {
        auto inst = std::move(readyValueProjections.front());
        readyValueProjections.pop_front();
        if (inst->isSquashed() || inst->isSquashedInIQ())
            continue;
        if (executionFenceBlocks(inst)) {
            held.push_back(std::move(inst));
            continue;
        }
        // Source references retain an early forwarded producer's actual
        // value even if its ordinary PRF writeback has not happened yet.
        inst->prepareResultValues(12, curTick());
        inst->evaluateResultValues(curTick());
        panic_if(inst->getFault() != NoFault,
                 "Rename-result dependency projection faulted");
        inst->writeResultValues();
        inst->renameValue.publish();
        inst->setExecuted();
        wakeDependents(inst);
        iewStage->instToCommit(inst);
        cpu->wakeCPU();
        cpu->activityThisCycle();
    }
    readyValueProjections.swap(held);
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
        si->actionTiming ? si->actionTiming->ports : 0);
}

void
InstructionQueue::popCandidate(ListOrderIt &it)
{
    auto &heap = readyInsts[it->queue];
    if (!heap.top()->issueSlots()) {
        assert(zeroSlotReady);
        --zeroSlotReady;
    }
    heap.top()->inReadyQueue = false;
    heap.pop();
    it = heap.empty() ? listOrder.advance(it, std::nullopt) :
        listOrder.advance(it, heap.top()->seqNum);
}

void
InstructionQueue::queueCandidate(const DynInstPtr &inst)
{
    if (inst->inReadyQueue || inst->isSquashed())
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
    inst->inReadyQueue = true;
    if (!inst->issueSlots())
        ++zeroSlotReady;
    // The op class alone says nothing about an override's ports, a
    // functional follower, or an action that needs its IQ credit back.
    // Compare the actual shared requirement of resident actions. Timed
    // actions can only stop the heap when all physical ports are taken.
    auto &heap = readyInsts[queue];
    bool compatible = false;
    if (heap.empty() || listOrder.uniform(queue)) {
        const auto &si = inst->staticInst;
        compatible = iqs.size() == 1 && inst->isInIQ() &&
            inst->issueSlots() && !inst->repFunctional() &&
            !inst->fusedLeader() && !inst->fusedFollower() &&
            !si->intDivide().bytes;
        if (compatible && !heap.empty()) {
            const auto &head = heap.top()->staticInst;
            if (si->actionTiming || head->actionTiming) {
                compatible = si->actionTiming && head->actionTiming &&
                    si->actionTiming->ports == head->actionTiming->ports;
            } else {
                const auto *a = si->nativeServiceTiming;
                const auto *b = head->nativeServiceTiming;
                compatible =
                    si->executionService() == head->executionService() &&
                    si->intExecutionFamily() == head->intExecutionFamily() &&
                    (a ? a->ports : 0) == (b ? b->ports : 0) &&
                    (a ? a->interval : 0) == (b ? b->interval : 0) &&
                    si->servicePortMask() == head->servicePortMask();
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
    if (inst->staticInst->executionService() == ExecutionService::TimestampRead) {
        auto it = timestampWork.find(inst->seqNum);
        if (it != timestampWork.end()) {
            if (!inst->isSquashed() && it->second.service.needsPort()) {
                completions.append(cpu->clockEdge(Cycles(1)),
                                   {inst, fu_pool, fu_idx, this});
                return;
            }
            timestampWork.erase(it);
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
    const auto last = cpu->clockEdge(loadWakeupPredictionCycles + Cycles(1));
    resultAnnouncements.emplace(first,
        ResultAnnouncement{inst, 0, request, last});
    cpu->refreshPipelineWake();
}

bool
InstructionQueue::canSelectEarly(const DynInstPtr &inst) const
{
    return inst->isInIQ() && !inst->isSquashed() && !inst->isIssued() &&
        !inst->inReadyQueue &&
        !inst->isExecuted() && inst->getFault() == NoFault &&
        !inst->isMemRef() && !inst->isControl() && !inst->isNonSpeculative() &&
        !inst->fusedLeader() && !inst->fusedFollower() &&
        !inst->renameValue.active() && !inst->hasMultipleSourceVersions() &&
        !inst->staticInst->intDivide().bytes &&
        inst->iq->fuPool()->route(inst) == FUPool::Route::Integer &&
        inst->iq->fuPool()->portMask(inst);
}

Tick
InstructionQueue::nextSelectionDeadline() const
{
    const Tick announced = resultAnnouncements.empty() ? MaxTick :
        resultAnnouncements.begin()->first;
    const Tick staged = stagedCandidates.empty() ? MaxTick :
        stagedCandidates.begin()->first;
    return std::min(announced, staged);
}

Tick
InstructionQueue::nextExecutionDeadline() const
{
    Tick due = std::min({issued.empty() ? MaxTick : issued.begin()->first,
        actionSteps.next(), reads[firstRead].due, completions.next(),
        resultCompletions.next(), arithmeticEnds.next(),
        divider ? divider->nextDeadline() : MaxTick});
    for (auto &queue : integerEndpoints)
        due = std::min(due, queue.next());
    return due;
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
    for (auto &queue : integerEndpoints) {
        if (queue.next() <= curTick())
            iqStats.executionEndpoints += queue.drain(curTick());
    }
}

void
InstructionQueue::deliver()
{
    const Tick now = curTick();
    if (divider)
        divider->deliver(now);
    publishInteger();
    iqStats.executionEndpoints += arithmeticEnds.drain(now);
    iqStats.executionEndpoints += resultCompletions.drain(now);
    iqStats.executionEndpoints += actionSteps.drain(now);
    iqStats.executionEndpoints += completions.drain(now);
    while (!issued.empty() && issued.begin()->first <= now) {
        for (auto &inst : issued.begin()->second)
            readyForExecution(inst);
        issued.erase(issued.begin());
    }
}

void
InstructionQueue::validateReads()
{
    // Grants can launch zero-delay work. No second selection this edge.
    if (actionSteps.next() <= curTick())
        iqStats.executionEndpoints += actionSteps.drain(curTick());
    publishInteger();
    while (reads[firstRead].due <= curTick()) {
        auto &batch = reads[firstRead];
        iqStats.executionEndpoints += batch.records.size();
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
    return nextCandidate() <= curTick() ||
           nextSelectionDeadline() <= curTick();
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
        // Announcements made during issue are visible to the next issue pass.
        if (publish == MaxTick || publish <= read_edge || reg->isAlwaysReady() ||
            reg->isPinned() || reg->is(MiscRegClass))
            continue;
        resultAnnouncements.emplace(publish - cpu->clockPeriod(),
            ResultAnnouncement{inst, i, {}});
        scheduled = true;
    }
    if (scheduled)
        cpu->refreshPipelineWake();
}

void
InstructionQueue::collectEarlyConsumers()
{
    assert(predictions.empty());
    const Tick now = curTick();
    if (resultAnnouncements.empty() || resultAnnouncements.begin()->first > now)
        return;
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
                if (!inst->operandRead.fresh() || inst->readySrcIdx(source) ||
                    inst->hasMultipleSourceVersions())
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

                if (load)
                    predictions.push_back({inst, OperandRead::PredictedLoad, source});
                else
                    predictions.push_back({inst, OperandRead::Fixed});
            });

        if (load && now < announcement.lastSelection) {
            entry.key() = announcement.lastSelection;
            resultAnnouncements.insert(std::move(entry));
        }
    }
    // Resolve simultaneous hints before changing a consumer. A load hint
    // has priority over a fixed result, then source order breaks ties.
    std::sort(predictions.begin(), predictions.end(),
        [](const auto &a, const auto &b) {
            if (a.consumer->seqNum != b.consumer->seqNum)
                return a.consumer->seqNum < b.consumer->seqNum;
            if (a.read != b.read)
                return a.read == OperandRead::PredictedLoad;
            return a.source < b.source;
        });
    auto accepted = predictions.begin();
    for (auto it = predictions.begin(); it != predictions.end(); ++it) {
        auto &read = it->consumer->operandRead;
        if (read.hint(canSelectEarly(it->consumer))) {
            if (accepted != it)
                *accepted = *it;
            ++accepted;
        }
    }
    predictions.erase(accepted, predictions.end());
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
        if (!read.cancelled())
            read.cancel();
        release();
        return;
    }

    const bool available = inst->readyToIssue() &&
        endpoint.forwarding->availableAt(inst, endpoint.port) <= curTick();
    read.readDue(available);
    if (read.executing()) {
        inst->clearInIQ();
        endpoint.resource->startExecution(cpu, endpoint.forwarding, inst,
            endpoint.port, this, endpoint.start, endpoint.latency, endpoint.read);
    } else {
        // Keep the consumed port cost and the original dependencies.
        release();
        ++iqStats.actionReadMisses;
        cpu->wakeCPU();
        addIfReady(inst);
    }
}

InstructionQueue::ActiveTimestamp::ActiveTimestamp(
    const DynInstPtr &read, unsigned actions)
    : inst(read), pool(read->iq->fuPool()), service(actions)
{}

bool
InstructionQueue::timestampReady(InstSeqNum seq, Tick deadline)
{
    panic_if(!nonSpecInsts.count(seq),
             "RDTSCP service requires a live non-speculative IQ entry");
    // RDTSCP executes 21 actions, including six functional members.
    const auto it = timestampWork.try_emplace(seq, nonSpecInsts.at(seq), 15).first;
    if (!it->second.service.ready(curTick(), deadline))
        return false;
    timestampWork.erase(it);
    return true;
}

void
InstructionQueue::collectCandidates()
{
    // Wake elapsed forwarding paths before merging predicted consumers
    // and replays. Only a change in IQ capacity can unblock re-admission.
    bool woke_path = false;
    while (!stagedCandidates.empty() &&
           stagedCandidates.begin()->first <= curTick()) {
        auto it = stagedCandidates.begin();
        auto inst = it->second;
        stagedCandidateIndex.erase(inst->seqNum);
        stagedCandidates.erase(it);
        if (inst->isSquashed() || inst->isIssued())
            continue;
        if (inst->timedAction) {
            addIfReady(inst);
            continue;
        }
        // The path already passed the memory-dependence check.
        auto &read = inst->operandRead;
        if (!read.waiting() || read.inputsReady()) {
            queueCandidate(inst);
            woke_path = true;
        }
    }
    if (woke_path)
        cpu->resultForwarding->recordWakeup();
    collectEarlyConsumers();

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
InstructionQueue::scheduleReadyInsts()
{
    if (nextSelectionDeadline() <= curTick())
        ++iqStats.selectionDeadlineTicks;
    collectCandidates();
    if (!hasReadyInsts() && predictions.empty()) {
        noIssue();
        return;
    }

    unsigned total_issued = 0;
    // Commit or issue opened the service on a prior edge. Give each timestamp
    // at most one chance at the shared ALU lanes before ordinary grants.
    auto timestamp = timestampWork.begin();
    int internalPort = -1;
    auto pending = [&] {
        return timestamp != timestampWork.end() && total_issued < totalWidth;
    };
    auto needsPort = [&] {
        return timestamp->second.service.needsPort() &&
               !timestamp->second.inst->isSquashed();
    };
    auto tryAlu = [&] {
        internalPort = timestamp->second.pool->grantInternalAlu(cpu->curCycle());
    };
    auto available = [&] { return internalPort >= 0; };
    auto granted = [&] {
        timestamp->second.service.grant();
        ++total_issued;
        ++iqStats.instsIssued;
        ++iqIOStats.intAluAccesses;
        const auto &head = timestamp->second.inst;
        cpu->recordPortGrant(head, internalPort);
        cpu->recordExecutionStart(head);
    };
    auto advance = [&] { ++timestamp; };

    using Route = FUPool::Route;
    resourceDeferred.clear();
    selecting = true;
    auto order = listOrder.begin();
    const auto end = listOrder.end();
    auto prediction = predictions.begin();
    DynInstPtr inst;
    bool early = false;
    OperandRead read = OperandRead::Ready;
    RegIndex source = 0;
    FUPool *pool = nullptr;
    Route route = Route::Unit;
    FUPool::IntegerMatch match;
    int unit = FUPool::NoNeedFU;
    Tick next = MaxTick;
    Cycles retry(0), latency(1), repInterval(0);

    auto more = [&] {
        return (prediction != predictions.end() || order != end) &&
               (total_issued < totalWidth || zeroSlotReady);
    };
    auto pick = [&] {
        early = prediction != predictions.end() && (order == end ||
                prediction->consumer->seqNum < order->oldestInst);
        if (early) {
            inst = prediction->consumer;
            read = prediction->read;
            source = prediction->source;
            ++prediction;
        } else {
            inst = readyInsts[order->queue].top();
            assert(inst->seqNum == order->oldestInst);
            read = OperandRead::Ready;
            source = std::numeric_limits<RegIndex>::max();
        }
    };
    auto held = [&] {
        return !early && order->held(cpu->curCycle()) &&
               !inst->isSquashed() && !inst->isIssued();
    };
    auto skipClass = [&] {
        ++iqStats.executionHeldClasses;
        ++order;
    };
    auto inspect = [&] {
        ++iqStats.executionChecks;
        if (early)
            return;
        if (inst->isFloating())
            ++iqIOStats.fpInstQueueReads;
        else if (inst->isVector())
            ++iqIOStats.vecInstQueueReads;
        else
            ++iqIOStats.intInstQueueReads;
    };
    auto stale = [&] {
        return inst->isSquashed() || inst->isIssued() ||
               (early && !inst->isInIQ());
    };
    auto discard = [&] {
        if (!early) {
            popCandidate(order);
            if (inst->isSquashed())
                ++iqStats.squashedInstsIssued;
        }
    };
    auto hold = [&] {
        if (!early) {
            resourceDeferred.push_back(inst);
            popCandidate(order);
        }
    };
    // Dispatch precedes eligibility. Operand readiness and port
    // availability still arbitrate independently after this boundary.
    const Tick residence = uint64_t(dispatchToSelect) * cpu->clockPeriod();
    auto entering = [&] {
        return residence && inst->dispatchTick != MaxTick &&
               curTick() - inst->dispatchTick < residence;
    };
    auto fenced = [&] { return executionFenceBlocks(inst); };
    auto block = [&] {
        ++iqStats.executionFenceBlocked;
        if (!early && numThreads == 1)
            ++order; // Younger members of the same heap share the fence.
        else
            hold();
    };
    auto fits = [&] { return total_issued + inst->issueSlots() <= totalWidth; };
    auto resident = [&] { return inst->isInIQ(); };
    auto restore = [&] {
        if (auto *replacement = findOrReclaimIQ(inst))
            restoreAllocation(replacement, inst);
    };
    auto classify = [&] {
        pool = inst->iq->fuPool();
        route = pool->route(inst);
        unit = FUPool::NoNeedFU;
        latency = Cycles(1);
        repInterval = Cycles(0);
        next = MaxTick;
        retry = Cycles(0);
    };
    auto explicitRead = [&] { return route == Route::Explicit; };
    auto integer = [&] { return route == Route::Integer; };
    auto divide = [&] { return route == Route::Divide; };
    auto matchAction = [&] {
        unit = pool->matchAction(cpu, inst, inst->timedAction->capturedSteps(), next);
    };
    auto matchInteger = [&] {
        match = pool->matchInteger(cpu, inst, next, read, source);
        if (!early || match.resource)
            ++iqIOStats.intAluAccesses;
        if (!match.resource) {
            unit = !early && order->serviceReady && next <= curTick() &&
                   pool->portsExhausted(inst, curTick()) ?
                   FUPool::ServiceBusy : FUPool::NoFreeFU;
        }
    };
    auto tryDivide = [&] {
        ++iqIOStats.intAluAccesses;
        if (!pool->grantDivide(cpu, inst, this, inst->iq->getStatsIndex()))
            unit = FUPool::NoFreeFU;
    };
    auto counter = [&] {
        return inst->staticInst->executionService() ==
               ExecutionService::PerfCounterRead;
    };
    auto clockRead = [&] {
        return cpu->frontend && inst->staticInst->executionService() ==
               ExecutionService::TimestampRead;
    };
    auto usesUnit = [&] { return pool->needsUnit(inst) && !inst->repFunctional(); };
    auto getUnit = [&] {
        unit = pool->getUnit(cpu, inst, cpu->curCycle(), latency, next, retry,
                             inst->isStore() && !inst->isStoreAddress(),
                             inst->isControl() && inst->opClass() == IntAluOp);
        if (inst->isFloating())
            ++iqIOStats.fpAluAccesses;
        else if (inst->isVector())
            ++iqIOStats.vecAluAccesses;
        else
            ++iqIOStats.intAluAccesses;
    };
    auto checkPath = [&] {
        if (cpu->resultForwarding)
            next = cpu->resultForwarding->availableAt(inst, 12);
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
        } else if (clockRead()) {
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
        } else if (counter()) {
            if (cpu->curCycle() < nextRdpmcGrant) {
                unit = FUPool::ServiceBusy;
                retry = nextRdpmcGrant;
            } else {
                latency = rdpmcLatency;
            }
        }
    };
    auto refused = [&] {
        return unit == FUPool::NoFreeFU || unit == FUPool::ServiceBusy;
    };
    auto recordBusy = [&] {
        ++iqStats.statFuBusy[inst->opClass()];
        ++iqStats.fuBusy[inst->threadNumber];
    };
    auto classBusy = [&] {
        return unit == FUPool::ServiceBusy && order->serviceReady;
    };
    auto stopClass = [&] {
        order->serviceReady = retry;
        ++iqStats.executionClassStops;
        ++order;
    };
    auto late = [&] {
        return next != MaxTick && next > curTick() &&
               (!explicitRead() || next > cpu->clockEdge(Cycles(1)));
    };
    auto postpone = [&] {
        if (!explicitRead())
            cpu->resultForwarding->recordDeferred();
        if (inst->operandRead.candidate())
            inst->operandRead.delay();
        scheduleStagedCandidate(inst, next);
        popCandidate(order);
    };

    auto launchAction = [&] {
        pool->grantAction(cpu, inst, unit);
        cancelStagedCandidate(inst);
        inst->timedAction->grant(inst, unit);
    };
    auto launchInteger = [&] {
        if (!early && inst->firstIssue != Tick(-1))
            ++iqStats.actionRegrants;
        ++wbOutstanding;
        pool->grantInteger(cpu, inst, this, match, read);
    };
    auto launchUnit = [&] {
        if (repInterval)
            repGrant[inst->threadNumber] = {
                inst->seqNum, cpu->curCycle() + repInterval};
        if (counter())
            nextRdpmcGrant = cpu->curCycle() + rdpmcIssueInterval;
        if (clockRead()) {
            // The clock read itself has no ALU port. The four half-word
            // operations and twelve internal grants account for 16 actions.
            nextTscGrant = cpu->curCycle() + Cycles(26);
            timestampWork.try_emplace(inst->seqNum, inst, 12);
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
            if (inst->staticInst->usesFpAddService() && latency == Cycles(3)) {
                inst->completionNotBefore = cpu->clockEdge(latency);
                latency = Cycles(2);
            }
        }
        if (latency == Cycles(1)) {
            issued[cpu->clockEdge(issueDelay)].push_back(inst);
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
            completions.append(cpu->clockEdge(latency), {inst, release, unit, this});
        }
    };
    auto acceptAction = [&] {
        inst->operandRead.grant(true);
        launchAction();
    };
    auto acceptInteger = [&] {
        inst->operandRead.grant(early);
        launchInteger();
    };
    auto acceptUnit = [&] {
        // LSQ / MemDepUnit own repeatable address grants.
        if (!inst->isMemRef())
            inst->operandRead.grant(false);
        launchUnit();
    };
    auto acceptDivide = [&] {
        inst->operandRead.grant(false);
        ++wbOutstanding;
    };
    auto account = [&] {
        if (!early)
            popCandidate(order);
        inst->setIssued();
        const unsigned slots = inst->issueSlots();
        total_issued += slots;
        iqStats.instsIssued += slots;
        iqStats.iqIssuedOps[inst->iq->getStatsIndex()] += slots;
        ++iqStats.issuedInstType[inst->threadNumber][inst->opClass()];
        cpu->recoveryStats.issued(inst);
        if (inst->firstIssue != Tick(-1))
            ++cpu->uopsIssuedStats.iqReissues;
#if TRACING_ON
        inst->issueTick = curTick() - inst->fetchTick;
#endif
        if (inst->firstIssue == Tick(-1))
            inst->firstIssue = curTick();
    };
    auto retain = [&] {
        return inst->operandRead.reading() || inst->divisionManaged ||
            (cpu->frontend &&
             (inst->iq->categoryMask(inst) & IQUnit::LoadCategoryMask));
    };
    auto release = [&] { inst->clearInIQ(); };
    auto finish = [&] {
        selecting = false;
        if (total_issued >= totalWidth &&
            (prediction != predictions.end() || order != end))
            ++iqStats.executionWidthStops;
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
    };
    // The cursors are local to this selection pass. Keep the per-operand
    // state machine at the grant boundary, including predicted reads.
    while (pending()) {
        if (needsPort()) {
            tryAlu();
            if (available())
                granted();
        }
        advance();
    }

    while (more()) {
        pick();
        if (held()) {
            skipClass();
            continue;
        }
        inspect();
        if (stale()) {
            discard();
            continue;
        }
        if (entering()) {
            // Both the prediction list and the remaining heap heads
            // are in age order. SMT has separate dispatch frontiers.
            if (numThreads == 1)
                break;
            hold();
            continue;
        }
        // A local resolution can inhibit a younger address grant.
        // Grants already made are irrevocable. Only Commit can squash.
        if (inst->isLoad() &&
            redirects[inst->threadNumber].blocks(inst->seqNum, curTick())) {
            hold();
            continue;
        }
        if (fenced()) {
            block();
            continue;
        }
        if (!fits()) {
            hold();
            continue;
        }
        if (!resident()) {
            restore();
            if (!resident()) {
                hold();
                continue;
            }
        }

        classify();
        if (explicitRead())
            matchAction();
        else if (integer())
            matchInteger();
        else if (divide())
            tryDivide();
        else if (usesUnit())
            getUnit();
        else
            checkPath();

        if (refused()) {
            if (early)
                continue;
            recordBusy();
            if (classBusy())
                stopClass();
            else if (late())
                postpone();
            else
                hold();
            continue;
        }

        if (explicitRead())
            acceptAction();
        else if (integer())
            acceptInteger();
        else if (divide())
            acceptDivide();
        else
            acceptUnit();
        account();
        if (!retain())
            release();
    }
    finish();
}

void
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
    nonSpecInsts.erase(it);
    inst->setAtCommit();
    inst->setIssued();
    // An older replay can reclaim the scheduler allocation before the
    // barrier reaches the ROB head. It then holds only its grant and
    // dependency records. Neither path needs a scheduler port here.
    if (inst->isInIQ())
        inst->clearInIQ();
    inst->execute();
    inst->setExecuted();
    wakeDependents(inst);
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
    int dependents = 0;
    DPRINTF(IQ, "Waking dependents of completed instruction.\n");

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

    // Speculative value forwarding may already have woken the register graph.
    // It does not complete the LSQ/memory-dependence lifecycle above.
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
    for (auto it = timestampWork.upper_bound(squashedSeqNum[tid]);
         it != timestampWork.end();) {
        if (it->second.inst->threadNumber == tid)
            it = timestampWork.erase(it);
        else
            ++it;
    }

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
    if (inst->operandRead.reading() || inst->operandRead.cancelled())
        return;
    if (inst->renameValue.active()) {
        if (inst->renameValue.deferred() && inst->readyToIssue() &&
            !inst->isSquashed()) {
            inst->renameValue.wake();
            inst->setIssued();
            readyValueProjections.push_back(inst);
        }
        return;
    }
    if (inst->isSquashed() || inst->isIssued() || inst->inReadyQueue)
        return;

    if (FUPool::explicitAction(inst)) {
        if (!inst->timedAction) {
            auto it = activeActions.emplace(activeActions.end(), *this);
            it->position = it;
            inst->timedAction = &*it;
        }
        if (!inst->timedAction->inputsAvailable(inst))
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
