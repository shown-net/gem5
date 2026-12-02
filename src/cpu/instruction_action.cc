// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/instruction_action.hh"

#include <algorithm>
#include <map>
#include <utility>

#include "base/logging.hh"

namespace gem5
{

BoundInstructionAction::BoundInstructionAction(
    const InstructionActionTiming &timing, unsigned sources,
    unsigned destinations, const std::vector<FunctionalComputation> &functions,
    const std::vector<FunctionalOperandRole> &roles)
    : ports(timing.ports), unit(timing.unit), shared(timing.shared),
      interval(timing.interval), executionCycles(timing.executionCycles),
      readAt(timing.readAt), publishAt(timing.publishAt), grants(timing.grants),
      firstPublish(publishAt.empty() ? 0 :
          *std::min_element(publishAt.begin(), publishAt.end())),
      lastRead(readAt.empty() ? 0 :
          *std::max_element(readAt.begin(), readAt.end()))
{
    if (!timing.edgeInputs.empty()) {
        fatal_if(sources > 64 || destinations > 64 || !sources || !destinations ||
                 !executionCycles ||
                 timing.edgeInputs.size() != timing.edgeOutputs.size() ||
                 timing.edgeInputs.size() != timing.edgeLatencies.size(),
                 "Invalid operand edge timing");
        const uint64_t all_sources = sources == 64 ? ~uint64_t(0) :
            (uint64_t(1) << sources) - 1;
        const uint64_t all_outputs = destinations == 64 ? ~uint64_t(0) :
            (uint64_t(1) << destinations) - 1;
        uint64_t covered = 0;
        uint64_t covered_outputs = 0;
        for (unsigned i = 0; i < timing.edgeInputs.size(); ++i) {
            const auto input = std::find_if(roles.begin(), roles.end(),
                [&](const auto &role) { return role.name == timing.edgeInputs[i]; });
            const auto output = std::find_if(roles.begin(), roles.end(),
                [&](const auto &role) { return role.name == timing.edgeOutputs[i]; });
            fatal_if(input == roles.end() || output == roles.end() ||
                     !input->inputs || (input->inputs & ~all_sources) ||
                     !output->outputs || (output->outputs & ~all_outputs) ||
                     !timing.edgeLatencies[i],
                     "Invalid input or output role for operand edge %s -> %s",
                     timing.edgeInputs[i], timing.edgeOutputs[i]);
            covered |= input->inputs;
            covered_outputs |= output->outputs;
            edges.push_back({input->inputs, output->outputs, timing.edgeLatencies[i]});
        }
        fatal_if(covered != all_sources,
                 "Operand edges do not cover every functional input");
        fatal_if(covered_outputs != all_outputs,
                 "Operand edges do not cover every functional output");
        launchInputs = all_sources;
        return;
    }
    if (!timing.computations.empty()) {
        fatal_if(sources > 64 || destinations > 64 ||
                 timing.computations.size() != functions.size() ||
                 timing.computationReadAt.size() != timing.computations.size() ||
                 timing.computationPublishAt.size() != timing.computations.size() ||
                 (!timing.computationGrant.empty() &&
                  timing.computationGrant.size() != timing.computations.size()) ||
                 grants.size() > 64,
                 "Invalid named computation timing");
        if (grants.empty())
            grants.push_back({ports, unit, shared, interval});
        uint64_t used_grants = 0;
        uint64_t outputs = 0;
        uint64_t operations = 0;
        for (unsigned i = 0; i < timing.computations.size(); ++i) {
            auto found = std::find_if(functions.begin(), functions.end(),
                [&](const auto &f) { return f.name == timing.computations[i]; });
            fatal_if(found == functions.end(),
                     "Unknown instruction computation %s", timing.computations[i]);
            // Memory requests retain their existing LSQ and fault path.
            constexpr uint32_t supported_effects =
                FunctionalComputation::ReadMxcsr | FunctionalComputation::ReadCr4 |
                FunctionalComputation::CommitMxcsrOr | FunctionalComputation::MayFault;
            fatal_if(found->effects & ~supported_effects,
                     "Named computation %s has unsupported effects",
                     timing.computations[i]);
            const unsigned operation = std::distance(functions.begin(), found);
            const unsigned grant = timing.computationGrant.empty() ?
                0 : timing.computationGrant[i];
            fatal_if(grant >= grants.size(), "Invalid computation grant %u", grant);
            used_grants |= uint64_t(1) << grant;
            fatal_if(operation >= 64 || (operations & (uint64_t(1) << operation)),
                     "Duplicate instruction computation %s", timing.computations[i]);
            fatal_if((sources < 64 && (found->inputs >> sources)) ||
                     (destinations < 64 && (found->outputs >> destinations)) ||
                     (outputs & found->outputs) ||
                     timing.computationPublishAt[i] <= timing.computationReadAt[i],
                     "Invalid inputs, outputs or stages for computation %s",
                     timing.computations[i]);
            lastRead = std::max(lastRead, timing.computationReadAt[i]);
            operations |= uint64_t(1) << operation;
            outputs |= found->outputs;
            named.push_back({operation, grant, found->inputs, found->outputs,
                             timing.computationReadAt[i],
                             timing.computationPublishAt[i],
                             found->effects});
        }
        fatal_if(used_grants != (grants.size() == 64 ? ~uint64_t(0) :
                  (uint64_t(1) << grants.size()) - 1),
                 "Every grant must contain a named computation");
        const uint64_t all_outputs = destinations == 64 ? ~uint64_t(0) :
            (uint64_t(1) << destinations) - 1;
        fatal_if(outputs != all_outputs,
                 "Named computations do not cover every instruction output");
        return;
    }
    std::map<unsigned, Stage> by_cycle;
    const auto add_stage = [&by_cycle](unsigned cycle) -> Stage & {
        return by_cycle.try_emplace(cycle, Stage{cycle, 0, {}}).first->second;
    };
    add_stage(0);
    for (unsigned i = 0; i < sources; ++i) {
        launchInputs |= uint64_t(1) << i;
        add_stage(read(i)).inputs |= uint64_t(1) << i;
    }
    // An operation can have no register destination but still needs its
    // execution and completion at the configured time.
    for (unsigned cycle : publishAt)
        add_stage(cycle);
    for (unsigned i = 0; i < destinations; ++i)
        add_stage(publish(i)).outputs.push_back(i);
    stages.reserve(by_cycle.size());
    for (auto &entry : by_cycle)
        stages.push_back(std::move(entry.second));
}

} // namespace gem5
