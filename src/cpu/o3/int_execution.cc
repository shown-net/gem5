// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/int_execution.hh"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <utility>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "cpu/instruction_action.hh"
#include "debug/IntDividerTiming.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/fu_pool.hh"
#include "cpu/o3/inst_queue.hh"
#include "sim/eventq.hh"

namespace gem5::o3
{

namespace
{
using VectorDomain = ResultForwarding::VectorDomain;

VectorDomain
vectorDomain(const DynInstPtr &inst, unsigned port, Cycles latency)
{
    const auto service = inst->staticInst->executionService();
    const auto op = service == ExecutionService::Generic ? inst->opClass() :
                                                         No_OpClass;
    // Partial memory-load merges use the one-cycle register/shuffle path,
    // not the SIMD ALU bypass penalty. SPR MOVL/HPD dependency controls
    // distinguish the merge from both load latency and ordinary packing.
    if (inst->staticInst->timingTrait == StaticInst::TimingTrait::PartialVectorMerge &&
        (port == 1 || port == 5) && latency == Cycles(1))
        return VectorDomain::Shuffle;
    if (inst->staticInst->usesFpAddService() &&
        (port == 1 || port == 5) && latency == Cycles(3))
        return VectorDomain::FastAdder;
    if ((service == ExecutionService::FpMultiplyAccumulate ||
         op == FloatMultAccOp || op == SimdFloatMultAccOp) &&
        port <= 1 && latency == Cycles(4))
        return VectorDomain::Fma;
    if ((service == ExecutionService::FpMultiply ||
         op == FloatMultOp || op == SimdFloatMultOp) &&
        port <= 1 && latency == Cycles(4))
        return VectorDomain::Mul;
    if ((service == ExecutionService::VectorPack ||
         service == ExecutionService::VectorInsert ||
         op == SimdPackOp || op == SimdInsertOp) &&
        (port == 1 || port == 5) &&
        (latency == Cycles(1) || latency == Cycles(3)))
        return VectorDomain::Shuffle;
    bool integer_source = false, vector_source = false;
    for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
        integer_source |= inst->srcRegIdx(i).is(IntRegClass);
        vector_source |= inst->srcRegIdx(i).is(FloatRegClass) ||
                         inst->srcRegIdx(i).is(VecRegClass);
    }
    if (port == 0 && latency == Cycles(3) && vector_source &&
        inst->numDestRegs(IntRegClass))
        return VectorDomain::V2I;
    if (port == 5 && latency == Cycles(1) && integer_source &&
        (inst->numDestRegs(FloatRegClass) || inst->numDestRegs(VecRegClass)))
        return VectorDomain::I2V;
    const bool simd = service == ExecutionService::VectorAdd ||
        service == ExecutionService::VectorAlu ||
        service == ExecutionService::VectorCompare ||
        service == ExecutionService::VectorMisc ||
        service == ExecutionService::VectorMultiply ||
        service == ExecutionService::VectorMultiplyAccumulate ||
        service == ExecutionService::VectorShift ||
        op == SimdAddOp || op == SimdAddAccOp ||
        op == SimdAluOp || op == SimdCmpOp || op == SimdCvtOp ||
        op == SimdMiscOp || op == SimdMultOp || op == SimdMultAccOp ||
        op == SimdShiftOp || op == SimdShiftAccOp ||
        op == SimdFloatAluOp || op == SimdFloatCmpOp ||
        op == SimdFloatCvtOp || op == SimdFloatMiscOp;
    if (simd && port <= 1 && latency == Cycles(1))
        return VectorDomain::Simd01;
    if (simd && port == 5 &&
        (latency == Cycles(1) || latency == Cycles(3)))
        return VectorDomain::Simd5;
    return VectorDomain::None;
}

int
vectorBypass(VectorDomain producer, VectorDomain consumer)
{
    // Intel 248966-051 Table 2-5, printed p.2-14. The Fast Adder row's
    // port label differs from the port table; the selected 1/5 execution
    // mapping determines that unit. Unidentified lowering forms use their
    // ordinary result latency, never an inferred table match.
    static constexpr int delay[8][7] = {
        {0, 1, 1, 1, 0, 0, 0}, // SIMD ports 0/1, latency 1
        {1, 0, 1, 0, 0, 0, 0}, // FMA
        {1, 0, 1, 0, 0, 0, 0}, // MUL
        {1, 0, 1,-1, 0, 0, 0}, // Fast Adder
        {0, 1, 1, 1, 0, 0, 0}, // SIMD port 5
        {0, 0, 1, 0, 0, 0, 0}, // Shuffle
        {0, 0, 1, 0, 0, 0, 0}, // Vector to integer
        {0, 1, 1, 0, 0, 0, 0}, // Integer to vector
    };
    if (producer == VectorDomain::None || consumer == VectorDomain::None ||
        consumer == VectorDomain::I2V)
        return 0;
    return delay[unsigned(producer) - 1][unsigned(consumer) - 1];
}

IntExecutionFamily
parseFamily(const std::string &name)
{
    if (name == "Any" || name == "None") return IntExecutionFamily::None;
    if (name == "ALU") return IntExecutionFamily::ALU;
    if (name == "SHFT") return IntExecutionFamily::SHFT;
    if (name == "SlowInt") return IntExecutionFamily::SlowInt;
    if (name == "BM") return IntExecutionFamily::BM;
    if (name == "Branch") return IntExecutionFamily::Branch;
    if (name == "Divider") return IntExecutionFamily::Divider;
    fatal("Unknown result-path execution family: %s", name);
}

IntResultRole
parseRole(const std::string &name)
{
    if (name == "Any") return IntResultRole::Any;
    if (name == "GPR") return IntResultRole::GPR;
    if (name == "CF") return IntResultRole::CF;
    if (name == "OF") return IntResultRole::OF;
    if (name == "Flags") return IntResultRole::Flags;
    if (name == "Other") return IntResultRole::Other;
    fatal("Unknown result-path result role: %s", name);
}
}

