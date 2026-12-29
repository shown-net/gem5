// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/ordering.hh"
#include "cpu/o3/sml/pause_service.hh"

#include <gtest/gtest.h>

namespace gem5::o3
{

using Edge = PauseService::Edge;

TEST(PauseService, DeliveryAndRetirementDependOnSource)
{
    for (bool cached : {false, true}) {
        const auto first = orderingDemand(OrderingForm::Pause, cached, 0);
        const auto last = orderingDemand(OrderingForm::Pause, cached, 1);
        EXPECT_EQ(first.idqUnits + last.idqUnits, cached ? 4 : 7);
        EXPECT_EQ(first.allocationUnits + last.allocationUnits, cached ? 11 : 7);
        EXPECT_EQ(first.retirementUnits + last.retirementUnits, cached ? 11 : 7);
        EXPECT_EQ(first.schedulerActions + last.schedulerActions, 2);
    }
}

TEST(PauseService, ChargeOnlyActiveEdges)
{
    PauseService p;
    p.admit(8, 3);
    p.retired(7);
    EXPECT_EQ(p.tick(), Edge::Waiting);
    p.retired(8);
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(p.tick(), Edge::Active);
    EXPECT_EQ(p.tick(), Edge::Open);
    EXPECT_FALSE(p.busy());
}

TEST(PauseService, FirstHintOverlapsOnlyItsPrefix)
{
    PauseService p;
    p.admit(9, 5, 2);
    EXPECT_EQ(p.tick(), Edge::Active);
    EXPECT_EQ(p.tick(), Edge::Active);
    EXPECT_EQ(p.tick(), Edge::Waiting);
    p.retired(9);
    EXPECT_EQ(p.waitCycles(), 3);
    p.skip(3);
    EXPECT_EQ(p.tick(), Edge::Open);
    p.admit(10, 5, 2);
    EXPECT_EQ(p.waitCycles(), 5);
    p.clear();
    p.admit(13, 3, 8);
    EXPECT_EQ(p.tick(), Edge::Active);
    p.squash(12);
    EXPECT_EQ(p.tick(), Edge::Open);
}

TEST(PauseService, InterruptedWaitKeepsRemainingService)
{
    PauseService p;
    p.admit(12, 31);
    p.retired(12);
    p.skip(8);
    EXPECT_EQ(p.tick(), Edge::Active);
    EXPECT_EQ(p.waitCycles(), 22);
    p.skip(22);
    EXPECT_EQ(p.tick(), Edge::Open);
    EXPECT_FALSE(p.busy());
}

TEST(PauseService, AdjacentAndSeparated)
{
    PauseService p;
    p.admit(5, 1);
    p.retired(5);
    EXPECT_EQ(p.tick(), Edge::Active);
    EXPECT_EQ(p.tick(), Edge::Open);
    p.admit(7, 1);
    EXPECT_EQ(p.tick(), Edge::Active);
    p.retired(7);
    EXPECT_EQ(p.tick(), Edge::Open);
    p.interveningInstruction();
    p.admit(10, 1);
    EXPECT_EQ(p.tick(), Edge::Waiting);
}

TEST(PauseService, SquashAndReset)
{
    PauseService p;
    p.admit(9, 33);
    p.squash(8);
    p.retired(9);
    EXPECT_EQ(p.tick(), Edge::Open);
    p.admit(12, 33);
    p.squash(12);
    EXPECT_EQ(p.tick(), Edge::Waiting);
    p.retired(12);
    EXPECT_EQ(p.tick(), Edge::Active);
    p.clear();
    EXPECT_EQ(p.tick(), Edge::Open);
    p.admit(16, 0);
    p.retired(16);
    EXPECT_EQ(p.tick(), Edge::Open);
}

} // namespace gem5::o3
