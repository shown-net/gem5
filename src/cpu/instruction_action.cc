// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/instruction_action.hh"

#include <algorithm>
#include <iterator>

#include "base/logging.hh"

namespace gem5
{

unsigned
BoundInstructionAction::resultLatency(unsigned source, unsigned dest) const
{
    const uint64_t input = uint64_t(1) << source;
    if (!edges.empty()) {
        const uint64_t output = uint64_t(1) << dest;
        for (const auto &edge : edges) {
            if ((edge.inputs & input) && (edge.outputs & output))
                return std::max(executionCycles, edge.latency);
        }
        return 0;
    }
    if (!named.empty()) {
        const uint64_t output = uint64_t(1) << dest;
        for (const auto &op : named) {
            if (op.outputs & output)
                return (op.inputs & input) ? op.publishAt : 0;
        }
        return 0;
    }
    return (launchInputs & input) ? publishAt : 0;
}

BoundInstructionAction::BoundInstructionAction(
    const InstructionActionTiming &timing, unsigned sources,
    unsigned destinations, const std::vector<FunctionalComputation> &functions,
    const std::vector<FunctionalOperandRole> &roles)
    : ports(timing.ports), unit(timing.unit), shared(timing.shared),
      interval(timing.interval), executionCycles(timing.executionCycles),
      foldedInputCycles(timing.foldedInputCycles),
      foldedIssueCycles(timing.foldedIssueCycles),
      publishAt(timing.publishAt)
{
    fatal_if(sources > 64, "Too many timed instruction inputs");
    const uint64_t all_sources = sources == 64 ? ~uint64_t(0) :
        (uint64_t(1) << sources) - 1;
    if (!timing.edgeInputs.empty()) {
        fatal_if(destinations > 64 || !sources || !destinations ||
                 !executionCycles ||
                 timing.edgeInputs.size() != timing.edgeOutputs.size() ||
                 timing.edgeInputs.size() != timing.edgeLatencies.size(),
                 "Invalid operand edge timing");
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
            for (const auto &edge : edges) {
                fatal_if((edge.inputs & input->inputs) &&
                         (edge.outputs & output->outputs),
                         "Duplicate operand edge %s -> %s",
                         timing.edgeInputs[i], timing.edgeOutputs[i]);
            }
            edges.push_back({input->inputs, output->outputs, timing.edgeLatencies[i]});
        }
        fatal_if(covered != all_sources,
                 "Operand edges do not cover every functional input");
        fatal_if(covered_outputs != all_outputs,
                 "Operand edges do not cover every functional output");
        for (const auto &role : roles) {
            if (!role.requiredInputs)
                continue;
            for (uint64_t mask = role.outputs; mask; mask &= mask - 1) {
                const uint64_t output = mask & -mask;
                uint64_t missing = role.requiredInputs;
                for (const auto &edge : edges) {
                    if (edge.outputs & output)
                        missing &= ~edge.inputs;
                }
                fatal_if(missing, "Operand edges miss inputs for %s", role.name);
            }
        }
        launchInputs = all_sources;
        return;
    }
    if (!timing.computations.empty()) {
        fatal_if(destinations > 64 ||
                 timing.computations.size() != functions.size() ||
                 timing.computationPublishAt.size() != timing.computations.size(),
                 "Invalid named computation timing");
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
            fatal_if(operation >= 64 || (operations & (uint64_t(1) << operation)),
                     "Duplicate instruction computation %s", timing.computations[i]);
            fatal_if((found->inputs & ~all_sources) ||
                     (destinations < 64 && (found->outputs >> destinations)) ||
                     (outputs & found->outputs) || !timing.computationPublishAt[i],
                     "Invalid inputs, outputs or timing for computation %s",
                     timing.computations[i]);
            operations |= uint64_t(1) << operation;
            outputs |= found->outputs;
            launchInputs |= found->inputs;
            named.push_back({operation, found->inputs, found->outputs,
                             timing.computationPublishAt[i],
                             found->effects});
        }
        const uint64_t all_outputs = destinations == 64 ? ~uint64_t(0) :
            (uint64_t(1) << destinations) - 1;
        fatal_if(outputs != all_outputs,
                 "Named computations do not cover every instruction output");
        return;
    }
    launchInputs = all_sources;
}

} // namespace gem5