ResultPathRule::ResultPathRule(const ResultPathRuleParams &p)
    : SimObject(p), anyProducer(p.producerFamily == "Any"),
      anyConsumer(p.consumerFamily == "Any"), producer(parseFamily(p.producerFamily)),
      consumer(parseFamily(p.consumerFamily)), producerPort(p.producerPort),
      consumerPort(p.consumerPort), sourceIndex(p.sourceIndex), delay(p.delay),
      result(parseRole(p.resultKind))
{
    fatal_if(producerPort < -1 || producerPort >= 12 ||
             consumerPort < -1 || consumerPort >= 12 || sourceIndex < -1,
             "Invalid result-path port or consumer operand index");
}

bool
ResultPathRule::matchesProducer(IntExecutionFamily family, unsigned port,
                                IntResultRole role) const
{
    return (anyProducer || producer == family) &&
        (producerPort < 0 || unsigned(producerPort) == port) &&
        (result == IntResultRole::Any || result == role);
}

bool
ResultPathRule::matchesConsumer(IntExecutionFamily family, unsigned port,
                                RegIndex source) const
{
    return (anyConsumer || consumer == family) &&
        (consumerPort < 0 || unsigned(consumerPort) == port) &&
        (sourceIndex < 0 || unsigned(sourceIndex) == source);
}

ExecutionPort::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(accepted, statistics::units::Count::get(), "Accepted operations")
{}

ExecutionPort::ExecutionPort(const ExecutionPortParams &p)
    : SimObject(p), acceptedAt(std::numeric_limits<Tick>::max()),
      stats(this), number(p.number)
{
    fatal_if(number >= 12, "Invalid execution port number");
}

void
ExecutionPort::accept(Tick now)
{
    panic_if(!available(now), "Execution port accepted two operations in one cycle");
    acceptedAt = now;
    stats.accepted++;
}

ExecutionPorts::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(accepted, statistics::units::Count::get(), "Accepted work by port"),
      ADD_STAT(acceptedByFamily, statistics::units::Count::get(),
               "Shared grants by execution family and port")
{
    accepted.init(12);
    acceptedByFamily.init(7, 12);
    const char *families[] = {"none", "alu", "shft", "slow", "bm", "branch", "divider"};
    for (unsigned i = 0; i < 7; ++i) acceptedByFamily.subname(i, families[i]);
    for (unsigned i = 0; i < 12; ++i)
    {
        accepted.subname(i, "p" + std::to_string(i));
        acceptedByFamily.ysubname(i, "p" + std::to_string(i));
    }
}

ExecutionPorts::ExecutionPorts(const ExecutionPortsParams &p)
    : SimObject(p), stats(this), balancePending(p.balancePending)
{
    for (auto port : p.ports) {
        fatal_if(ports[port->number], "Duplicate execution port number");
        ports[port->number] = port;
    }
}

uint16_t
ExecutionPorts::assign(uint16_t candidates)
{
    if (!candidates)
        return 0;
    // All positions admitted on one edge observe the same backlog.
    if (assignedAt != curTick()) {
        assignedAt = curTick();
        opening = pending;
    }
    if (isPowerOf2(candidates)) {
        ++pending[findLsbSet(candidates)];
        return candidates;
    }
    // A difference of one assignment can disappear with one grant.
    // Rotate among the lanes within that range, across the entire edge.
    unsigned minimum = std::numeric_limits<unsigned>::max();
    unsigned choices = 0;
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        minimum = std::min(minimum, opening[port]);
    }
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        if (opening[port] <= minimum + 1)
            choices |= 1u << port;
    }
    const unsigned chosen = firstPort(choices, assignmentStart);
    ++pending[chosen];
    assignmentStart = (chosen + 1) % 12;
    return 1u << chosen;
}

