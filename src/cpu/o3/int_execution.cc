// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/int_execution.hh"

#include <algorithm>
#include <cstdlib>
#include <limits>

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
    : SimObject(p), stats(this)
{
    for (auto port : p.ports) {
        fatal_if(ports[port->number], "Duplicate execution port number");
        ports[port->number] = port;
    }
}

unsigned
ExecutionPorts::rotationStart(IntExecutionFamily family, uint16_t candidates) const
{
    const unsigned key = (unsigned(family) << 12) | candidates;
    auto cursor = cursors.find(key);
    return cursor == cursors.end() ? 0 : cursor->second;
}

int
ExecutionPorts::probe(IntExecutionFamily family, uint16_t candidates, Tick now,
                      uint16_t eligible) const
{
    const unsigned start = rotationStart(family, candidates);
    for (unsigned i = 0; i < 12; ++i) {
        const unsigned port = (start + i) % 12;
        if ((candidates & eligible & (1 << port)) && ports[port] &&
            ports[port]->available(now))
            return port;
    }
    return -1;
}

void
ExecutionPorts::commit(IntExecutionFamily family, uint16_t candidates,
                       unsigned port, Tick now)
{
    panic_if(port >= 12 || !(candidates & (1 << port)) || !ports[port] ||
             !ports[port]->available(now),
             "Invalid or conflicting execution-port grant");
    ports[port]->accept(now);
    cursors[(unsigned(family) << 12) | candidates] = (port + 1) % 12;
    stats.accepted[port]++;
    stats.acceptedByFamily[unsigned(family)][port]++;
}

ResultForwarding::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(deferred, statistics::units::Count::get(), "Consumers deferred by result paths"),
      ADD_STAT(wakeups, statistics::units::Count::get(), "Result-path wake events"),
      ADD_STAT(cancelled, statistics::units::Count::get(), "Cancelled result producers"),
      ADD_STAT(unissuedCancelled, statistics::units::Count::get(), "Cancelled unissued result producers"),
      ADD_STAT(lateSources, statistics::units::Count::get(), "Source bindings after producer PRF writeback")
{
    lateSources.init(7);
    const char *names[] = {"None", "ALU", "SHFT", "SlowInt", "BM", "Branch", "Divider"};
    for (unsigned i = 0; i < 7; ++i) lateSources.subname(i, names[i]);
}

ResultForwarding::ResultForwarding(const ResultForwardingParams &p)
    : SimObject(p), paths(p.paths),
      wakeEvent([this] { wakeConsumers(); }, name() + ".path_ready"), stats(this)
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
    const bool named = inst->staticInst->actionTiming &&
        !inst->staticInst->actionTiming->named.empty() &&
        !inst->bypassesIQ() && !inst->fusedLeader() && !inst->fusedFollower();
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &slot = producers[reg->flatIndex()];
        panic_if(slot.producer && slot.producer != inst &&
                 !slot.producer->isSquashed(),
                 "Result version reused before PRF writeback");
        const bool vector = !managed &&
            (!inst->staticInst->actionTiming ||
             !inst->staticInst->actionTiming->edges.empty()) &&
            !inst->bypassesIQ() &&
            (inst->isFloating() || inst->isVector() ||
             inst->staticInst->usesFpAddService());
        // Scalar timed actions also announce their future results. Preserve
        // their dynamic producer version for consumers with later reads.
        const bool scalar_action = inst->staticInst->actionTiming &&
            !inst->bypassesIQ() && !inst->fusedLeader() &&
            !inst->fusedFollower() &&
            (reg->is(IntRegClass) || reg->is(CCRegClass));
        if (!managed && !vector && !named && !scalar_action) {
            slot = {};
            continue;
        }
        Reference reference;
        if (vector)
            reference.vectorResult = std::make_shared<VectorResultState>();
        else
            reference.producer = inst;
        reference.destination = i;
        reference.family = inst->staticInst->intExecutionFamily();
        reference.role = inst->staticInst->intResultRole(i);
        reference.version = inst->seqNum;
        reference.tracked = true;
        slot = std::move(reference);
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
        if (!slot.tracked || slot.version != inst->seqNum ||
            !slot.vectorResult)
            continue;
        auto &result = *slot.vectorResult;
        result.domain = vectorDomain(inst, port, latency);
        result.nominalAt = cpu->clockEdge(latency);
    }
}

