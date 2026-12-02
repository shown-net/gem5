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
constexpr unsigned namedDividerBase = Num_OpClasses;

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

inline int
FUPool::FUIdxQueue::getFU()
{
    int retval = funcUnitsIdx[idx++];

    if (idx == size)
        idx = 0;

    return retval;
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
      ADD_STAT(fpDividerCrossClassBlocked, statistics::units::Count::get(),
               "FP divide grants blocked by the shared divider after their own op-class interval"),
      ADD_STAT(fpDividerClassSwitches, statistics::units::Count::get(),
               "Admitted shared FP divider operations changing the previous op class"),
      ADD_STAT(fpDiv64PowerOfTwoIssued, statistics::units::Count::get(),
               "Admitted normal SSE double divides using the power-of-two timing candidate"),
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
FUPool::bindIntegerResources(ExecutionPorts *ports, ResultForwarding *results,
                              IntExecutionResource *alu, IntExecutionResource *shift,
                              IntExecutionResource *slow, IntExecutionResource *bm,
                              IntExecutionResource *branch,
                              IntegerDivider *divider,
                              const std::vector<IntegerALU *> &alus)
{
    integerDivider = divider;
    fatal_if(ports && (!results || (!alu && alus.empty())),
             "Integer execution requires ports, ALUs and result forwarding");
    fatal_if(alu && !alus.empty(), "ALU family and individual ALUs duplicate resources");
    fatal_if(executionPorts && executionPorts != ports,
             "One FU coordinator cannot belong to different cores");
    executionPorts = ports;
    fatal_if(ports && (numFU != 12 || !services[firstNamedService].config),
             "Shared execution ports require a complete instruction service table");
    if (ports) {
        for (const auto &service : services) {
            if (!service.config)
                continue;
            for (unsigned port = 0; port < 12; ++port) {
                fatal_if((service.config->ports & (1u << port)) && !ports->get(port),
                         "Execution service refers to disconnected p%u", port);
            }
        }
    }
    forwarding = results;
    integerResources = {nullptr, alu, shift, slow, bm, branch};
    individualALUs = !alus.empty();
    integerALUs.fill(nullptr);
    for (auto unit : alus) {
        auto port = unit->connection();
        fatal_if(!ports || ports->get(port->number) != port || integerALUs[port->number],
                 "ALU must connect to one unique shared execution port");
        integerALUs[port->number] = unit;
    }
}

bool
FUPool::usesIntegerResources(const DynInstPtr &inst) const
{
    if (inst->staticInst->actionTiming && !inst->fusedFollower() &&
        !inst->fusedLeader()) return false;
    if (inst->repFunctional()) return false;
    if (inst->staticInst->intDivide().bytes && integerDivider)
        return true;
    if (inst->staticInst->intExecutionFamily() == IntExecutionFamily::Divider)
        return false;
    // x86's branch lowering may have no integer-family tag. A macro-fused
    // follower is still the functional branch half of its producer's grant;
    // sending it through the generic FU path would consume a second port.
    if (executionPorts && inst->fusedFollower())
        return integerResources.at(unsigned(IntExecutionFamily::Branch));
    const auto family = inst->staticInst->intExecutionFamily();
    return executionPorts && family != IntExecutionFamily::None &&
        (integerResources.at(unsigned(family)) ||
         (family == IntExecutionFamily::ALU && individualALUs));
}

uint16_t
FUPool::portMask(const DynInstPtr &inst) const
{
    if (!executionPorts || !inst->issueSlots())
        return 0;
    if (inst->staticInst->actionTiming && !inst->fusedLeader() &&
        !inst->fusedFollower()) {
        const auto &timing = *inst->staticInst->actionTiming;
        uint16_t result = timing.ports;
        for (const auto &grant : timing.grants) result |= grant.ports;
        return result;
    }
    if (usesIntegerResources(inst)) {
        const auto mask = serviceFor(inst).config->ports;
        const auto &branch = services[unsigned(ExecutionService::Branch)];
        return inst->fusedLeader() ? mask & branch.config->ports : mask;
    }
    if (!needsUnit(inst))
        return 0;
    const auto service = inst->staticInst->executionService();
    if (service == ExecutionService::Generic)
        return capablePorts[inst->opClass()];
    const auto ports = serviceFor(inst).config->ports;
    const auto *override = inst->staticInst->nativeServiceTiming;
    panic_if(override && !(ports & override->ports),
             "Instruction %s has no port in its service",
             inst->staticInst->getName());
    return override ? ports & override->ports : ports;
}

Tick
FUPool::stageInputsReadyAt(CPU *cpu, const DynInstPtr &inst, unsigned port,
                           const InstructionQueue &queue,
                           const BoundInstructionAction::Computation *step) const
{
    const auto &timing = *inst->staticInst->actionTiming;
    Tick launch = curTick();
    const auto announced = [](const ResultForwarding::Source &source) {
        const auto *live = std::get_if<ResultForwarding::LiveIntegerSource>(
            &source);
        return live && !live->producer->isSquashed() &&
            live->producer->getFault() == NoFault &&
            live->producer->scheduledResultAt(live->destination) != MaxTick;
    };
    uint64_t pending = step ? step->inputs : timing.launchInputs;
    for (; pending; pending &= pending - 1) {
        const unsigned i = findLsbSet(pending);
        const unsigned read_cycle = step ? step->readAt : timing.read(i);
        const bool forecast = read_cycle && !inst->actionNeedsActualInputs;
        const auto &parts = inst->sourceSegments(i);
        bool ready = inst->readySrcIdx(i);
        Tick predicted = 0;
        if (parts.empty()) {
            const auto reg = inst->renamedSrcIdx(i);
            ready = ready || reg->isAlwaysReady();
            if (!ready) {
                if (!forecast)
                    return MaxTick;
                const auto &bindings = inst->sourceResults();
                if (i >= bindings.size() || !announced(bindings[i])) {
                    predicted = queue.predictedLoadAt(reg);
                    if (predicted == MaxTick)
                        return MaxTick;
                }
            }
        } else {
            ready = true;
            for (const auto &part : parts) {
                if (!part.ready && !part.reg->isAlwaysReady()) {
                    ready = false;
                    if (!forecast || !announced(part.forwarding))
                        return MaxTick;
                }
            }
        }
        if (!forwarding && !ready)
            return MaxTick;
        const Tick available = predicted ? predicted : forwarding ?
            forwarding->availableAt(inst, port, nullptr,
                std::numeric_limits<RegIndex>::max(),
                uint64_t(1) << i, forecast, step) : 0;
        if (available == MaxTick)
            return MaxTick;
        const Tick delay = Tick(read_cycle) * cpu->clockPeriod();
        launch = std::max(launch, available > delay ? available - delay : 0);
    }
    return launch;
}

Tick
FUPool::actionReadyAt(CPU *cpu, const DynInstPtr &inst, unsigned port,
                     const InstructionQueue &queue, unsigned grant) const
{
    const auto &timing = *inst->staticInst->actionTiming;
    if (timing.named.empty()) {
        if (!timing.lastRead)
            return forwarding ? forwarding->availableAt(inst, port, nullptr,
                std::numeric_limits<RegIndex>::max(), timing.launchInputs) : 0;
        return stageInputsReadyAt(cpu, inst, port, queue, nullptr);
    }
    Tick ready = 0;
    for (const auto &step : timing.named) {
        if (step.grant != grant)
            continue;
        ready = std::max(ready, stageInputsReadyAt(cpu, inst, port, queue, &step));
        if (ready == MaxTick)
            break;
    }
    return ready;
}

int
FUPool::grantAction(CPU *cpu, const DynInstPtr &inst,
                    const InstructionQueue &queue, unsigned grant)
{
    const auto &timing = *inst->staticInst->actionTiming;
    const auto &resource = timing.grants.empty() ?
        InstructionActionTiming::Grant{timing.ports, timing.unit,
                                      timing.shared, timing.interval} :
        timing.grants.at(grant);
    fatal_if(!executionPorts, "Instruction actions require shared execution ports");
    auto &lanes = actionUnits.at(resource.unit);
    const Cycles cycle = cpu->curCycle();
    uint16_t eligible = 0;
    for (unsigned port = 0; port < 12; ++port) {
        if (!(resource.ports & (1u << port)) || unitBusy[port] ||
            cycle < lanes[resource.shared ? 0 : port].next)
            continue;
        if (actionReadyAt(cpu, inst, port, queue, grant) > curTick())
            continue;
        eligible |= 1u << port;
    }
    constexpr auto family = IntExecutionFamily::None;
    const int port = executionPorts->probe(family, resource.ports, curTick(), eligible);
    if (port < 0)
        return NoFreeFU;
    executionPorts->commit(family, resource.ports, port, curTick());
    lanes[resource.shared ? 0 : port] = {inst->seqNum, cycle + Cycles(resource.interval)};
    ++stats.issuedByUnit[port];
    ++(*stats.instructionGrants)[resource.unit];
    cpu->recordExecutionAction(inst, port);
    return port;
}

void
FUPool::cancelAction(const DynInstPtr &inst)
{
    if (const auto *timing = inst->staticInst->actionTiming.get()) {
        for (auto &lane : actionUnits.at(timing->unit))
            if (lane.owner == inst->seqNum)
                lane.owner = 0;
        for (const auto &grant : timing->grants)
            for (auto &lane : actionUnits.at(grant.unit))
                if (lane.owner == inst->seqNum)
                    lane.owner = 0;
    }
    if (inst->fpDividerAdmitted) {
        for (unsigned p = 0; p < fpDividerOwner.size(); ++p) {
            if (fpDividerOwner[p] != inst->seqNum)
                continue;
            // The action is cancelled, but its prior admission consumed
            // the service interval and remains the preceding divider class.
            fpDividerOwner[p] = 0;
        }
    }
}

bool
FUPool::issueInteger(CPU *cpu, const DynInstPtr &inst,
                     InstructionQueue *queue, unsigned iq_index,
                     OperandRead read, RegIndex predicted_source)
{
    if (inst->staticInst->intDivide().bytes && integerDivider)
        return integerDivider->issue(cpu, forwarding, this, inst,
                                     queue, iq_index);
    const auto family = inst->staticInst->intExecutionFamily();
    if (inst->fusedFollower()) {
        const Tick ready = forwarding->availableAt(inst, 12);
        if (ready > curTick()) {
            if (ready != std::numeric_limits<Tick>::max()) forwarding->defer(inst, ready);
            return false;
        }
        forwarding->clearWait(inst);
        integerResources.at(unsigned(IntExecutionFamily::Branch))->admit(
            cpu, forwarding, inst, 12, queue, Cycles(0));
        return true;
    }
    const uint16_t candidates = portMask(inst);
    const auto grant_family = inst->fusedLeader() ? IntExecutionFamily::Branch : family;
    const auto resourceAt = [this, family](unsigned port) -> IntExecutionResource * {
        return family == IntExecutionFamily::ALU && individualALUs
            ? integerALUs[port] : integerResources.at(unsigned(family));
    };
    auto &service = services[unsigned(inst->staticInst->executionService())];
    const Cycles cycle = cpu->curCycle();
    const Tick now = curTick();
    const Tick read_edge = read == OperandRead::Fixed ? cpu->clockEdge(Cycles(1)) : now;
    const auto start = executionPorts->rotationStart(grant_family, candidates);
    unsigned remaining =
        ((unsigned(candidates) >> start) |
         (unsigned(candidates) << (12 - start))) & 0xfff;
    Tick next_path = MaxTick;
    Tick common_ready = 0;
    bool common_sources = false;
    while (remaining) {
        const auto distance = findLsbSet(remaining);
        remaining &= remaining - 1;
        const unsigned offset = start + distance;
        const unsigned port = offset < 12 ? offset : offset - 12;
        auto resource = resourceAt(port);
        if (!resource)
            continue;
        if (!common_sources)
            common_ready = forwarding->availableAt(inst, port,
                &common_sources, predicted_source, UINT64_MAX, read == OperandRead::Fixed);
        if (common_ready > read_edge) {
            next_path = std::min(next_path, common_ready);
            if (common_sources)
                break;
            continue;
        }
        auto *shared_port = executionPorts->get(port);
        if (unitBusy[port] || !shared_port || cycle < service.lanes[port].next ||
            !resource->accepts(family, port, now))
            continue;
        if (!shared_port->available(now))
            continue;
        forwarding->clearWait(inst);
        executionPorts->commit(grant_family, candidates, port, now);
        service.lanes[port] = {inst->seqNum, cycle + service.config->interval};
        resource->admit(cpu, forwarding, inst, port, queue, getOpLatency(inst), read);
        ++(*stats.instructionGrants)[service.stat];
        cpu->recordExecutionAction(inst, port);
        return true;
    }
    if (read == OperandRead::Ready && next_path != MaxTick)
        forwarding->defer(inst, next_path);
    return false;
}

void
FUPool::recordServiceGrant(ExecutionService service)
{
    ++(*stats.instructionGrants)[services[unsigned(service)].stat];
}

void
FUPool::takeOverFrom()
{
    std::fill(fpDividerLastClass.begin(), fpDividerLastClass.end(), No_OpClass);
    std::fill(fpDividerOwner.begin(), fpDividerOwner.end(), 0);
    std::fill(fpDividerNextIssue.begin(), fpDividerNextIssue.end(), Cycles(0));
    for (auto &lanes : actionUnits)
        lanes = {};
    for (auto &service : services)
        service.lanes = {};
    if (forwarding)
        forwarding->reset();
}

FUPool::FUPool(const Params &p)
    : SimObject(p), fpDividerSwitchCycles(p.fpDividerSwitchCycles),
      fpDiv64ActiveCycles(p.fpDiv64ActiveCycles),
      fpDiv32ActiveCycles(p.fpDiv32ActiveCycles),
      fpDiv64PowerOfTwoLatency(p.fpDiv64PowerOfTwoLatency),
      fpDiv64PowerOfTwoActiveCycles(p.fpDiv64PowerOfTwoActiveCycles),
      fpDiv64AssistLatency(p.fpDiv64AssistLatency),
      fpDiv64AssistInterval(p.fpDiv64AssistInterval),
      fpDiv64AssistActiveCycles(p.fpDiv64AssistActiveCycles),
      storeDataPorts(p.storeDataPorts), branchPorts(p.branchPorts),
      actionUnits(p.instructionUnits.size()), stats(this, instructionUnitNames(p))
{
    numFU = 0;

    funcUnits.clear();

    maxOpLatencies.fill(Cycles(0));
    pipelined.fill(true);

    const auto names = instructionUnitNames(p);
    for (const auto *service : p.instructionServices) {
        auto &bound = services[unsigned(service->service)];
        fatal_if(bound.config, "Duplicate execution service %s", service->name());
        bound.config = service;
        const auto name = executionServiceNames[unsigned(service->service)];
        bound.stat = std::find(names.begin(), names.end(), name) - names.begin();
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
    fpDividerOwner.resize(numFU);
    fpDividerLastClass.resize(numFU, No_OpClass);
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
    const auto service = inst->staticInst->executionService();
    return service == ExecutionService::Generic ? inst->opClass() != No_OpClass :
        service != ExecutionService::Functional;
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
        if (!timing->publishAt.empty())
            return Cycles(timing->publish(0));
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
FUPool::fpDividerReady(const DynInstPtr &inst, Cycles cycle)
{
    const auto service = inst->staticInst->executionService();
    const auto capability = inst->opClass();
    const bool named = service != ExecutionService::Generic;
    if (named ? !usesFpDivider(service) :
        capability != FloatDivOp && capability != SimdFloatDivOp &&
        capability != X86FloatSqrt32Op && capability != X86FloatSqrt64Op)
        return true;
    if (!named && !capabilityList[capability])
        return true;
    const auto divider = named ? namedDividerBase + unsigned(service) : capability;
    const uint16_t ports = named ? portMask(inst) : 0;
    bool shared_blocked = false;
    for (int unit = 0; unit < numFU; ++unit) {
        const bool connected = named ? ports & (1u << unit) :
            funcUnits[unit]->provides(capability);
        const Cycles next = named ? services[unsigned(service)].lanes[unit].next :
            nextIssue[unit][capability];
        if (!connected || unitBusy[unit] || cycle < next ||
            (executionPorts && !executionPorts->get(unit)->available(curTick())))
            continue;
        if (cycle >= fpDividerReadyAt(unit, divider))
            return true;
        shared_blocked = true;
    }
    // One class-head admission probe replaces identical probes of all younger
    // operations. This remains an attempt count, not blocked cycles.
    if (shared_blocked) ++stats.fpDividerCrossClassBlocked;
    return false;
}

bool
FUPool::normalPowerOfTwoDivide64(const DynInstPtr &inst) const
{
    const auto *si = inst->staticInst.get();
    const unsigned kind = si->sseArithmeticKind();
    if ((kind != 1 || si->numSrcRegs() != 3) &&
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
    if (!normal_lane(inst->getRegOperand(si, 0),
                     inst->getRegOperand(si, 2)))
        return false;
    return kind == 1 || normal_lane(inst->getRegOperand(si, 1),
                                   inst->getRegOperand(si, 3));
}

void
FUPool::startFpDivider(CPU *cpu, const DynInstPtr &inst, int port,
                       unsigned service, bool divide64, bool divide32,
                       Cycles &latency, Cycles next)
{
    const bool power_of_two = divide64 && fpDiv64PowerOfTwoLatency &&
        normalPowerOfTwoDivide64(inst);
    if (power_of_two) {
        latency = fpDiv64PowerOfTwoLatency;
        ++stats.fpDiv64PowerOfTwoIssued;
    }
    const bool assist = divide64 && fpDiv64AssistLatency &&
        inst->staticInst->maskedSSEDivideAssist64(inst.get());
    if (assist) {
        latency = fpDiv64AssistLatency;
        next = cpu->curCycle() + fpDiv64AssistInterval;
        ++stats.fpDiv64AssistIssued;
    }
    if (fpDividerLastClass[port] != No_OpClass &&
        fpDividerLastClass[port] != service)
        ++stats.fpDividerClassSwitches;
    fpDividerLastClass[port] = service;
    fpDividerOwner[port] = inst->seqNum;
    fpDividerNextIssue[port] = next;
    inst->fpDividerAdmitted = true;

    const Cycles configured_active =
        assist && fpDiv64AssistActiveCycles ? fpDiv64AssistActiveCycles :
        power_of_two && fpDiv64PowerOfTwoActiveCycles ? fpDiv64PowerOfTwoActiveCycles :
        divide64 ? fpDiv64ActiveCycles : divide32 ? fpDiv32ActiveCycles : Cycles(0);
    cpu->dividerStats.start(true);
    // Accounting for arithmetic activity does not release the divider or
    // publish its result.
    inst->executionActionEvent = new EventFunctionWrapper([cpu, inst] {
        inst->executionActionEvent = nullptr;
        cpu->dividerStats.finish(true);
    }, name() + ".dividerArithmeticComplete", true);
    cpu->schedule(inst->executionActionEvent,
                  cpu->clockEdge(configured_active ? configured_active : latency));
}

int
FUPool::grantService(CPU *cpu, const DynInstPtr &inst, Cycles cycle,
                     Cycles &latency)
{
    const auto &service = *serviceFor(inst).config;
    auto &bound = services[unsigned(service.service)];
    const auto *timing = inst->staticInst->nativeServiceTiming;
    const uint16_t candidates = portMask(inst);
    const bool divide = usesFpDivider(service.service);
    const unsigned divider = namedDividerBase + unsigned(service.service);
    constexpr auto family = IntExecutionFamily::None;
    const auto now = curTick();
    Tick earliest = MaxTick;
    int data_port = -1;
    uint16_t eligible = 0;
    for (unsigned port = 0; port < 12; ++port) {
        if (!(candidates & (1u << port)) || unitBusy[port] ||
            cycle < bound.lanes[port].next ||
            !executionPorts->get(port)->available(now))
            continue;
        if (divide && cycle < fpDividerReadyAt(port, divider)) {
            ++stats.fpDividerCrossClassBlocked;
            continue;
        }
        const Tick ready = forwarding ? forwarding->availableAt(inst, port) : now;
        earliest = std::min(earliest, ready);
        if (ready <= now)
            eligible |= 1u << port;
    }
    // Split stores have separate actions. A combined store still consumes
    // both address and data bandwidth at the same grant.
    if (service.service == ExecutionService::Store) {
        for (const auto port : storeDataPorts) {
            if (!unitBusy[port] && executionPorts->get(port)->available(now) &&
                (eligible & ~(1u << port))) {
                data_port = port;
                eligible &= ~(1u << port);
                break;
            }
        }
        if (data_port < 0)
            eligible = 0;
    }
    const int port = executionPorts->probe(family, candidates, now, eligible);
    if (port < 0) {
        if (forwarding && earliest > now && earliest != MaxTick)
            forwarding->defer(inst, earliest);
        return NoFreeFU;
    }
    if (forwarding)
        forwarding->clearWait(inst);
    executionPorts->commit(family, candidates, port, now);
    unitBusy[port] = true;
    ++stats.issuedByUnit[port];
    ++(*stats.instructionGrants)[timing ? timing->unit : bound.stat];
    cpu->recordExecutionAction(inst, port);
    if (data_port >= 0) {
        executionPorts->commit(family, 1u << data_port, data_port, now);
        unitBusy[data_port] = true;
        pairedUnit[port] = data_port;
        ++stats.issuedByUnit[data_port];
        ++(*stats.instructionGrants)[services[unsigned(ExecutionService::StoreData)].stat];
        cpu->recordExecutionAction(inst, data_port);
    }
    latency = getOpLatency(inst);
    const Cycles interval = timing && timing->interval ?
        Cycles(timing->interval) : service.interval;
    bound.lanes[port] = {inst->seqNum, cycle + interval};
    if (divide)
        startFpDivider(cpu, inst, port, divider,
                       service.service == ExecutionService::FpDivide64,
                       service.service == ExecutionService::FpDivide32,
                       latency, bound.lanes[port].next);
    return port;
}

int
FUPool::getUnit(CPU *cpu, const DynInstPtr &inst, Cycles cycle, Cycles &op_latency,
                bool store, bool branch)
{
    if (inst->staticInst->executionService() != ExecutionService::Generic)
        return grantService(cpu, inst, cycle, op_latency);

    const auto capability = inst->opClass();
    //  If this pool doesn't have the specified capability,
    //  return this information to the caller
    if (!capabilityList[capability])
        return NoCapableFU;

    int data_idx = -1;
    int fu_idx = fuPerCapList[capability].getFU();
    int start_idx = fu_idx;
    const bool fp_divide = capability == FloatDivOp ||
        capability == SimdFloatDivOp || capability == X86FloatSqrt32Op ||
        capability == X86FloatSqrt64Op;
    const auto dividerAvailable = [&](int unit) {
        if (!fp_divide || cycle >= fpDividerReadyAt(unit, capability)) return true;
        ++stats.fpDividerCrossClassBlocked;
        return false;
    };
    // Port choice occurs at issue: check the forwarding path for each
    // candidate rather than pinning the instruction during IQ admission.
    Tick earliest_path = std::numeric_limits<Tick>::max();
    while (true) {
        const bool compatible =
            (!branch || branchPorts.empty() ||
             std::find(branchPorts.begin(), branchPorts.end(), fu_idx) !=
                 branchPorts.end());
        const Tick ready = compatible && cpu->resultForwarding ?
            cpu->resultForwarding->availableAt(inst, executionPorts ? fu_idx : 12) :
            compatible ? curTick() : std::numeric_limits<Tick>::max();
        earliest_path = std::min(earliest_path, ready);
        data_idx = -1;
        if (store && !storeDataPorts.empty()) {
            for (auto index : storeDataPorts) {
                if (index != static_cast<unsigned>(fu_idx) && !unitBusy[index] &&
                    (!executionPorts ||
                     executionPorts->get(index)->available(curTick()))) {
                    data_idx = index;
                    break;
                }
            }
        }
        if (compatible && ready <= curTick() && !unitBusy[fu_idx] &&
            cycle >= nextIssue[fu_idx][capability] && dividerAvailable(fu_idx) &&
            (!store || storeDataPorts.empty() || data_idx >= 0) && (!executionPorts ||
            executionPorts->get(fu_idx)->available(curTick())))
            break;
        fu_idx = fuPerCapList[capability].getFU();
        if (fu_idx == start_idx) {
            if (cpu->resultForwarding && earliest_path > curTick() &&
                earliest_path != std::numeric_limits<Tick>::max())
                cpu->resultForwarding->defer(inst, earliest_path);
            return NoFreeFU;
        }
    }

    if (cpu->resultForwarding)
        cpu->resultForwarding->clearWait(inst);

    assert(fu_idx < numFU);

    unitBusy[fu_idx] = true;
    op_latency = getOpLatency(inst);
    nextIssue[fu_idx][capability] = cycle + issueIntervals[fu_idx][capability];
    if (fp_divide)
        startFpDivider(cpu, inst, fu_idx, capability, capability == FloatDivOp,
                       capability == SimdFloatDivOp, op_latency,
                       nextIssue[fu_idx][capability]);
    if (executionPorts)
        executionPorts->commit(IntExecutionFamily::None, 1 << fu_idx,
                               fu_idx, curTick());
    ++stats.issuedByUnit[fu_idx];
    if (data_idx >= 0) {
        unitBusy[data_idx] = true;
        if (executionPorts)
            executionPorts->commit(IntExecutionFamily::None, 1 << data_idx,
                                   data_idx, curTick());
        ++stats.issuedByUnit[data_idx];
        pairedUnit[fu_idx] = data_idx;
    }

    cpu->recordExecutionAction(inst, executionPorts ? fu_idx : -1);
    if (data_idx >= 0)
        cpu->recordExecutionAction(inst, executionPorts ? data_idx : -1);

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