void
ExecutionPorts::release(uint16_t assigned)
{
    auto &count = pending[findLsbSet(assigned)];
    panic_if(!count, "Unbalanced IQ port membership");
    --count;
}

bool
ExecutionPorts::hasPending() const
{
    for (auto count : pending)
        if (count)
            return true;
    return false;
}

unsigned
ExecutionPorts::rotationStart(IntExecutionFamily family, uint16_t candidates) const
{
    if (isPowerOf2(candidates))
        return 0;
    const unsigned key = (unsigned(family) << 12) | candidates;
    auto cursor = cursors.find(key);
    return cursor == cursors.end() ? 0 : cursor->second;
}

unsigned
ExecutionPorts::choose(IntExecutionFamily family, uint16_t candidates,
                       uint16_t eligible) const
{
    assert(eligible && !(eligible & ~candidates));
    if (isPowerOf2(eligible))
        return findLsbSet(eligible);
    return firstPort(eligible, rotationStart(family, candidates));
}

void
ExecutionPorts::commit(IntExecutionFamily family, uint16_t candidates,
                       unsigned port, Tick now)
{
    panic_if(port >= 12 || !(candidates & (1 << port)) || !ports[port] ||
             !ports[port]->available(now),
             "Invalid or conflicting execution-port grant");
    ports[port]->accept(now);
    if (!isPowerOf2(candidates))
        cursors[(unsigned(family) << 12) | candidates] = (port + 1) % 12;
    stats.accepted[port]++;
    stats.acceptedByFamily[unsigned(family)][port]++;
}

ResultForwarding::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(deferred, statistics::units::Count::get(), "Consumers deferred by result paths"),
      ADD_STAT(wakeups, statistics::units::Count::get(),
               "IQ selection passes with result-path wakeups"),
      ADD_STAT(cancelled, statistics::units::Count::get(), "Cancelled result producers"),
      ADD_STAT(unissuedCancelled, statistics::units::Count::get(), "Cancelled unissued result producers"),
      ADD_STAT(lateSources, statistics::units::Count::get(), "Source bindings after producer PRF writeback")
{
    lateSources.init(7);
    const char *names[] = {"None", "ALU", "SHFT", "SlowInt", "BM", "Branch", "Divider"};
    for (unsigned i = 0; i < 7; ++i) lateSources.subname(i, names[i]);
}

ResultForwarding::ResultForwarding(const ResultForwardingParams &p)
    : SimObject(p), paths(p.paths), stats(this)
{}

void
ResultForwarding::bindCPU(CPU *owner, unsigned num_registers)
{
    panic_if(cpu && cpu != owner, "Result forwarding shared between different cores");
    // IQ binds during CPU construction, before the physical register file.
    // Its already-computed flat register count supplies the storage geometry.
    if (!cpu)
        producers.resize(num_registers);
    cpu = owner;
}

void
ResultForwarding::track(const DynInstPtr &inst, bool managed)
{
    const auto &op = inst->staticInst;
    const auto &timing = op->actionTiming;
    const bool issued = !inst->bypassesIQ();
    const bool timed = timing && issued && !inst->fusedLeader() &&
                       !inst->fusedFollower();
    const bool named = timed && !timing->named.empty();
    const bool vector = !managed && issued &&
        (!timing || !timing->edges.empty()) &&
        (inst->isFloating() || inst->isVector() || op->usesFpAddService());

    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        const auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &slot = producers[reg->flatIndex()];
        const auto *prior = std::get_if<IntegerResult>(&slot.result);
        panic_if(prior && prior->producer && prior->producer != inst &&
                 !prior->producer->isSquashed(),
                 "Result version reused before PRF writeback");

        // Every write replaces the previous version, even an untracked
        // write or a GPR produced directly by a split flags operation.
        slot.version = inst->seqNum;
        if (!i && inst->renameValue.offsetWaiting()) {
            slot.result = std::monostate{};
        } else if (vector) {
            slot.result = VectorResult{};
        } else if (managed || named || (timed &&
                   (reg->is(IntRegClass) || reg->is(CCRegClass)))) {
            slot.result = IntegerResult{
                .producer = inst, .destination = i,
                .family = op->intExecutionFamily(),
                .role = op->intResultRole(i)};
        } else {
            slot.result = std::monostate{};
        }
    }
}

void
ResultForwarding::forgetMaterialized(PhysRegIdPtr reg)
{
    // Context materialization runs after the relevant speculative users
    // have been cancelled. The physical slot now contains a new composed
    // value and must not refer to the previous producer's captured result.
    auto &reference = producers.at(reg->flatIndex());
    reference = {};
}

void
ResultForwarding::dispatched(const DynInstPtr &inst, unsigned port,
                             Cycles latency)
{
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &slot = producers[reg->flatIndex()];
        auto *result = std::get_if<VectorResult>(&slot.result);
        if (result && slot.version == inst->seqNum) {
            result->domain = vectorDomain(inst, port, latency);
            result->nominalAt = cpu->clockEdge(latency);
        }
    }
}

