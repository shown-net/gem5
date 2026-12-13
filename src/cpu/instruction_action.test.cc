// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/instruction_action.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5
{
namespace
{

InstructionActionTiming
diagonal()
{
    InstructionActionTiming timing{};
    timing.executionCycles = 3;
    timing.edgeInputs = {"implicit_rdx", "source"};
    timing.edgeOutputs = {"low_result", "partial_high"};
    timing.edgeLatencies = {4, 3};
    return timing;
}

const std::vector<FunctionalOperandRole> ProductRoles = {
    {"implicit_rdx", 1, 0}, {"source", 2, 0},
    {"low_result", 0, 1, 3}, {"partial_high", 0, 2, 3}
};

TEST(InstructionAction, BothInputsReachBothProductOutputs)
{
    auto timing = diagonal();
    EXPECT_THROW(BoundInstructionAction(timing, 2, 2, {}, ProductRoles),
                 GTestException);
    timing.edgeInputs.insert(timing.edgeInputs.end(), {"source", "implicit_rdx"});
    timing.edgeOutputs.insert(timing.edgeOutputs.end(), {"low_result", "partial_high"});
    timing.edgeLatencies.insert(timing.edgeLatencies.end(), {4, 3});
    BoundInstructionAction product(timing, 2, 2, {}, ProductRoles);
    ASSERT_EQ(product.edges.size(), 4);
    EXPECT_EQ(product.launchInputs, 3);
    EXPECT_EQ(product.edges[2].outputs, 1);
    EXPECT_EQ(product.edges[2].latency, 4);
    EXPECT_EQ(product.edges[3].latency, 3);
}

TEST(InstructionAction, SparseOutputsDoNotRequireCartesianProduct)
{
    auto roles = ProductRoles;
    roles[2].requiredInputs = 1;
    roles[3].requiredInputs = 2;
    auto timing = diagonal();
    EXPECT_NO_THROW(BoundInstructionAction(timing, 2, 2, {}, roles));
    timing.edgeInputs.push_back("source");
    timing.edgeOutputs.push_back("partial_high");
    timing.edgeLatencies.push_back(2);
    EXPECT_THROW(BoundInstructionAction(timing, 2, 2, {}, roles),
                 GTestException);
}

} // anonymous namespace
} // namespace gem5
