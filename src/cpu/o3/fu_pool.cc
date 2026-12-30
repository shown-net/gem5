/*
 * Copyright (c) 2012-2013, 2025 Arm Limited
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
 * Copyright (c) 2006 The Regents of The University of Michigan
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

#include "cpu/o3/fu_pool.hh"

#include "base/bitfield.hh"

#include <algorithm>
#include <limits>
#include <sstream>

#include "cpu/func_unit.hh"
#include "cpu/instruction_action.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/InstructionService.hh"

namespace gem5
{

namespace o3
{

namespace
{
constexpr unsigned firstNamedService = unsigned(ExecutionService::IntegerAlu);

ExecutionService
serviceByName(const std::string &name)
{
    const auto first = executionServiceNames.begin() + firstNamedService;
    const auto last = executionServiceNames.end();
    const auto match = std::find(first, last, std::string_view(name));
    fatal_if(match == last, "Unknown execution service %s", name);
    return static_cast<ExecutionService>(match - executionServiceNames.begin());
}

std::vector<std::string>
instructionUnitNames(const FUPoolParams &p)
{
    auto names = p.instructionUnits;
    for (auto *service : p.instructionServices) {
        const auto name = executionServiceNames[unsigned(service->service)];
        if (std::find(names.begin(), names.end(), name) == names.end())
            names.emplace_back(name);
    }
    return names;
}
}

InstructionService::InstructionService(const InstructionServiceParams &p)
    : SimObject(p), service(serviceByName(p.service)), latency(p.latency),
      interval(p.interval), pipelined(p.pipelined)
{
    fatal_if(p.ports.empty() || !latency || !interval,
             "%s requires ports, latency and admission interval", p.service);
    for (const unsigned port : p.ports) {
        fatal_if(port >= 12 || (ports & (1u << port)),
                 "Invalid or duplicate port %u in %s", port, p.service);
        ports |= 1u << port;
    }
}

////////////////////////////////////////////////////////////////////////////
//
//  A pool of function units
//

inline void
FUPool::FUIdxQueue::addFU(int fu_idx)
{
    funcUnitsIdx.push_back(fu_idx);
    ++size;
}

FUPool::~FUPool()
{
    for (FuncUnit* fu : funcUnits) {
        delete fu;
    }
}


// Constructor
FUPool::PoolStats::PoolStats(FUPool *pool,
                             const std::vector<std::string> &instruction_units)
    : statistics::Group(pool),
      ADD_STAT(issuedByUnit, statistics::units::Count::get(),
               "Model FU reservations, including paired store-data slots"),
      ADD_STAT(fpDiv64PowerOfTwoIssued, statistics::units::Count::get(),
               "Admitted normal SSE double divides using the power-of-two timing candidate"),
      ADD_STAT(fpSqrt64ShortIssued, statistics::units::Count::get(),
               "Admitted short scalar double square roots, including speculative issues"),
      ADD_STAT(fpDiv64AssistIssued, statistics::units::Count::get(),
               "Admitted masked SSE double divide assist candidates; includes speculative work, not retired ASSISTS.FP")
{
    if (instruction_units.empty())
        return;
    instructionGrants = std::make_unique<statistics::Vector>(this,
        "instructionGrants", statistics::units::Count::get(),
        "Accepted actions by their configured instruction execution unit");
    instructionGrants->init(instruction_units.size());
    for (unsigned i = 0; i < instruction_units.size(); ++i)
        instructionGrants->subname(i, instruction_units[i]);
}
void
FUPool::bindIntegerResources(ExecutionPorts *ports, ResultForwarding *results)
{
    const auto &resources = ports->params();
    integerDivider = resources.intDivider;
    fatal_if(!results || resources.intALUs.empty(),
             "Integer execution requires ports, ALUs and result forwarding");
    fatal_if(executionPorts && executionPorts != ports,
             "One FU coordinator cannot belong to different cores");
    executionPorts = ports;
    fatal_if(numFU != 12 || !services[firstNamedService].config,
             "Shared execution ports require a complete instruction service table");
    for (const auto &service : services) {
        if (!service.config)
            continue;
        for (unsigned port = 0; port < 12; ++port) {
            fatal_if((service.config->ports & (1u << port)) && !ports->get(port),
                     "Execution service refers to disconnected p%u", port);
        }
    }
    forwarding = results;
    integerResources = {nullptr, nullptr, resources.intSHFT, resources.intSlow,
                        resources.intBM, resources.intBranch};
    integerALUs.fill(nullptr);
    for (auto unit : resources.intALUs) {
        auto port = unit->connection();
        fatal_if(ports->get(port->number) != port || integerALUs[port->number],
                 "ALU must connect to one unique shared execution port");
        integerALUs[port->number] = unit;
    }
    for (auto mask = services[firstNamedService].config->ports; mask; mask &= mask - 1)
        fatal_if(!integerALUs[findLsbSet(mask)],
                 "Integer ALU service requires a connected ALU on p%u",
                 findLsbSet(mask));
}

bool
FUPool::explicitAction(const DynInstPtr &inst)
{
    return inst->staticInst->actionTiming &&
           !inst->fusedFollower() && !inst->fusedLeader();
}

FUPool::Route
FUPool::route(const DynInstPtr &inst) const
{
    if (explicitAction(inst))
        return Route::Explicit;
    if (inst->repFunctional())
        return Route::Unit;
    if (inst->staticInst->intDivide().bytes && integerDivider)
        return Route::Divide;
    const auto family = inst->staticInst->intExecutionFamily();
    if (!executionPorts || family == IntExecutionFamily::Divider)
        return Route::Unit;
    // The functional branch half of a fused pair uses its leader's grant.
    if (inst->fusedFollower())
        return integerResources.at(unsigned(IntExecutionFamily::Branch)) ?
               Route::Integer : Route::Unit;
    return family != IntExecutionFamily::None &&
           (integerResources.at(unsigned(family)) || family == IntExecutionFamily::ALU) ?
           Route::Integer : Route::Unit;
}

PortBinding
FUPool::reservePort(const DynInstPtr &inst)
{
    // A load preceding a fused compare retains its own memory service.
    if (!executionPorts || inst->isMemRef() || !inst->issueSlots())
        return {};

    const auto kind = route(inst);
    const PortRequest request{
        .service = inst->staticInst->executionService(),
        .routed = kind == Route::Explicit || kind == Route::Integer,
        .branchFamily = inst->staticInst->intExecutionFamily() ==
                        IntExecutionFamily::Branch,
        .fusedLeader = inst->fusedLeader(),
        .fusedFollower = inst->fusedFollower(),
    };
    if (!request.eligible())
        return {};

    return executionPorts->backlog.reserve(
        curTick(), portMask(inst), inst->inReadyQueue(),
        request.branch() ? inst->cpu->clockPeriod() : 0);
}

uint16_t
FUPool::portMask(const DynInstPtr &inst) const
{
    if (!executionPorts || !inst->issueSlots())
        return 0;
    if (inst->portBinding.mask)
        return inst->portBinding.mask;
    if (explicitAction(inst))
        return inst->staticInst->actionTiming->ports;
    const auto service = inst->staticInst->executionService();
    const auto steer = [&](uint16_t ports) -> uint16_t {
        // Both the integer route and the narrow ALU service execute
        // the fused branch on the producer's single grant.
        if (inst->fusedLeader()) {
            const auto *branch =
                services[unsigned(ExecutionService::Branch)].config;
            panic_if(!branch, "Missing branch service for fused %s",
                     inst->staticInst->getName());
            return PortRequest::fusedPorts(ports, branch->ports);
        }
        // Forward conditional targets with sufficient separation can
        // use both branch lanes, as can fall-through branches.
        constexpr uint16_t target = 1u << 6;
        if (service == ExecutionService::Branch && (ports & target) &&
            (inst->isUncondCtrl() || (inst->readPredTaken() &&
             !(inst->isDirectCtrl() && inst->readPredTarg().instAddr() >=
               inst->pcState().instAddr() + 32))))
            return target;
        return ports;
    };
    if (usesIntegerResources(inst)) {
        auto mask = serviceFor(inst).config->ports;
        if (const auto routes = inst->staticInst->servicePortMask()) {
            mask &= routes;
            panic_if(!mask, "No integer service port for %s",
                     inst->staticInst->getName());
        }
        return steer(mask);
    }
    if (!needsUnit(inst))
        return 0;
    if (service == ExecutionService::Generic)
        return capablePorts[inst->opClass()];
    auto ports = serviceFor(inst).config->ports;
    const auto *override = inst->staticInst->nativeServiceTiming;
    if (override && override->ports) {
        panic_if(override->ports & ~ports,
                 "Instruction %s requests ports outside its service",
                 inst->staticInst->getName());
        ports = override->ports;
    }
    if (const auto mask = inst->staticInst->servicePortMask()) {
        ports &= mask;
        panic_if(!ports, "No service port for %s", inst->staticInst->getName());
    }
    return steer(ports);
}

bool
FUPool::inputsReady(const DynInstPtr &inst, uint64_t mask)
{
    for (; mask; mask &= mask - 1) {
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
    }
    return true;
}

Tick
FUPool::actionReadyAt(const DynInstPtr &inst, unsigned port,
                      uint64_t captured) const
{
    const auto &timing = *inst->staticInst->actionTiming;
    if (timing.named.empty()) {
        return forwarding ? forwarding->availableAt(
            inst, {.port = port, .inputs = timing.launchInputs}) : 0;
    }

    // A named service may latch a subset of independent computations.
    // A later grant is useful only if it can latch another one.
    Tick earliest = MaxTick;
    for (unsigned n = 0; n < timing.named.size(); ++n) {
        const auto &step = timing.named[n];
        if ((captured & (uint64_t(1) << n)) ||
            !inputsReady(inst, step.inputs))
            continue;
        if (!forwarding || !step.inputs)
            return 0;
        const Tick at = forwarding->availableAt(
            inst, {.port = port, .inputs = step.inputs, .computation = &step});
        earliest = std::min(earliest, at);
    }
    return earliest;
}

int
FUPool::matchAction(CPU *cpu, const DynInstPtr &inst, uint64_t captured,
                    Tick &next)
{
    const auto &timing = *inst->staticInst->actionTiming;
    fatal_if(!executionPorts,
             "Instruction actions require shared execution ports");
    auto &lanes = unitLanes.at(timing.unit);
    const Cycles cycle = cpu->curCycle();
    bool open_lane = false;
    next = MaxTick;
    // Visit in grant order. Only a failed match needs a retry deadline
    // across every eligible path.
    const auto bound = inst->portBinding.mask;
    const auto candidates = bound ? bound : timing.ports;
    const auto start = executionPorts->rotationStart(IntExecutionFamily::None,
                                                      candidates);
    for (auto mask = candidates; mask;) {
        const unsigned port = ExecutionPorts::firstPort(mask, start);
        mask &= ~(1u << port);
        if (!portAvailable(port, curTick())) {
            next = std::min(next, cpu->clockEdge(Cycles(1)));
            continue;
        }
        const auto available = lanes[timing.shared ? 0 : port];
        if (cycle < available) {
            next = std::min(next, cpu->clockEdge(available - cycle));
            continue;
        }
        open_lane = true;
        const Tick ready = actionReadyAt(inst, port, captured);
        if (ready <= curTick())
            return port;
        next = std::min(next, ready);
    }
    // A uniform IQ heap needs the same port and unit lanes. A forwarding
    // failure after reaching an open lane belongs to this candidate alone.
    return open_lane ? NoFreeFU : ServiceBusy;
}

unsigned
FUPool::grantAction(CPU *cpu, const DynInstPtr &inst, unsigned port)
{
    const auto &timing = *inst->staticInst->actionTiming;
    auto &lanes = unitLanes.at(timing.unit);
    executionPorts->commit(IntExecutionFamily::None, timing.ports, port, curTick());
    // Several folded sources still use a single service. Charge its
    // interval immediately. Delay publication only after a successful read.
    const bool folded = (timing.foldedInputCycles || timing.foldedIssueCycles) &&
        cpu->usesFoldedInput(inst, timing.launchInputs);
    Cycles interval(timing.interval);
    if (folded)
        interval += Cycles(timing.foldedIssueCycles);
    lanes[timing.shared ? 0 : port] = cpu->curCycle() + interval;
    ++stats.issuedByUnit[port];
    ++(*stats.instructionGrants)[timing.unit];
    cpu->recordPortGrant(inst, port);
    return folded ? timing.foldedInputCycles : 0;
}

int
FUPool::grantDivide(CPU *cpu, const DynInstPtr &inst,
                    InstructionQueue *queue, unsigned iq_index, Cycles &retry)
{
    const int port = grantDividerPort(cpu, inst,
        ExecutionService::IntegerDividePrepare, retry);
    if (port >= 0)
        integerDivider->issue(cpu, forwarding, this, inst, queue, iq_index);
    return port;
}

int
FUPool::grantDividerPort(CPU *cpu, const DynInstPtr &inst,
                         ExecutionService kind, Cycles &retry)
{
    const bool prepare = kind == ExecutionService::IntegerDividePrepare;
    assert(prepare || kind == ExecutionService::IntegerDivideStep);
    const auto &service = services[unsigned(kind)];
    const auto candidates = service.config->ports;
    const auto &lanes = unitLanes[service.unit];
    const Cycles cycle = cpu->curCycle();
    const Tick now = curTick();
    bool open = false;
    uint16_t eligible = 0;
    retry = Cycles(MaxTick);
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        if (cycle < lanes[port] || !portAvailable(port, now)) {
            retry = std::min(retry, std::max(lanes[port], cycle + Cycles(1)));
            continue;
        }
        open = true;
        // The preparation reads the sources. Internal steps use the
        // operands already captured by the divider.
        if (!prepare || forwarding->availableAt(inst, {.port = port}) <= now)
            eligible |= 1u << port;
    }
    if (!eligible)
        return open ? NoFreeFU : ServiceBusy;
    constexpr auto family = IntExecutionFamily::Divider;
    const auto port = executionPorts->choose(family, candidates, eligible);
    executionPorts->commit(family, candidates, port, now);
    reserveService(service, port, cycle);
    cpu->recordPortGrant(inst, port);
    cpu->recordExecutionStart(inst);
    return port;
}

FUPool::IntegerMatch
FUPool::matchInteger(CPU *cpu, const DynInstPtr &inst, Tick &next_path,
                     RegIndex predicted_source)
{
    next_path = MaxTick;
    const auto family = inst->staticInst->intExecutionFamily();
    if (inst->fusedFollower()) {
        next_path = forwarding->availableAt(inst, {.port = 12});
        if (next_path > curTick())
            return {};
        return {integerResources.at(unsigned(IntExecutionFamily::Branch)), 12};
    }
    const uint16_t candidates = portMask(inst);
    const auto grant_family = inst->fusedLeader() ? IntExecutionFamily::Branch : family;
    const auto resourceAt = [this, family](unsigned port) -> IntExecutionResource * {
        return family == IntExecutionFamily::ALU
            ? integerALUs[port] : integerResources.at(unsigned(family));
    };
    auto &service = services[unsigned(inst->staticInst->executionService())];
    const Cycles cycle = cpu->curCycle();
    const Tick now = curTick();
    const auto start = executionPorts->rotationStart(grant_family, candidates);
    auto remaining = candidates;
    Tick common_ready = 0;
    bool common_sources = false;
    bool open_lane = false;
    while (remaining) {
        const unsigned port = ExecutionPorts::firstPort(remaining, start);
        remaining &= ~(1u << port);
        auto resource = resourceAt(port);
        if (!resource)
            continue;
        if (!common_sources)
            common_ready = forwarding->availableAt(
                inst, {.port = port, .predicted = predicted_source},
                &common_sources);
        // Even a busy port with a ready path can win on the next edge.
        // Delay the whole consumer only if every possible path is late.
        next_path = std::min(next_path, common_ready);
        if (common_sources && common_ready > now)
            return {};
        if (!portAvailable(port, now) || cycle < unitLanes[service.unit][port] ||
            !resource->accepts(family, port, now))
            continue;
        open_lane = true;
        if (common_ready <= now)
            return {resource, port};
    }
    // All units may be closed even when the physical port is free.
    // A late forwarding path alone cannot stop the other consumers.
    return {.serviceBusy = !open_lane && next_path <= now};
}

void
FUPool::grantInteger(CPU *cpu, const DynInstPtr &inst, InstructionQueue *queue,
                     IntegerMatch match)
{
    if (!inst->fusedFollower()) {
        const auto family = inst->fusedLeader() ? IntExecutionFamily::Branch :
                            inst->staticInst->intExecutionFamily();
        executionPorts->commit(family, portMask(inst), match.port, curTick());
        reserveService(serviceFor(inst), match.port, cpu->curCycle());
        cpu->recordPortGrant(inst, match.port);
    }
    const auto latency = inst->fusedFollower() ? Cycles(0) : getOpLatency(inst);
    match.resource->admit(cpu, forwarding, inst, match.port, queue, latency);
}

bool
FUPool::grantForwardRead(CPU *cpu, const DynInstPtr &inst)
{
    // An invalid bypass is rejected at operand read. It consumes the
    // dispatch port on this edge but no functional-unit interval.
    const auto candidates = portMask(inst);
    const auto family = explicitAction(inst) ? IntExecutionFamily::None :
        inst->staticInst->intExecutionFamily();
    uint16_t eligible = 0;
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        if (portAvailable(port, curTick()))
            eligible |= 1u << port;
    }
    if (!eligible)
        return false;
    const auto port = executionPorts->choose(family, candidates, eligible);
    executionPorts->commit(family, candidates, port, curTick());
    cpu->recordPortGrant(inst, port);
    return true;
}

int
FUPool::grantInternalAlu(CPU *cpu, uint16_t allowed)
{
    const auto cycle = cpu->curCycle();
    // No operand read, register write or completion event. The service
    // owner tracks completion. Share the normal ALU lanes and port cursor.
    constexpr auto family = IntExecutionFamily::ALU;
    auto &service = services[unsigned(ExecutionService::IntegerAlu)];
    panic_if(!executionPorts || !service.config,
             "Internal integer work requires an ALU service");
    auto &lanes = unitLanes[service.unit];
    const uint16_t candidates = allowed ? service.config->ports & allowed :
                                          service.config->ports;
    panic_if(!candidates, "No ALU lane for the pending sequencer action");
    const Tick now = curTick();
    uint16_t eligible = 0;
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        const auto *unit = integerALUs[port];
        if (cycle >= lanes[port] && portAvailable(port, now) &&
            unit->accepts(family, port, now))
            eligible |= 1u << port;
    }
    if (!eligible)
        return NoFreeFU;
    const auto port = executionPorts->choose(family, candidates, eligible);
    executionPorts->commit(family, candidates, port, now);
    integerALUs[port]->reserveLane(cpu, family, port);
    reserveService(service, port, cycle);
    ++stats.issuedByUnit[port];
    return port;
}

void
FUPool::takeOverFrom()
{
    std::fill(fpDividerNextIssue.begin(), fpDividerNextIssue.end(), Cycles(0));
    x87StoreNextIssue = Cycles(0);
    std::fill(sqrtSecondSlot.begin(), sqrtSecondSlot.end(), false);
    for (auto &lanes : unitLanes)
        lanes = {};
    if (forwarding)
        forwarding->reset();
}

FUPool::FUPool(const Params &p)
    : SimObject(p),
      fpDiv64ActiveCycles(p.fpDiv64ActiveCycles),
      fpDiv32ActiveCycles(p.fpDiv32ActiveCycles),
      fpDiv64PowerOfTwoLatency(p.fpDiv64PowerOfTwoLatency),
      fpDiv64PowerOfTwoActiveCycles(p.fpDiv64PowerOfTwoActiveCycles),
      fpSqrt64ActiveCycles(p.fpSqrt64ActiveCycles),
      fpSqrt64ShortLatency(p.fpSqrt64ShortLatency),
      fpSqrt64ShortActiveCycles(p.fpSqrt64ShortActiveCycles),
      fpSqrt64ShortPairInterval(p.fpSqrt64ShortPairInterval),
      fpDiv64AssistLatency(p.fpDiv64AssistLatency),
      fpDiv64AssistInterval(p.fpDiv64AssistInterval),
      fpDiv64AssistActiveCycles(p.fpDiv64AssistActiveCycles),
      branchPorts(p.branchPorts),
      stats(this, instructionUnitNames(p))
{
    numFU = 0;

    funcUnits.clear();

    maxOpLatencies.fill(Cycles(0));
    pipelined.fill(true);

    const auto names = instructionUnitNames(p);
    unitLanes.resize(names.size());
    for (const auto *service : p.instructionServices) {
        auto &bound = services[unsigned(service->service)];
        fatal_if(bound.config, "Duplicate execution service %s", service->name());
        bound.config = service;
        if (service->service == ExecutionService::StoreData) {
            for (auto mask = service->ports; mask; mask &= mask - 1)
                storeDataPorts.push_back(findLsbSet(mask));
        }
        const auto name = executionServiceNames[unsigned(service->service)];
        bound.unit = std::find(names.begin(), names.end(), name) - names.begin();
    }
    if (!p.instructionServices.empty()) {
        for (unsigned service = firstNamedService; service < services.size();
             ++service) {
            fatal_if(!services[service].config, "Missing execution service %s",
                     std::string(executionServiceNames[service]));
        }
    }

    //
    //  Iterate through the list of FUDescData structures
    //
    for (FUDesc *i : p.FUList) {
        //
        //  Don't bother with this if we're not going to create any FU's
        //
        if (i->number) {
            //
            //  Create the FuncUnit object from this structure
            //   - add the capabilities listed in the FU's operation
            //     description
            //
            //  We create the first unit, then duplicate it as needed
            //
            FuncUnit *fu = new FuncUnit;
            std::array<Cycles, Num_OpClasses> intervals;
            intervals.fill(Cycles(1));

            for (OpDesc *j : i->opDescList) {
                fatal_if(j->issueLat < Cycles(1),
                         "FU issue interval must be positive");
                intervals[j->opClass] = j->issueLat;
                // indicate that this pool has this capability
                capabilityList.set(j->opClass);

                // Add each of the FU's that will have this capability to the
                // appropriate queue.
                for (int k = 0; k < i->number; ++k) {
                    fuPerCapList[j->opClass].addFU(numFU + k);
                    if (numFU + k < 12)
                        capablePorts[j->opClass] |= 1u << (numFU + k);
                }

                // indicate that this FU has the capability
                fu->addCapability(j->opClass, j->opLat, j->pipelined);

                if (j->opLat > maxOpLatencies[j->opClass])
                    maxOpLatencies[j->opClass] = j->opLat;

                if (!j->pipelined)
                    pipelined[j->opClass] = false;
            }

            numFU++;

            //  Add the appropriate number of copies of this FU to the list
            fu->name = i->name() + "(0)";
            funcUnits.push_back(fu);
            issueIntervals.push_back(intervals);

            for (int c = 1; c < i->number; ++c) {
                std::ostringstream s;
                numFU++;
                FuncUnit *fu2 = new FuncUnit(*fu);

                s << i->name() << "(" << c << ")";
                fu2->name = s.str();
                funcUnits.push_back(fu2);
                issueIntervals.push_back(intervals);
            }
        }
    }

    unitBusy.resize(numFU);
    nextIssue.resize(numFU);
    fpDividerNextIssue.resize(numFU, Cycles(0));
    sqrtSecondSlot.resize(numFU, false);
    fatal_if(fpSqrt64ShortLatency && fpSqrt64ShortPairInterval < 2,
             "Two scalar square roots require at least two issue cycles");
    for (auto &ready : nextIssue)
        ready.fill(Cycles(0));
    pairedUnit.resize(numFU, -1);
    stats.issuedByUnit.init(numFU);
    for (int i = 0; i < numFU; ++i)
        stats.issuedByUnit.subname(i, "unit" + std::to_string(i));
    for (auto idx : storeDataPorts)
        fatal_if(idx >= static_cast<unsigned>(numFU), "Store-data port index outside FU pool");
    for (auto idx : branchPorts)
        fatal_if(idx >= static_cast<unsigned>(numFU), "Branch port index outside FU pool");

    for (int i = 0; i < numFU; i++) {
        unitBusy[i] = false;
    }
}

bool
FUPool::needsUnit(const DynInstPtr &inst) const
{
    // With no dedicated branch resource, the functional follower still
    // checks forwarding in matchSpecial without claiming another unit.
    if (executionPorts && inst->fusedFollower())
        return false;
    const auto service = inst->staticInst->executionService();
    return service == ExecutionService::Generic ? inst->opClass() != No_OpClass :
        service != ExecutionService::Functional &&
        service != ExecutionService::PerfCounterRead &&
        service != ExecutionService::TimestampRead;
}

const FUPool::BoundService &
FUPool::serviceFor(const DynInstPtr &inst) const
{
    const auto &service = services[unsigned(inst->staticInst->executionService())];
    panic_if(!service.config, "Missing service binding for %s",
             inst->staticInst->getName());
    return service;
}

bool
FUPool::isCapable(const DynInstPtr &inst) const
{
    const auto service = inst->staticInst->executionService();
    if (!needsUnit(inst) || usesIntegerResources(inst))
        return true;
    if (inst->staticInst->actionTiming)
        return executionPorts;
    if (service != ExecutionService::Generic)
        return services[unsigned(service)].config;
    return capabilityList[inst->opClass()];
}

Cycles
FUPool::getOpLatency(const DynInstPtr &inst) const
{
    if (const auto *timing = inst->staticInst->nativeServiceTiming)
        if (timing->publishAt)
            return Cycles(timing->publishAt);
    const auto service = inst->staticInst->executionService();
    if (service == ExecutionService::Generic)
        return maxOpLatencies[inst->opClass()];
    return needsUnit(inst) ? serviceFor(inst).config->latency : Cycles(1);
}

bool
FUPool::isPipelined(const DynInstPtr &inst) const
{
    return inst->staticInst->executionService() == ExecutionService::Generic ?
        pipelined[inst->opClass()] : serviceFor(inst).config->pipelined;
}

bool
FUPool::normalPowerOfTwoDivide64(const DynInstPtr &inst) const
{
    const auto *si = inst->staticInst.get();
    const unsigned kind = si->sseArithmeticKind();
    const bool stack = si->isArchitecturalX87() && si->numSrcRegs() == 2;
    if (!stack && (kind != 1 || si->numSrcRegs() != 3) &&
        (kind != 3 || si->numSrcRegs() != 4))
        return false;

    // Legacy scalar/packed SSE divide operands are old-low, old-high,
    // divisor-low[, divisor-high]. Read ready functional values through
    // DynInst so unpublished producer results retain their forwarding owner.
    const auto normal_lane = [](uint64_t numerator, uint64_t divisor) {
        const unsigned n_exp = (numerator >> 52) & 0x7ff;
        const unsigned d_exp = (divisor >> 52) & 0x7ff;
        if (!n_exp || n_exp == 0x7ff || !d_exp || d_exp == 0x7ff ||
            (divisor & ((uint64_t(1) << 52) - 1)))
            return false;
        const int result_exp = int(n_exp) - int(d_exp) + 1023;
        return result_exp > 0 && result_exp < 0x7ff;
    };
    if (stack)
        return normal_lane(inst->getRegOperand(si, 0),
                           inst->getRegOperand(si, 1));
    if (!normal_lane(inst->getRegOperand(si, 0),
                     inst->getRegOperand(si, 2)))
        return false;
    return kind == 1 || normal_lane(inst->getRegOperand(si, 1),
                                   inst->getRegOperand(si, 3));
}

void
FUPool::startFpDivider(CPU *cpu, const DynInstPtr &inst, int port,
                       bool divide64, bool divide32,
                       Cycles &latency, Cycles &next)
{
    const auto *si = inst->staticInst.get();
    // Mxmmsqrtd reads the radicand in source 0 and the preserved upper
    // half in source 1. Do not classify packed operations by their low lane.
    const bool scalar_sqrt = inst->opClass() == X86FloatSqrt64Op &&
        si->sseArithmeticKind() == 1 && si->numSrcRegs() == 2;
    bool short_sqrt = false;
    if (scalar_sqrt && fpSqrt64ShortLatency) {
        const uint64_t value = inst->getRegOperand(si, 0);
        const unsigned exponent = (value >> 52) & 0x7ff;
        // The binary64 bias is odd. An even unbiased exponent and no
        // fraction select a power of four. Both signed zeros are fast.
        short_sqrt = (value << 1) == 0 ||
            (!(value >> 63) && (exponent & 1) && exponent != 0x7ff &&
             !(value & ((uint64_t(1) << 52) - 1)));
    }
    if (short_sqrt) {
        const auto now = cpu->curCycle();
        const bool second = sqrtSecondSlot[port] &&
            now == fpDividerNextIssue[port];
        latency = fpSqrt64ShortLatency;
        // Model a 4.5 cycle interval with alternating 4/5-cycle slots.
        // Both the class lane and the shared divider must open together.
        next = now + Cycles((fpSqrt64ShortPairInterval + second) / 2);
        sqrtSecondSlot[port] = !second;
        ++stats.fpSqrt64ShortIssued;
    } else {
        sqrtSecondSlot[port] = false;
    }
    const bool power_of_two = divide64 && fpDiv64PowerOfTwoLatency &&
        normalPowerOfTwoDivide64(inst);
    if (power_of_two) {
        if (!si->isArchitecturalX87())
            latency = fpDiv64PowerOfTwoLatency;
        ++stats.fpDiv64PowerOfTwoIssued;
    }
    using Assist = StaticInst::DivideAssist;
    inst->divideAssist = divide64 && fpDiv64AssistLatency ?
        si->maskedSSEDivideAssist64(inst.get()) : Assist::None;
    const bool assist = inst->divideAssist != Assist::None;
    const bool long_result = inst->divideAssist == Assist::Underflow &&
        (inst->getRegOperand(si, 2) & ((uint64_t(1) << 52) - 1));
    if (assist) {
        latency = fpDiv64AssistLatency + Cycles(long_result);
        next = cpu->curCycle() + fpDiv64AssistInterval;
        ++stats.fpDiv64AssistIssued;
    }
    fpDividerNextIssue[port] = next;

    const Cycles configured_active =
        short_sqrt ? fpSqrt64ShortActiveCycles :
        scalar_sqrt ? fpSqrt64ActiveCycles :
        assist && fpDiv64AssistActiveCycles ?
            fpDiv64AssistActiveCycles + Cycles(long_result ? 2 : 0) :
        power_of_two && fpDiv64PowerOfTwoActiveCycles ? fpDiv64PowerOfTwoActiveCycles :
        divide64 ? fpDiv64ActiveCycles : divide32 ? fpDiv32ActiveCycles : Cycles(0);
    cpu->dividerStats.start(true);
    // Accounting for arithmetic activity does not release the divider or
    // publish its result.
    cpu->iew.instQueue.scheduleFpEnd(inst,
        cpu->clockEdge(configured_active ? configured_active : latency));
}

void
FUPool::reserveService(const BoundService &service, unsigned port, Cycles cycle)
{
    unitLanes[service.unit][port] = cycle + service.config->interval;
    ++(*stats.instructionGrants)[service.unit];
}

Cycles
FUPool::storeDataOpening(unsigned port, Cycles cycle) const
{
    const auto &data = services[unsigned(ExecutionService::StoreData)];
    const auto lane = unitLanes[data.unit][port];
    if (lane > cycle)
        return lane;
    if (unitBusy[port] ||
        (executionPorts && !executionPorts->get(port)->available(curTick())))
        return cycle + Cycles(1);
    return cycle;
}

void
FUPool::grantStoreData(CPU *cpu, const DynInstPtr &inst, unsigned address_port,
                       unsigned data_port, Cycles cycle)
{
    if (executionPorts)
        executionPorts->commit(IntExecutionFamily::None, 1u << data_port,
                               data_port, curTick());
    reserveService(services[unsigned(ExecutionService::StoreData)], data_port,
                   cycle);
    unitBusy[data_port] = true;
    pairedUnit[address_port] = data_port;
    ++stats.issuedByUnit[data_port];
    cpu->recordPortGrant(inst, executionPorts ? data_port : -1);
    cpu->recordExecutionStart(inst);
}

int
FUPool::grantService(CPU *cpu, const DynInstPtr &inst, Cycles cycle,
                     Cycles &latency, Tick &next_path, Cycles &retry)
{
    const auto &bound = serviceFor(inst);
    const auto &service = *bound.config;
    auto &lanes = unitLanes[bound.unit];
    const auto *timing = inst->staticInst->nativeServiceTiming;
    const uint16_t candidates = portMask(inst);
    const bool divide = usesFpDivider(service.service);
    // FST(S/L) shares one stack conversion path upstream of the two
    // store-data ports. Its independent address grant can still overlap.
    const bool x87_store = service.service == ExecutionService::StoreData &&
        inst->staticInst->isArchitecturalX87();
    if (x87_store && cycle < x87StoreNextIssue) {
        retry = x87StoreNextIssue;
        next_path = MaxTick;
        return ServiceBusy;
    }
    constexpr auto family = IntExecutionFamily::None;
    const auto now = curTick();
    next_path = MaxTick;
    int data_port = -1;
    uint16_t eligible = 0;
    bool open_lane = false;
    Cycles earliest(MaxTick);
    for (auto mask = candidates; mask; mask &= mask - 1) {
        const unsigned port = findLsbSet(mask);
        const auto lane = lanes[port];
        const bool busy = unitBusy[port] || cycle < lane ||
            !executionPorts->get(port)->available(now);
        const auto opening = divide ?
            std::max(lane, fpDividerNextIssue[port]) : lane;
        if (busy || cycle < opening) {
            // Use only already consumed service intervals. Other grants
            // can make this later. A busy port alone only blocks this edge.
            earliest = std::min(earliest, opening);
            next_path = now;
            continue;
        }
        open_lane = true;
        const Tick ready = forwarding ?
            forwarding->availableAt(inst, {.port = port}) : now;
        next_path = std::min(next_path, ready);
        if (ready <= now)
            eligible |= 1u << port;
    }
    if (!open_lane) {
        assert(candidates);
        retry = earliest;
        return ServiceBusy;
    }
    if (!eligible)
        return NoFreeFU;
    // Split stores have separate actions. A combined store still consumes
    // both address and data bandwidth at the same grant.
    if (service.service == ExecutionService::Store) {
        retry = Cycles(MaxTick);
        for (const auto port : storeDataPorts) {
            const auto opening = storeDataOpening(port, cycle);
            retry = std::min(retry, opening);
            if (opening == cycle && (eligible & ~(1u << port))) {
                data_port = port;
                eligible &= ~(1u << port);
                break;
            }
        }
        // A free data lane can overlap this store's only ready address
        // port. Only a closed data service blocks the entire ready heap.
        if (data_port < 0)
            return retry > cycle ? ServiceBusy : NoFreeFU;
    }
    // Check every resource before committing any part of the grant.
    const int target = inst->staticInst->targetPort();
    if (target >= 0) {
        eligible &= ~(1u << target);
        if (!eligible || target == data_port || !portAvailable(target, now)) {
            next_path = now;
            return NoFreeFU;
        }
        executionPorts->commit(IntExecutionFamily::Branch, 1u << target,
                               target, now);
        cpu->recordPortGrant(inst, target, true);
    }
    const auto port = executionPorts->choose(family, candidates, eligible);
    executionPorts->commit(family, candidates, port, now);
    unitBusy[port] = true;
    ++stats.issuedByUnit[port];
    ++(*stats.instructionGrants)[timing ? timing->unit : bound.unit];
    // An early locked address probe consumes address resources, but
    // only the ordered issue can execute the load. Keep the former in
    // issuedByUnit and the LSQ probe counters, outside the PMU issue.
    if (!inst->lockedAddressProbe || inst->isAtCommit()) {
        cpu->recordPortGrant(inst, port);
        cpu->recordExecutionStart(inst);
    }
    if (data_port >= 0)
        grantStoreData(cpu, inst, port, data_port, cycle);
    latency = getOpLatency(inst);
    const Cycles interval = timing && timing->interval ?
        Cycles(timing->interval) : service.interval;
    // Only a separately bound store-data action has this native rule.
    // Charge conversion of a folded physical input at its consuming
    // grant. The address, the producer and the LSQ reply are independent.
    if (timing && timing->foldedInputCycles &&
        cpu->usesFoldedInput(inst, mask(inst->numSrcRegs()))) {
        assert(service.service == ExecutionService::StoreData);
        latency += Cycles(timing->foldedInputCycles);
    }
    lanes[port] = cycle + interval;
    if (x87_store)
        x87StoreNextIssue = cycle + Cycles(1);
    if (divide)
        startFpDivider(cpu, inst, port,
                       service.service == ExecutionService::FpDivide64,
                       service.service == ExecutionService::FpDivide32,
                       latency, lanes[port]);
    return port;
}

int
FUPool::getUnit(CPU *cpu, const DynInstPtr &inst, Cycles cycle,
                Cycles &op_latency, Tick &next_path, Cycles &retry,
                bool store, bool branch)
{
    if (inst->staticInst->executionService() != ExecutionService::Generic)
        return grantService(cpu, inst, cycle, op_latency, next_path, retry);

    const auto capability = inst->opClass();
    //  If this pool doesn't have the specified capability,
    //  return this information to the caller
    if (!capabilityList[capability])
        return NoCapableFU;

    int data_idx = -1;
    auto &units = fuPerCapList[capability];
    int offset = 0;
    int fu_idx = units.probe(offset);
    const bool fp_divide = capability == FloatDivOp ||
        capability == SimdFloatDivOp || capability == X86FloatSqrt32Op ||
        capability == X86FloatSqrt64Op;
    // Port choice occurs at issue: check the forwarding path for each
    // candidate rather than pinning the instruction during IQ admission.
    next_path = MaxTick;
    while (true) {
        const bool compatible =
            (!branch || branchPorts.empty() ||
             std::find(branchPorts.begin(), branchPorts.end(), fu_idx) !=
                 branchPorts.end());
        const Tick ready = compatible && cpu->resultForwarding ?
            cpu->resultForwarding->availableAt(
                inst, {.port = executionPorts ? unsigned(fu_idx) : 12u}) :
            compatible ? curTick() : std::numeric_limits<Tick>::max();
        next_path = std::min(next_path, ready);
        data_idx = -1;
        if (store && !storeDataPorts.empty()) {
            for (auto index : storeDataPorts) {
                if (index != static_cast<unsigned>(fu_idx) &&
                    storeDataOpening(index, cycle) == cycle) {
                    data_idx = index;
                    break;
                }
            }
        }
        if (compatible && ready <= curTick() && !unitBusy[fu_idx] &&
            cycle >= nextIssue[fu_idx][capability] &&
            (!fp_divide || cycle >= fpDividerNextIssue[fu_idx]) &&
            (!store || storeDataPorts.empty() || data_idx >= 0) && (!executionPorts ||
            executionPorts->get(fu_idx)->available(curTick())))
            break;
        if (++offset == units.count())
            return NoFreeFU;
        fu_idx = units.probe(offset);
    }

    assert(fu_idx < numFU);
    units.commit(offset);
    unitBusy[fu_idx] = true;
    op_latency = getOpLatency(inst);
    nextIssue[fu_idx][capability] = cycle + issueIntervals[fu_idx][capability];
    if (fp_divide)
        startFpDivider(cpu, inst, fu_idx, capability == FloatDivOp,
                       capability == SimdFloatDivOp, op_latency,
                       nextIssue[fu_idx][capability]);
    if (executionPorts)
        executionPorts->commit(IntExecutionFamily::None, 1 << fu_idx,
                               fu_idx, curTick());
    ++stats.issuedByUnit[fu_idx];
    cpu->recordPortGrant(inst, executionPorts ? fu_idx : -1);
    cpu->recordExecutionStart(inst);
    if (data_idx >= 0)
        grantStoreData(cpu, inst, fu_idx, data_idx, cycle);

    return fu_idx;
}

void
FUPool::freeUnitNextCycle(int fu_idx)
{
    assert(unitBusy[fu_idx]);
    if (pairedUnit[fu_idx] >= 0) {
        unitsToBeFreed.push_back(pairedUnit[fu_idx]);
        pairedUnit[fu_idx] = -1;
    }
    unitsToBeFreed.push_back(fu_idx);
}

void
FUPool::processFreeUnits()
{
    while (!unitsToBeFreed.empty()) {
        int fu_idx = unitsToBeFreed.back();
        unitsToBeFreed.pop_back();

        assert(unitBusy[fu_idx]);

        unitBusy[fu_idx] = false;
    }
}

void
FUPool::dump()
{
    std::cout << "Function Unit Pool (" << name() << ")\n";
    std::cout << "======================================\n";
    std::cout << "Free List:\n";

    for (int i = 0; i < numFU; ++i) {
        if (unitBusy[i]) {
            continue;
        }

        std::cout << "  [" << i << "] : ";

        std::cout << funcUnits[i]->name << " ";

        std::cout << "\n";
    }

    std::cout << "======================================\n";
    std::cout << "Busy List:\n";
    for (int i = 0; i < numFU; ++i) {
        if (!unitBusy[i]) {
            continue;
        }

        std::cout << "  [" << i << "] : ";

        std::cout << funcUnits[i]->name << " ";

        std::cout << "\n";
    }
}

bool
FUPool::isDrained() const
{
    if (executionPorts && !executionPorts->backlog.empty())
        return false;
    for (auto unit : integerALUs)
        if (unit && !unit->empty())
            return false;
    for (auto resource : integerResources)
        if (resource && !resource->empty())
            return false;
    if (forwarding && !forwarding->empty())
        return false;
    bool is_drained = true;
    for (int i = 0; i < numFU; i++)
        is_drained = is_drained && !unitBusy[i];

    return is_drained;
}

} // namespace o3
} // namespace gem5