ResultForwarding::Binding
ResultForwarding::bind(PhysRegIdPtr reg) const
{
    if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
        return Binding::Register;
    const auto &slot = producers[reg->flatIndex()];
    if (std::holds_alternative<VectorResult>(slot.result))
        return Binding::TimedRegister;
    const auto *result = std::get_if<IntegerResult>(&slot.result);
    if (!result)
        return Binding::Register;
    if (result->producer)
        return Binding::Bypass;
    if (collectLateSources)
        stats.lateSources[unsigned(result->family)]++;
    if (paths.empty() && result->nominal <= curTick())
        return Binding::Register;
    return Binding::TimedRegister;
}

const ResultForwarding::Reference &
ResultForwarding::boundResult(PhysRegIdPtr reg, InstSeqNum consumer) const
{
    const auto &slot = producers[reg->flatIndex()];
    panic_if(slot.version >= consumer ||
             std::holds_alternative<std::monostate>(slot.result),
             "Lost forwarding source [reg:%d producer:%llu consumer:%llu]",
             reg->flatIndex(), slot.version, consumer);
    return slot;
}

RegVal
ResultForwarding::readValue(PhysRegIdPtr reg, InstSeqNum consumer) const
{
    const auto &slot = boundResult(reg, consumer);
    const auto &result = std::get<IntegerResult>(slot.result);
    if (const auto &producer = result.producer) {
        panic_if(!producer->hasResultValue(result.destination) ||
                 producer->resultAvailableAt(result.destination) > curTick(),
                 "Consumer read a result before it was available");
        return producer->resultValue(result.destination);
    }
    panic_if(!result.hasValue, "Bypass lost its value after writeback");
    return result.value;
}

Tick
ResultForwarding::vectorReadyAt(const DynInstPtr &inst, const Read &read,
                                const VectorResult &result) const
{
    if (result.readyAt == MaxTick)
        return MaxTick;
    const auto *timing = inst->staticInst->actionTiming.get();
    Cycles latency(0);
    if (timing && !timing->named.empty() &&
        !inst->fusedLeader() && !inst->fusedFollower()) {
        panic_if(!read.computation ||
                 (read.inputs & ~read.computation->inputs),
                 "Named action forwarding requires its computation");
        latency = Cycles(read.computation->publishAt);
    } else if (timing && !timing->edges.empty()) {
        latency = Cycles(timing->executionCycles);
    } else if (timing && timing->publishAt) {
        latency = Cycles(timing->publishAt);
    } else if (inst->isInIQ()) {
        latency = inst->iq->fuPool()->getOpLatency(inst);
    }
    const auto domain = vectorDomain(inst, read.port, latency);
    int adjustment = vectorBypass(result.domain, domain);
    // For these legacy SSE forms the package already includes the
    // complete four-cycle MUL latency on the two measured chains.
    if (domain == VectorDomain::Mul &&
        (result.domain == VectorDomain::Mul ||
         result.domain == VectorDomain::FastAdder) &&
        inst->staticInst->timingTrait ==
            StaticInst::TimingTrait::LegacyFpMultiply)
        adjustment = 0;
    const Tick delta = std::abs(adjustment) * cpu->clockPeriod();
    const Tick at = adjustment < 0 ?
        result.nominalAt - delta : result.nominalAt + delta;
    return std::max(at, result.readyAt);
}

Tick
ResultForwarding::integerReadyAt(const DynInstPtr &inst, const Read &read,
                                 RegIndex source,
                                 const IntegerResult &result) const
{
    Tick available = 0;
    Tick nominal = result.nominal;
    unsigned port = result.port;
    if (const auto &producer = result.producer) {
        if (producer->isSquashed() || producer->getFault())
            return MaxTick;
        const auto dest = result.destination;
        if (!producer->hasResultValue(dest))
            return MaxTick;
        available = producer->resultAvailableAt(dest);
        if (available == MaxTick)
            return MaxTick;
        nominal = producer->resultNominalAt(dest);
        port = producer->resultProducerPort(dest);
    }

    const ResultPathRule *match = nullptr;
    for (const auto path : paths) {
        if (!path->matchesProducer(result.family, port, result.role) ||
            !path->matchesConsumer(inst->staticInst->intExecutionFamily(),
                                   read.port, source))
            continue;
        panic_if(match, "Overlapping result paths for one source and port");
        match = path;
    }
    const int64_t delay = match ? match->delay : 0;
    const Tick delta = delay ? Tick(std::abs(delay)) * cpu->clockPeriod() : 0;
    panic_if(delay < 0 && nominal < delta,
             "Result path precedes simulation start");
    const Tick at = delay < 0 ? nominal - delta : nominal + delta;
    panic_if(at < available, "Result path precedes its real value");
    return at;
}

