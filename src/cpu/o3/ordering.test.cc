// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/ordering.hh"
#include "cpu/o3/timestamp_service.hh"

#include <gtest/gtest.h>

namespace gem5::o3
{

TEST(Ordering, SourcesAndWidths)
{
    const auto check = [](OrderingForm form, unsigned count, bool cached,
                          unsigned delivered, unsigned slots) {
        unsigned front = 0, alloc = 0, retire = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto d = orderingDemand(form, cached, i);
            EXPECT_LE(d.frontendUnits, 4u);
            EXPECT_EQ(d.frontendUnits, d.idqUnits);
            EXPECT_EQ(d.allocationUnits, d.robUnits);
            EXPECT_EQ(d.retirementUops, d.retirementUnits);
            EXPECT_LE(d.allocationUnits, 5u);
            front += d.frontendUnits;
            alloc += d.allocationUnits;
            retire += d.retirementUnits;
        }
        EXPECT_EQ(front, delivered);
        EXPECT_EQ(alloc, slots);
        EXPECT_EQ(retire, slots);
    };
    check(OrderingForm::LoadFence, 2, false, 5, 5);
    check(OrderingForm::LoadFence, 2, true, 4, 9);
    check(OrderingForm::FullFence, 2, false, 3, 3);
    check(OrderingForm::FullFence, 2, true, 4, 7);
    check(OrderingForm::StoreFence, 2, true, 2, 2);
    check(OrderingForm::Timestamp, 6, false, 23, 25);
    check(OrderingForm::Timestamp, 6, true, 4, 27);
    check(OrderingForm::TimestampRead, 5, false, 18, 20);
    check(OrderingForm::TimestampRead, 5, true, 4, 22);
    EXPECT_EQ(orderingRetirement(OrderingForm::TimestampRead).msUnits, 17u);
    EXPECT_EQ(orderingRetirement(OrderingForm::Timestamp).msUnits, 22u);
}

TEST(Ordering, PortGrantsBeforeDeadline)
{
    TimestampService work(15);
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
    TimestampService work(12);
    for (unsigned i = 0; i < 12; ++i) {
        EXPECT_FALSE(work.ready(10, 10));
        work.grant();
    }
    EXPECT_TRUE(work.ready(10, 10));
    EXPECT_FALSE(work.needsPort());
}

} // namespace gem5::o3