ResultForwarding::Source
ResultForwarding::source(PhysRegIdPtr reg) const
{
    if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
        return {};
    const auto &slot = producers[reg->flatIndex()];
    if (!slot.tracked) return {};
    if (slot.producer)
        return LiveIntegerSource{slot.producer, slot.destination};
    if (slot.vectorResult)
        return slot.vectorResult;
    if (collectLateSources)
        stats.lateSources[unsigned(slot.family)]++;
    if (paths.empty() && slot.nominal <= curTick())
        return {};
    return WrittenIntegerSource{slot.nominal, uint8_t(slot.port),
                                slot.family, slot.role};
}

bool
ResultForwarding::qualifies(const DynInstPtr &inst, unsigned consumer_port, Tick now) const
{
    return availableAt(inst, consumer_port) <= now;
}

Tick
ResultForwarding::availableAt(const DynInstPtr &inst, unsigned consumer_port,
                              bool *port_independent, RegIndex pending_source,
                              uint64_t sources_to_read, bool include_scheduled,
                              const BoundInstructionAction::Computation *computation) const
{
    if (port_independent)
        *port_independent = paths.empty();
    Tick ready = 0;
    const auto &sources = inst->sourceResults();
    if (sources.empty() && !inst->hasSegmentSources()) return ready;
    const Source no_source{};
    for (RegIndex source = 0; source < inst->numSrcRegs(); ++source) {
        if (source == pending_source ||
            (source < 64 && !(sources_to_read & (uint64_t(1) << source))))
            continue;
        const auto &segments = inst->sourceSegments(source);
        for (size_t part = 0; part < (segments.empty() ? 1 : segments.size()); ++part) {
        const auto &ref = segments.empty() ?
            (source < sources.size() ? sources[source] : no_source) :
            segments[part].forwarding;
        if (std::holds_alternative<std::monostate>(ref))
            continue;
        if (const auto *state =
                std::get_if<std::shared_ptr<VectorResultState>>(&ref)) {
            const auto &result = **state;
            if (port_independent)
                *port_independent = false;
            if (!result.ready || result.cancelled)
                return std::numeric_limits<Tick>::max();
            const auto *timing = inst->staticInst->actionTiming.get();
            Cycles latency(0);
            if (timing && !timing->named.empty() &&
                !inst->fusedLeader() && !inst->fusedFollower()) {
                panic_if(!computation || (sources_to_read & ~computation->inputs),
                         "Named action forwarding requires its computation");
                latency = Cycles(computation->publishAt - computation->readAt);
            } else if (timing && !timing->edges.empty()) {
                latency = Cycles(timing->executionCycles);
            } else if (timing && !timing->publishAt.empty()) {
                latency = Cycles(timing->publish(0));
            } else if (inst->iq) {
                latency = inst->iq->fuPool()->getOpLatency(inst);
            }
            const auto consumer = vectorDomain(inst, consumer_port, latency);
            int adjustment = vectorBypass(result.domain, consumer);
            // These legacy SSE forms use the instruction package's complete
            // 4-cycle MUL latency. Native destination/second-source MUL
            // chains and non-identity ADD/MUL chains confirm no additional
            // cycle on these paths. Keep other Table 2-5 cells unchanged.
            if (consumer == VectorDomain::Mul &&
                (result.domain == VectorDomain::Mul ||
                 result.domain == VectorDomain::FastAdder) &&
                inst->staticInst->timingTrait == StaticInst::TimingTrait::LegacyFpMultiply)
                adjustment = 0;
            const Tick delta = std::abs(adjustment) * cpu->clockPeriod();
            const Tick at = adjustment < 0 ?
                result.nominalAt - delta : result.nominalAt + delta;
            ready = std::max(ready, std::max(at, result.readyAt));
            continue;
        }
        IntExecutionFamily family;
        unsigned port;
        IntResultRole role;
        Tick nominal;
        Tick available = 0;
        const auto *live = std::get_if<LiveIntegerSource>(&ref);
        if (live) {
            const auto &producer = live->producer;
            if (producer->isSquashed() || producer->getFault() != NoFault)
                return MaxTick;
            available = producer->hasResultValue(live->destination) ?
                producer->resultAvailableAt(live->destination) :
                include_scheduled ? producer->scheduledResultAt(live->destination) :
                                    MaxTick;
            if (available == MaxTick)
                return MaxTick;
            family = producer->staticInst->intExecutionFamily();
            port = producer->resultProducerPort(live->destination);
            role = producer->staticInst->intResultRole(live->destination);
            nominal = producer->resultNominalAt(live->destination);
        } else {
            const auto &written = std::get<WrittenIntegerSource>(ref);
            family = written.family;
            port = written.port;
            role = written.role;
            nominal = written.nominal;
        }
        int adjustment = 0;
        bool matched = false;
        for (const auto path : paths) {
            if (!path->matchesProducer(family, port, role) ||
                !path->matchesConsumer(inst->staticInst->intExecutionFamily(),
                                       consumer_port, source))
                continue;
            panic_if(matched, "Overlapping result-path rules for one source and port");
            matched = true;
            adjustment = path->delay;
        }
        const int64_t signed_delta = adjustment;
        panic_if(adjustment && !cpu, "Unbound result-forwarding clock");
        const Tick delta = adjustment == 0 ? 0 :
            Tick(signed_delta < 0 ? -signed_delta : signed_delta) * cpu->clockPeriod();
        panic_if(signed_delta < 0 && nominal < delta, "Result path precedes simulation start");
        const Tick at = signed_delta < 0 ? nominal - delta : nominal + delta;
        panic_if(live && at < available,
                 "Result path precedes production of its real value");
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
ResultForwarding::armWake()
{
    Tick when = std::numeric_limits<Tick>::max();
    for (auto it = waiters.begin(); it != waiters.end();) {
        if (it->second.inst->isSquashed() || it->second.inst->isIssued())
            it = waiters.erase(it);
        else { when = std::min(when, it->second.when); ++it; }
    }
    if (when == std::numeric_limits<Tick>::max()) {
        if (wakeEvent.scheduled()) deschedule(wakeEvent);
    } else {
        // Another event at this tick may change the waiter set before the
        // already-scheduled wake event runs. Keep that wake at the current
        // tick so due consumers are handled without adding a cycle.
        panic_if(when < curTick(), "Result-path wake is overdue");
        if (wakeEvent.scheduled()) {
            if (wakeEvent.when() != when) reschedule(wakeEvent, when);
        } else schedule(wakeEvent, when);
    }
}

void
ResultForwarding::beginIssuePass()
{
    assert(!inIssuePass);
    inIssuePass = true;
    issueWaitersClean = false;
}

void
ResultForwarding::endIssuePass()
{
    assert(inIssuePass);
    inIssuePass = false;
}

void
ResultForwarding::updateWake(Tick old_when, Tick new_when)
{
    // The first update removes stale records, including memory instructions
    // resumed earlier in this synchronous issue pass. Any later waiter that
    // issues clears its own wait first, and no event runs mid-pass.
    if (!inIssuePass || !issueWaitersClean) {
        armWake();
        issueWaitersClean = inIssuePass;
        return;
    }
    if (wakeEvent.scheduled()) {
        const Tick earliest = wakeEvent.when();
        if (old_when == earliest && new_when > old_when)
            armWake();
        else if (new_when < earliest)
            reschedule(wakeEvent, new_when);
    } else if (new_when != std::numeric_limits<Tick>::max()) {
        schedule(wakeEvent, new_when);
    }
    // Schedule/reschedule still occurs at the original update call. Moving
    // insertion to the end would reorder equal-tick, equal-priority events.
}

void
ResultForwarding::defer(const DynInstPtr &inst, Tick when)
{
    panic_if(!cpu || when <= curTick() || when == std::numeric_limits<Tick>::max(),
             "Invalid deferred result consumer");
    auto [it, inserted] = waiters.emplace(inst->seqNum, Waiter{inst, when});
    const Tick old_when = inserted ?
        std::numeric_limits<Tick>::max() : it->second.when;
    if (inserted) stats.deferred++;
    else it->second.when = when;
    updateWake(old_when, when);
}

void
ResultForwarding::clearWait(const DynInstPtr &inst)
{
    const auto found = waiters.find(inst->seqNum);
    const Tick old_when = found == waiters.end() ?
        std::numeric_limits<Tick>::max() : found->second.when;
    if (found != waiters.end())
        waiters.erase(found);
    updateWake(old_when, std::numeric_limits<Tick>::max());
    checkDrain();
}

void
ResultForwarding::wakeConsumers()
{
    for (auto it = waiters.begin(); it != waiters.end();) {
        if (it->second.when <= curTick() || it->second.inst->isSquashed())
            it = waiters.erase(it);
        else ++it;
    }
    stats.wakeups++;
    cpu->wakeCPU();
    armWake();
    checkDrain();
}

void
ResultForwarding::publishVectorResult(const DynInstPtr &inst, RegIndex destination)
{
    const auto reg = inst->renamedDestIdx(destination);
    if (reg->is(InvalidRegClass) || reg->isAlwaysReady()) return;
    auto &reference = producers[reg->flatIndex()];
    if (!reference.tracked || reference.version != inst->seqNum ||
        !reference.vectorResult)
        return;
    auto &result = *reference.vectorResult;
    result.nominalAt = inst->scheduledResultAt(destination);
    result.readyAt = curTick();
    result.ready = true;
}

void
ResultForwarding::release(const DynInstPtr &inst)
{
    for (RegIndex i = 0; i < inst->numDestRegs(); ++i) {
        auto reg = inst->renamedDestIdx(i);
        if (reg->is(InvalidRegClass) || reg->isAlwaysReady())
            continue;
        auto &reference = producers[reg->flatIndex()];
        if (!reference.tracked || reference.version != inst->seqNum)
            continue;
        if (inst->isSquashed() || inst->getFault() != NoFault ||
            (reference.vectorResult && !inst->isIssued())) {
            if (reference.vectorResult)
                reference.vectorResult->cancelled = true;
            reference = {};
        } else {
            if (reference.vectorResult && !reference.vectorResult->ready) {
                panic_if(inst->lastWakeDependents == Tick(-1),
                         "Vector result released before wakeup");
                reference.vectorResult->readyAt = inst->lastWakeDependents;
                reference.vectorResult->ready = true;
            } else if (!reference.vectorResult) {
                reference.port = inst->resultProducerPort(i);
                reference.nominal = inst->resultNominalAt(i);
                reference.producer = nullptr;
            }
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
        auto &reference = producers[reg->flatIndex()];
        if (reference.tracked && reference.version == inst->seqNum) {
            if (reference.vectorResult)
                reference.vectorResult->cancelled = true;
            reference = {};
            removed = true;
        }
    }
    if (removed) {
        stats.cancelled++;
        if (!inst->isIssued()) stats.unissuedCancelled++;
    }
    clearWait(inst);
}

bool
ResultForwarding::empty() const
{
    if (!waiters.empty() || wakeEvent.scheduled()) return false;
    for (const auto &reference : producers)
        if (reference.producer || (reference.vectorResult &&
            !reference.vectorResult->ready && !reference.vectorResult->cancelled))
            return false;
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
IntExecutionResource::finishOperation()
{
    assert(inFlight);
    if (--inFlight == 0 && drainState() == DrainState::Draining)
        signalDrainDone();
}

class IntExecutionResource::ActionEvent : public Event
{
  public:
    enum class Action { Value, Completion, Writeback };
    ActionEvent(IntExecutionResource *resource, CPU *cpu,
                ResultForwarding *forwarding, const DynInstPtr &inst,
                InstructionQueue *queue, Action action, bool notify,
                bool same_tick, Tick value_at, Priority priority,
                std::vector<RegVal> inputs = {})
        : Event(priority, AutoDelete), resource(resource), cpu(cpu),
          forwarding(forwarding), inst(inst), queue(queue), action(action),
          notify(notify), sameTick(same_tick), valueAt(value_at),
          inputs(std::move(inputs))
    {}

    void process() override
    {
        if (action == Action::Value) {
            if (!inst->isSquashed() && inst->getFault() == NoFault) {
                inst->evaluateResultValues(valueAt, inputs.empty() ? nullptr : &inputs);
                ++resource->stats.values;
                if (inst->getFault() == NoFault) {
                    queue->wakeDependents(inst);
                    inst->setResultsWoken();
                    cpu->wakeCPU();
                }
            }
        } else if (action == Action::Completion) {
            ++resource->stats.completed;
        } else {
            if (sameTick) ++resource->stats.completed;
            if (!inst->isSquashed() && inst->getFault() == NoFault)
                inst->writeResultValues();
            forwarding->release(inst);
            ++resource->stats.written;
        }
        if (notify) {
            queue->processFUCompletion(inst, nullptr, -1);
            resource->finishOperation();
        }
    }
  private:
    IntExecutionResource *resource;
    CPU *cpu;
    ResultForwarding *forwarding;
    DynInstPtr inst;
    InstructionQueue *queue;
    Action action;
    bool notify, sameTick;
    Tick valueAt;
    const std::vector<RegVal> inputs;
};

void
IntExecutionResource::admit(CPU *cpu, ResultForwarding *forwarding,
                            const DynInstPtr &inst, unsigned port,
                            InstructionQueue *queue, Cycles latency, OperandRead read)
{
    const bool fused = inst->fusedFollower();
    panic_if(!fused && !accepts(inst->staticInst->intExecutionFamily(), port, curTick()),
             "Integer execution service accepted an invalid grant");
    if (!fused) nextAcceptance[port] = cpu->clockEdge(issueInterval);
    const Tick launch = curTick();
    ++inFlight;
    ++stats.admitted;
    if (read != OperandRead::Ready) {
        // A selection made before an operand arrives still owns its grant.
        // Sample after the next edge's result publication and load writeback.
        const Tick start = read == OperandRead::Fixed ?
            cpu->clockEdge(Cycles(1)) : launch;
        auto verify = [this, cpu, forwarding, inst, port, queue, start, latency, read] {
            if (queue->completeOperandRead(inst, port))
                startExecution(cpu, forwarding, inst, port, queue, start, latency, read);
            else
                finishOperation();
        };
        cpu->schedule(new EventFunctionWrapper(verify, "operand read",
            true, Event::CPU_Tick_Pri + 1), cpu->clockEdge(Cycles(1)));
    } else {
        startExecution(cpu, forwarding, inst, port, queue, launch, latency);
    }
}

void
IntExecutionResource::startExecution(CPU *cpu, ResultForwarding *forwarding,
        const DynInstPtr &inst, unsigned port, InstructionQueue *queue,
        Tick launch, Cycles latency, OperandRead read)
{
    const bool fused = inst->fusedFollower();
    const int64_t evaluation = int64_t(uint64_t(latency)) +
        forwarding->earliestAdjustment(inst, port);
    panic_if(evaluation < (fused ? 0 : 1), "Result path requires a value before a valid execution cycle");
    const Tick period = cpu->clockPeriod();
    const Tick value_at = launch + evaluation * period;
    inst->prepareResultValues(port, launch + uint64_t(latency) * period, value_at);
    queue->announceFixedResults(inst);
    std::vector<RegVal> inputs;
    if (read != OperandRead::Ready) {
        inputs.resize(inst->numSrcRegs());
        for (RegIndex i = 0; i < inst->numSrcRegs(); ++i)
            if (!inst->renamedSrcIdx(i)->is(MiscRegClass))
                inputs[i] = inst->getRegOperand(inst->staticInst.get(), i);
    }
    cpu->schedule(new ActionEvent(this, cpu, forwarding, inst, queue,
        ActionEvent::Action::Value, false, false, value_at,
        Event::Default_Pri, std::move(inputs)), value_at);
    const Tick completion_at = launch + uint64_t(latency + completionDelay) * period;
    const Tick writeback_at = launch + uint64_t(latency + prfDelay) * period;
    if (completion_at != writeback_at) {
        cpu->schedule(new ActionEvent(this, cpu, forwarding, inst, queue,
            ActionEvent::Action::Completion, completion_at > writeback_at,
            false, 0, Event::Priority(1)), completion_at);
    }

    const bool same_tick = completion_at == writeback_at;
    cpu->schedule(new ActionEvent(this, cpu, forwarding, inst, queue,
        ActionEvent::Action::Writeback, writeback_at >= completion_at,
        same_tick, 0, Event::Priority(2)), writeback_at);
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
      ADD_STAT(actions, statistics::units::Count::get(), "Preparation, divide launch and two further p1 action grants")
{
    actions.init(4);
}

IntegerDivider::IntegerDivider(const IntegerDividerParams &p)
    : SimObject(p), serviceEvent([this] { service(); }, name() + ".service", false,
                               Event::Priority(0)), stats(this)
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

bool
IntegerDivider::issue(CPU *owner, ResultForwarding *forwarding, FUPool *pool,
    const DynInstPtr &inst, InstructionQueue *queue, unsigned iq_index)
{
    fatal_if(cpu && cpu != owner, "Integer divider shared between different cores");
    cpu = owner;
    const auto info = inst->staticInst->intDivide();
    assert((info.bytes == 4 || info.bytes == 8) && inst->numDestRegs() == 2);
    const unsigned candidates = pool->portMask(inst);
    unsigned eligible = 0;
    for (unsigned p = 0; p < 12; ++p)
        if ((candidates & (1u << p)) && pool->portAvailable(p, curTick()) &&
            forwarding->availableAt(inst, p) <= curTick())
            eligible |= 1u << p;
    const int port = pool->sharedPorts()->probe(IntExecutionFamily::Divider,
                                               candidates, curTick(), eligible);
    if (port < 0) return false;
    pool->sharedPorts()->commit(IntExecutionFamily::Divider, candidates, port, curTick());
    pool->recordServiceGrant(ExecutionService::IntegerDividePrepare);
    cpu->recordExecutionAction(inst, port);
    inst->divisionManaged = true;
    auto op = std::make_shared<Operation>();
    op->inst = inst;
    op->pool = pool;
    op->forwarding = forwarding;
    op->queue = queue;
    op->iqIndex = iq_index;
    op->admitted = curTick();
    op->inputs = {inst->sourceValueReadyAt(info.lowSource),
                  inst->sourceValueReadyAt(info.highSource),
                  inst->sourceValueReadyAt(info.divisorSource)};
    for (const Tick at : op->inputs)
        panic_if(at == MaxTick, "Divide input has no published physical value");
    operations.push_back(op);
    ++stats.admitted;
    ++stats.actions[0];
    releaseAction(inst);
    arm();
    return true;
}

void
IntegerDivider::arm()
{
    if (!operations.empty() && !serviceEvent.scheduled())
        schedule(serviceEvent, cpu->clockEdge(Cycles(1)));
}

void
IntegerDivider::finish(const std::shared_ptr<Operation> &op)
{
    if (op->arithmeticActive) {
        cpu->dividerStats.finish(false);
        op->arithmeticActive = false;
    }
    if (op->inst->isSquashed() || op->inst->getFault() != NoFault) {
        if (op->inst->isInIQ()) op->inst->clearInIQ();
        op->forwarding->cancel(op->inst);
        ++stats.cancelled;
    } else {
        op->forwarding->release(op->inst);
    }
    op->queue->processFUCompletion(op->inst, nullptr, -1);
    operations.remove(op);
    cpu->wakeCPU();
    if (operations.empty()) {
        if (serviceEvent.scheduled()) deschedule(serviceEvent);
        if (drainState() == DrainState::Draining) signalDrainDone();
    }
}

class IntegerDivider::WriteEvent : public Event
{
  public:
    WriteEvent(IntegerDivider *divider, std::shared_ptr<Operation> operation,
               unsigned dest, unsigned result)
        : Event(Priority(1), AutoDelete), divider(divider),
          op(std::move(operation)), dest(dest), result(result)
    {}
    void process() override
    {
        if (!op->inst->isSquashed() && op->inst->getFault() == NoFault)
            op->inst->writeResultValue(dest);
        op->written |= 1u << result;
        if (op->written == 3) divider->finish(op);
    }
  private:
    IntegerDivider *divider;
    std::shared_ptr<Operation> op;
    unsigned dest, result;
};

void
IntegerDivider::service()
{
    const Tick now = curTick();
    const Tick period = cpu->clockPeriod();
    for (auto it = operations.begin(); it != operations.end();) {
        const auto op = *it++;
        auto inst = op->inst;
        if (op->arithmeticActive && now >= op->arithmeticEnd) {
            cpu->dividerStats.finish(false);
            op->arithmeticActive = false;
        }
        if (inst->isSquashed()) { finish(op); continue; }
        const auto info = inst->staticInst->intDivide();
        if (!op->launched) {
            if (now < nextLaunch || now < op->admitted + period ||
                !op->pool->portAvailable(1, now)) continue;
            op->pool->sharedPorts()->commit(IntExecutionFamily::Divider, 2, 1, now);
            op->pool->recordServiceGrant(ExecutionService::IntegerDivideStep);
            cpu->recordExecutionAction(inst, 1);
            op->queue->recordDivideAction(inst, op->iqIndex);
            ++stats.actions[1];
            nextLaunch = now + period * (info.bytes == 4 ? 6 : 10);
            op->launched = true;
            // Native SPR controls count six/ten arithmetic-active cycles
            // per 32/64-bit divide, independently of output publication.
            op->arithmeticEnd = nextLaunch;
            op->arithmeticActive = true;
            cpu->dividerStats.start(false);
            // EMR input -> output matrices, ordered low dividend, high
            // dividend, divisor. They are parameter priors, not an SPR
            // value-dependent duration function or a sum of duop latencies.
            const auto &matrix = info.bytes == 4 ? latency32 : latency64;
            const Tick wait = now - (op->admitted + period);
            for (unsigned result = 0; result < 2; ++result) {
                const auto &row = matrix[result];
                Tick ready = op->admitted + period * *std::min_element(row.begin(), row.end());
                for (unsigned input = 0; input < 3; ++input)
                    ready = std::max(ready, op->inputs[input] + period * row[input]);
                op->outputs[result] = ready + wait;
            }
            std::array<Tick, 2> times;
            times[info.quotientDest] = op->outputs[0];
            times[info.remainderDest] = op->outputs[1];
            inst->prepareDivideValues(times);
            DPRINTF(IntDividerTiming,
                "launch seq=%llu pc=%#llx bytes=%u low=%#llx high=%#llx "
                "divisor=%#llx admitted=%llu qready=%llu rready=%llu\n",
                inst->seqNum, inst->pcState().instAddr(), info.bytes,
                inst->getRegOperand(inst->staticInst.get(), info.lowSource),
                inst->getRegOperand(inst->staticInst.get(), info.highSource),
                inst->getRegOperand(inst->staticInst.get(), info.divisorSource),
                op->admitted, op->outputs[0], op->outputs[1]);
            inst->evaluateResultValues(now);
            ++stats.evaluated;
            releaseAction(inst);
            if (inst->getFault() != NoFault) { finish(op); continue; }
        }
        // The published duop list gives three p1 actions but does not give
        // their internal graph. Use a bounded sequence of port grants, then
        // apply the independent input/output matrix to result publication.
        if (op->internalStages < 2 && op->pool->portAvailable(1, now)) {
            op->pool->sharedPorts()->commit(IntExecutionFamily::Divider, 2, 1, now);
            op->pool->recordServiceGrant(ExecutionService::IntegerDivideStep);
            cpu->recordExecutionAction(inst, 1);
            op->queue->recordDivideAction(inst, op->iqIndex);
            ++stats.actions[2 + op->internalStages];
            ++op->internalStages;
            releaseAction(inst);
        }
        for (unsigned result = 0; result < 2; ++result) {
            if (op->internalStages != 2 || (op->transferred & (1u << result)) ||
                now < op->outputs[result]) continue;
            const unsigned dest = result == 0 ? info.quotientDest : info.remainderDest;
            op->transferred |= 1u << result;
            inst->publishDivideResult(dest, now);
            op->queue->wakeDependents(inst);
            cpu->schedule(new WriteEvent(this, op, dest, result), now);
        }
    }
    arm();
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