Tick
ResultForwarding::availableAt(const DynInstPtr &inst, const Read &read,
                              bool *port_independent) const
{
    if (port_independent)
        *port_independent = paths.empty();
    if (!inst->hasSourceResults())
        return 0;

    Tick ready = 0;
    for (RegIndex i = 0; i < inst->numSrcRegs(); ++i) {
        if (i == read.predicted ||
            (i < 64 && !(read.inputs & (uint64_t(1) << i))))
            continue;
        const auto &parts = inst->sourceSegments(i);
        for (size_t j = 0; j < (parts.empty() ? 1 : parts.size()); ++j) {
            const auto binding = parts.empty() ?
                inst->binding(i) : parts[j].binding;
            if (binding == Binding::Register)
                continue;
            const auto reg = parts.empty() ?
                inst->renamedSrcIdx(i) : parts[j].reg;
            const auto &slot = boundResult(reg, inst->seqNum);
            Tick at;
            if (const auto *vector = std::get_if<VectorResult>(&slot.result)) {
                if (port_independent)
                    *port_independent = false;
                at = vectorReadyAt(inst, read, *vector);
            } else {
                at = integerReadyAt(inst, read, i,
                                    std::get<IntegerResult>(slot.result));
            }
            if (at == MaxTick)
                return MaxTick;
            ready = std::max(ready, at);
        }
    }
    return ready;
}

int
ResultForwarding::earliestAdjustment(const DynInstPtr &inst, unsigned producer_port) const
{
    int earliest = 0;
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i)
        for (const auto path : paths)
            if (path->matchesProducer(inst->staticInst->intExecutionFamily(),
                                       producer_port, inst->staticInst->intResultRole(i)))
                earliest = std::min(earliest, path->delay);
    return earliest;
}

void
ResultForwarding::publishVectorResult(const DynInstPtr &inst, RegIndex dest)
{
    const auto reg = inst->renamedDestIdx(dest);
    if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
        return;
    auto &slot = producers[reg->flatIndex()];
    auto *vector = std::get_if<VectorResult>(&slot.result);
    if (vector && slot.version == inst->seqNum) {
        vector->nominalAt = inst->scheduledResultAt(dest);
        vector->readyAt = curTick();
    }
}

void
ResultForwarding::release(const DynInstPtr &inst)
{
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &slot = producers[reg->flatIndex()];
        if (slot.version != inst->seqNum)
            continue;
        auto *vector = std::get_if<VectorResult>(&slot.result);
        if (inst->isSquashed() || inst->getFault() ||
            (vector && !inst->isIssued())) {
            slot = {};
        } else if (vector) {
            if (vector->readyAt == MaxTick) {
                panic_if(inst->lastWakeDependents == MaxTick,
                         "Vector result released before wakeup");
                vector->readyAt = inst->lastWakeDependents;
            }
        } else if (auto *result = std::get_if<IntegerResult>(&slot.result)) {
            // Earlier bindings still read the bypass value. Keep it in
            // the physical slot, without keeping the instruction alive.
            result->port = inst->resultProducerPort(i);
            result->nominal = inst->resultNominalAt(i);
            result->hasValue = inst->hasResultValue(i);
            if (result->hasValue)
                result->value = inst->resultValue(i);
            result->producer = nullptr;
        }
    }
    checkDrain();
}

void
ResultForwarding::cancel(const DynInstPtr &inst)
{
    bool removed = false;
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &slot = producers[reg->flatIndex()];
        if (slot.version == inst->seqNum &&
            !std::holds_alternative<std::monostate>(slot.result)) {
            slot = {};
            removed = true;
        }
    }
    if (removed) {
        stats.cancelled++;
        if (!inst->isIssued())
            stats.unissuedCancelled++;
    }
    checkDrain();
}

bool
ResultForwarding::empty() const
{
    for (const auto &slot : producers) {
        const auto *integer = std::get_if<IntegerResult>(&slot.result);
        const auto *vector = std::get_if<VectorResult>(&slot.result);
        if ((integer && integer->producer) ||
            (vector && vector->readyAt == MaxTick))
            return false;
    }
    return true;
}

void
ResultForwarding::checkDrain()
{
    if (drainState() == DrainState::Draining && empty()) signalDrainDone();
}

DrainState
ResultForwarding::drain()
{
    return empty() ? DrainState::Drained : DrainState::Draining;
}

void
ResultForwarding::reset()
{
    panic_if(!empty(), "Result forwarding reset before pending transfers drained");
    std::fill(producers.begin(), producers.end(), Reference{});
}

IntExecutionResource::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(admitted, statistics::units::Count::get(), "Accepted operations"),
      ADD_STAT(values, statistics::units::Count::get(), "ISA result formation events"),
      ADD_STAT(completed, statistics::units::Count::get(), "Operation completion events"),
      ADD_STAT(written, statistics::units::Count::get(), "PRF writeback events")
{}

