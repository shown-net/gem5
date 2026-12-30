// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/ordering.hh"
#include "cpu/o3/internal_alu_work.hh"

#include <gtest/gtest.h>

namespace gem5::o3
{

TEST(InternalAluWork, DescendingControlWaitsForGrant)
{
    InternalAluWork work(6, 3);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(1u << 6, work.descendingPorts());
        EXPECT_EQ(1u << 6, work.descendingPorts());
        work.grant();
        for (int j = 0; j < 2; ++j) {
            EXPECT_EQ(0, work.descendingPorts() & (1u << 6));
            EXPECT_TRUE(work.descendingPorts() & 1);
            work.grant();
        }
    }
    EXPECT_FALSE(work.needsPort());
}

TEST(Ordering, SourcesAndWidths)
{
    const auto check = [](OrderingForm form, unsigned members,
                          unsigned uncached, unsigned cached, unsigned slots) {
        unsigned miss = 0, hit = 0, total = 0;
        for (unsigned i = 0; i < members; ++i) {
            const auto work = orderingWork(form, i);
            const auto demand = orderingDemand(work);
            EXPECT_LE(work.uncached, 4u);
            EXPECT_LE(work.cached, 4u);
            EXPECT_EQ(demand.allocationUnits, demand.robUnits);
            EXPECT_EQ(demand.allocationUnits, demand.retirementUnits);
            EXPECT_EQ(demand.retirementUops, demand.retirementUnits);
            EXPECT_LE(demand.allocationUnits, 5u);
            miss += work.uncached;
            hit += work.cached;
            total += demand.retirementUnits;
        }
        EXPECT_EQ(miss, uncached);
        EXPECT_EQ(hit, cached);
        EXPECT_EQ(total, slots);
    };
    check(OrderingForm::Pause, 2, 7, 4, 7);
    check(OrderingForm::LoadFence, 2, 5, 4, 5);
    check(OrderingForm::FullFence, 2, 3, 4, 3);
    check(OrderingForm::StoreFence, 2, 2, 2, 2);
    check(OrderingForm::LockedArithmetic, 5, 8, 4, 12);
    check(OrderingForm::Exchange, 5, 8, 4, 12);
    check(OrderingForm::LockedAdd, 6, 9, 4, 13);
    check(OrderingForm::LockedCompareExchange, 7, 10, 4, 14);
    check(OrderingForm::Timestamp, 6, 23, 4, 25);
    check(OrderingForm::TimestampRead, 5, 18, 4, 20);
    check(OrderingForm::Flush, 2, 4, 4, 4);
    EXPECT_TRUE(orderingRetirement(OrderingForm::LoadFence).msFlow);
    EXPECT_FALSE(lockedSequence(OrderingForm::Flush));
    EXPECT_EQ(orderingRetirement(OrderingForm::TimestampRead).msUnits, 17u);
    EXPECT_EQ(orderingRetirement(OrderingForm::Timestamp).msUnits, 22u);
}

TEST(Ordering, PortGrantsBeforeDeadline)
{
    InternalAluWork work(15);
    for (unsigned i = 0; i < 15; ++i) {
        EXPECT_TRUE(work.needsPort());
        work.grant();
        EXPECT_FALSE(work.ready(9, 10));
    }
    EXPECT_FALSE(work.needsPort());
    EXPECT_TRUE(work.ready(10, 10));
}

TEST(Ordering, DeadlineBeforePortGrants)
{
    InternalAluWork work(12);
    for (unsigned i = 0; i < 12; ++i) {
        EXPECT_FALSE(work.ready(10, 10));
        work.grant();
    }
    EXPECT_TRUE(work.ready(10, 10));
    EXPECT_FALSE(work.needsPort());
}

} // namespace gem5::o3