IntExecutionResource::IntExecutionResource(const IntExecutionResourceParams &p)
    : SimObject(p), family(IntExecutionFamily(p.family)),
      issueInterval(p.issueInterval), completionDelay(p.completionDelay),
      prfDelay(p.prfDelay), stats(this)
{
    fatal_if(p.family < 1 || p.family > 5 || issueInterval < Cycles(1),
             "Invalid integer execution family or issue interval");
}

bool
IntExecutionResource::accepts(IntExecutionFamily requested, unsigned port, Tick now) const
{
    return requested == family && port < 12 && nextAcceptance[port] <= now;
}

void
IntExecutionResource::reserveLane(CPU *cpu, IntExecutionFamily requested,
                                  unsigned port)
{
    panic_if(!accepts(requested, port, curTick()),
             "Integer execution service accepted an invalid grant");
    nextAcceptance[port] = cpu->clockEdge(issueInterval);
}

void
IntExecutionResource::finishOperation()
{
    panic_if(!inFlight, "Integer operation released twice");
    if (--inFlight == 0 && drainState() == DrainState::Draining)
        signalDrainDone();
}

void
IntegerEndpoint::process()
{
    const bool live = !inst->isSquashed() && !inst->operandRead.cancelled() &&
                      inst->getFault() == NoFault;
    if (kind == Kind::Value) {
        if (!live)
            return;
        inst->operandRead.resultDue();
        inst->evaluateResultValues(curTick(),
            inputs.empty() ? nullptr : &inputs);
        ++resource->stats.values;
        if (!inst->getFault()) {
            queue->wakeDependents(inst);
            inst->setResultsWoken();
            cpu->wakeCPU();
        }
        return;
    }
    if (kind == Kind::Completion) {
        ++resource->stats.completed;
    } else {
        if (live)
            inst->writeResultValues();
        if (sameTick)
            ++resource->stats.completed;
        cpu->resultForwarding->release(inst);
        ++resource->stats.written;
    }
    if (notify) {
        queue->processFUCompletion(inst, nullptr, -1);
        resource->finishOperation();
    }
}

void
IntExecutionResource::admit(CPU *cpu, ResultForwarding *forwarding,
                            const DynInstPtr &inst, unsigned port,
                            InstructionQueue *queue, Cycles latency)
{
    if (!inst->fusedFollower())
        reserveLane(cpu, inst->staticInst->intExecutionFamily(), port);
    const Tick launch = curTick();
    ++inFlight;
    ++stats.admitted;
    if (inst->operandRead.reading()) {
        // A selection made before an operand arrives still owns its grant.
        // Sample after the next edge's result publication and load writeback.
        queue->scheduleRead({inst, this, forwarding, port, launch, latency},
                            cpu->clockEdge(Cycles(1)));
    } else {
        startExecution(cpu, forwarding, inst, port, queue, launch, latency);
    }
}

void
IntExecutionResource::startExecution(CPU *cpu, ResultForwarding *forwarding,
        const DynInstPtr &inst, unsigned port, InstructionQueue *queue,
        Tick launch, Cycles latency)
{
    const bool fused = inst->fusedFollower();
    if (!fused)
        cpu->recordExecutionStart(inst);
    const int64_t evaluation = int64_t(uint64_t(latency)) +
        forwarding->earliestAdjustment(inst, port);
    panic_if(evaluation < (fused ? 0 : 1), "Result path requires a value before a valid execution cycle");
    const Tick period = cpu->clockPeriod();
    const Tick value_at = launch + evaluation * period;
    inst->prepareResultValues(port, launch + uint64_t(latency) * period, value_at);
    std::vector<RegVal> inputs;
    if (launch < curTick()) {
        // A successful load prediction samples values at validation.
        // Its grant and all result deadlines still use the original edge.
        inputs.resize(inst->numSrcRegs());
        for (RegIndex i = 0; i < inst->numSrcRegs(); ++i)
            if (!inst->renamedSrcIdx(i)->is(MiscRegClass))
                inputs[i] = inst->getRegOperand(inst->staticInst.get(), i);
    }
    using Kind = IntegerEndpoint::Kind;
    queue->scheduleInteger({Kind::Value, this, cpu, inst, queue, false,
                            false, std::move(inputs)}, value_at);
    const Tick completion_at =
        launch + uint64_t(latency + completionDelay) * period;
    const Tick writeback_at = launch + uint64_t(latency + prfDelay) * period;
    if (completion_at != writeback_at) {
        queue->scheduleInteger({Kind::Completion, this, cpu, inst, queue,
                                completion_at > writeback_at, false, {}},
                               completion_at);
    }
    queue->scheduleInteger({Kind::Writeback, this, cpu, inst, queue,
                            writeback_at >= completion_at,
                            completion_at == writeback_at, {}}, writeback_at);
}

DrainState
IntExecutionResource::drain()
{
    return empty() ? DrainState::Drained : DrainState::Draining;
}

IntegerDivider::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(admitted, statistics::units::Count::get(), "Integer divide instructions admitted"),
      ADD_STAT(evaluated, statistics::units::Count::get(), "Integer divide values formed once"),
      ADD_STAT(cancelled, statistics::units::Count::get(), "Integer divide instructions cancelled before completion"),
      ADD_STAT(dividerServices, statistics::units::Count::get(),
               "Integer divider service callbacks"),
      ADD_STAT(actions, statistics::units::Count::get(), "Preparation, divide launch and two further step grants")
{
    actions.init(4);
}

IntegerDivider::IntegerDivider(const IntegerDividerParams &p)
    : SimObject(p), stats(this)
{
    const auto assign = [](auto &matrix, const auto &quotient,
                           const auto &remainder) {
        fatal_if(quotient.size() != 3 || remainder.size() != 3,
                 "Integer divide latency rows require three input paths");
        std::copy(quotient.begin(), quotient.end(), matrix[0].begin());
        std::copy(remainder.begin(), remainder.end(), matrix[1].begin());
    };
    assign(latency32, p.quotientLatency32, p.remainderLatency32);
    assign(latency64, p.quotientLatency64, p.remainderLatency64);
}

void
IntegerDivider::releaseAction(const DynInstPtr &inst)
{
    if (inst->isInIQ() && inst->iq->releaseOneAction(inst) == 0)
        inst->clearInIQ();
}

void
IntegerDivider::issue(CPU *owner, ResultForwarding *forwarding, FUPool *pool,
    const DynInstPtr &inst, InstructionQueue *queue, unsigned iq_index)
{
    fatal_if(cpu && cpu != owner, "Integer divider shared between different cores");
    cpu = owner;
    const auto info = inst->staticInst->intDivide();
    assert((info.bytes == 4 || info.bytes == 8) && inst->numDestRegs() == 2);
    inst->divisionManaged = true;
    inst->divideResults().owner = this;
    Operation op{inst, pool, forwarding, queue, iq_index, curTick(),
                 {inst->sourceValueReadyAt(info.lowSource),
                  inst->sourceValueReadyAt(info.highSource),
                  inst->sourceValueReadyAt(info.divisorSource)}};
    for (const Tick at : op.inputs)
        panic_if(at == MaxTick, "Divide input has no published physical value");

    auto position = operations.end();
    while (position != operations.begin() &&
           std::prev(position)->inst->seqNum > inst->seqNum)
        --position;
    operations.insert(position, std::move(op));
    if (inst->isSquashed() || inst->getFault())
        inspectWaiters = true;
    ++stats.admitted;
    ++stats.actions[0];
    releaseAction(inst);
    arm(std::max(cpu->clockEdge(Cycles(1)), nextLaunch));
}

void
IntegerDivider::arm(Tick due)
{
    deadline = std::min(deadline, due);
    cpu->refreshPipelineWake();
}

void
IntegerDivider::noticeSquash()
{
    // Skipping a fixed interval must not defer cancellation, activity
    // accounting or drain until the result that would have ended it.
    inspectWaiters = true;
    arm(cpu->clockEdge(Cycles(1)));
}

void
IntegerDivider::finish(std::list<Operation>::iterator current)
{
    auto &op = *current;
    auto &inst = op.inst;
    inst->divideResults().owner = nullptr;
    if (op.arithmeticEnd) {
        assert(launched);
        --launched;
    }
    if (op.arithmeticActive)
        cpu->dividerStats.finish(false);
    if (inst->isSquashed() || inst->getFault() != NoFault) {
        if (inst->isInIQ())
            inst->clearInIQ();
        op.forwarding->cancel(inst);
        ++stats.cancelled;
    } else {
        op.forwarding->release(inst);
    }
    op.queue->processFUCompletion(inst, nullptr, -1);
    operations.erase(current);
    cpu->wakeCPU();
    if (operations.empty()) {
        deadline = MaxTick;
        if (drainState() == DrainState::Draining)
            signalDrainDone();
    }
}

void
IntegerDivider::launch(Operation &op, unsigned port, Tick now, Tick period)
{
    const auto &inst = op.inst;
    const auto info = inst->staticInst->intDivide();
    // SPR activity lasts six or ten cycles. Value deadlines are separate.
    nextLaunch = now + period * (info.bytes == 4 ? 6 : 10);
    op.arithmeticEnd = nextLaunch;
    ++launched;
    op.arithmeticActive = true;
    cpu->dividerStats.start(false);

    // EMR input-to-output priors, ordered low dividend, high dividend,
    // divisor. Charge the launch wait once to both outputs.
    const auto &matrix = info.bytes == 4 ? latency32 : latency64;
    const Tick wait = now - (op.admitted + period);
    for (unsigned result = 0; result < 2; ++result) {
        const auto &row = matrix[result];
        Tick ready = op.admitted +
            period * *std::min_element(row.begin(), row.end());
        for (unsigned input = 0; input < 3; ++input)
            ready = std::max(ready, op.inputs[input] + period * row[input]);
        op.outputs[result] = ready + wait;
    }
    // The arithmetic finish does not grant either transfer.
    inst->prepareIndependentResults(port);
    DPRINTF(IntDividerTiming,
        "launch seq=%llu pc=%#llx bytes=%u low=%#llx high=%#llx "
        "divisor=%#llx admitted=%llu qready=%llu rready=%llu\n",
        inst->seqNum, inst->pcState().instAddr(), info.bytes,
        inst->getRegOperand(inst->staticInst.get(), info.lowSource),
        inst->getRegOperand(inst->staticInst.get(), info.highSource),
        inst->getRegOperand(inst->staticInst.get(), info.divisorSource),
        op.admitted, op.outputs[0], op.outputs[1]);
    inst->evaluateResultValues(now);
    ++stats.evaluated;
    releaseAction(inst);
}

Tick
IntegerDivider::transfer(Operation &op, Tick now)
{
    const auto &inst = op.inst;
    const auto info = inst->staticInst->intDivide();
    Tick due = MaxTick;
    inst->operandRead.resultDue();
    for (unsigned result = 0; result < 2; ++result) {
        if (op.transferred & (1u << result))
            continue;
        if (now < op.outputs[result]) {
            due = std::min(due, op.outputs[result]);
            continue;
        }
        const auto dest = result ? info.remainderDest : info.quotientDest;
        op.transferred |= 1u << result;
        inst->publishDivideResult(dest, now);
        op.queue->wakeDependents(inst);
        if (!inst->isSquashed() && inst->getFault() == NoFault)
            inst->writeResultValue(dest);
    }
    return due;
}

void
IntegerDivider::service()
{
    ++stats.dividerServices;
    const Tick now = curTick();
    const Tick period = cpu->clockPeriod();
    Tick due = MaxTick;
    unsigned left = launched;
    const bool checkAll = std::exchange(inspectWaiters, false);
    for (auto it = operations.begin(); it != operations.end();) {
        // Once every previously launched operation has been serviced,
        // the rest can only launch or be cancelled. All share one gate.
        if (!left && now < nextLaunch && !checkAll && !inspectWaiters) {
            due = std::min(due, nextLaunch);
            break;
        }
        // Only this divider owns the record. Callbacks can request a
        // future service, but only finish() unlinks the current node.
        const auto current = it++;
        auto &op = *current;
        const auto &inst = op.inst;
        if (op.arithmeticEnd) {
            assert(left);
            --left;
        }
        if (op.arithmeticActive && now >= op.arithmeticEnd) {
            cpu->dividerStats.finish(false);
            op.arithmeticActive = false;
        }
        if (inst->isSquashed() || inst->getFault()) {
            finish(current);
            continue;
        }
        const bool start = !op.arithmeticEnd;
        if (start) {
            const Tick opening = std::max(nextLaunch, op.admitted + period);
            if (now < opening) {
                due = std::min(due, opening);
                continue;
            }
        }
        if (op.arithmeticActive)
            due = std::min(due, op.arithmeticEnd);
        if (start || op.internalStages < 2) {
            Cycles retry;
            const int port = op.pool->grantDividerPort(cpu, inst,
                ExecutionService::IntegerDivideStep, retry);
            if (port < 0) {
                assert(port == FUPool::ServiceBusy && retry > cpu->curCycle());
                due = std::min(due, cpu->clockEdge(retry - cpu->curCycle()));
                continue;
            }
            op.queue->recordDivideAction(inst, op.iqIndex);
            ++stats.actions[start ? 1 : 2 + op.internalStages];
            if (start) {
                launch(op, port, now, period);
                if (inst->isSquashed() || inst->getFault()) {
                    finish(current);
                    continue;
                }
            } else {
                ++op.internalStages;
                releaseAction(inst);
            }
            if (op.internalStages < 2) {
                due = std::min(due, now + period);
                continue;
            }
        }
        due = std::min(due, transfer(op, now));
        if (op.transferred == 3)
            finish(current);
    }
    if (!operations.empty() && due != MaxTick)
        arm(cpu->clockEdge(Cycles(divCeil(due - now, period))));
}

DrainState
IntegerDivider::drain()
{
    return operations.empty() ? DrainState::Drained : DrainState::Draining;
}

IntegerALU::IntegerALU(const IntegerALUParams &p)
    : IntExecutionResource(p), port(p.port)
{
    fatal_if(p.family != unsigned(IntExecutionFamily::ALU),
             "IntegerALU must serve the ALU family");
}

bool
IntegerALU::accepts(IntExecutionFamily requested, unsigned number, Tick now) const
{
    return number == port->number &&
        IntExecutionResource::accepts(requested, number, now);
}

} // namespace gem5::o3
