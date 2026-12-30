// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/slicc_interface/command_order.hh"

#include <gtest/gtest.h>

namespace gem5::ruby
{
namespace
{

using Order = CommandOrder;

TEST(CommandOrder, SimultaneousOffersUseLaneOrderAndOneSharedSlot)
{
    Order q(4);
    for (auto i : {3, 1, 2})
        ASSERT_TRUE(q.offer(i, Order::Read, 12));
    ASSERT_FALSE(q.offer(1, Order::Read, 12));
    EXPECT_EQ(q.next(), 12);
    std::vector<unsigned> sequence;
    auto send = [&](unsigned port, Order::Kind, Tick) {
        sequence.push_back(port);
        return true;
    };
    ASSERT_TRUE(q.arbitrate(12, 13, 15, send));
    ASSERT_TRUE(q.offer(0, Order::Write, 12));
    EXPECT_FALSE(q.arbitrate(12, 13, 15, send));
    EXPECT_EQ(q.next(), 15);
    for (Tick i : {15, 18, 21})
        ASSERT_TRUE(q.arbitrate(i, i + 1, i + 3, send));
    EXPECT_EQ(sequence, (std::vector<unsigned>{1, 2, 3, 0}));
    EXPECT_EQ(q.next(), MaxTick);
    EXPECT_EQ(q.outstanding(Order::Read), 3u);
    EXPECT_EQ(q.outstanding(Order::Write), 1u);
    EXPECT_FALSE(q.empty());
    for (unsigned i = 0; i < 3; ++i)
        q.complete(Order::Read);
    q.complete(Order::Write);
    EXPECT_TRUE(q.empty());
}

TEST(CommandOrder, RetryKeepsAgeAheadOfYoungerReadyLane)
{
    Order q(3);
    q.offer(2, Order::Read, 1);
    q.offer(0, Order::Write, 2);
    std::vector<unsigned> attempted;
    auto send = [&](unsigned lane, Order::Kind, Tick) {
        attempted.push_back(lane);
        return attempted.size() != 1;
    };
    EXPECT_TRUE(q.arbitrate(3, 4, 4, send));
    q.offer(1, Order::Write, 4);
    q.offer(2, Order::Read, 5);
    EXPECT_TRUE(q.arbitrate(5, 6, 6, send));
    EXPECT_EQ(attempted, (std::vector<unsigned>{2, 0, 2}));
    EXPECT_EQ(q.queued(), 1u);
}

TEST(CommandOrder, RefusalParksOnlyTheRefusedLane)
{
    Order q(3);
    q.offer(0, Order::Read, 10);
    q.offer(1, Order::Read, 10);
    q.offer(2, Order::Write, 10);
    unsigned attempts = 0;
    auto send = [&](unsigned lane, Order::Kind, Tick wait) {
        ++attempts;
        if (lane == 0 && attempts != 1) {
            EXPECT_EQ(wait, 15);
        }
        return attempts != 1;
    };
    ASSERT_TRUE(q.arbitrate(10, 11, 11, send));
    EXPECT_EQ(attempts, 2u);
    EXPECT_EQ(q.outstanding(Order::Read), 1u);
    EXPECT_EQ(q.next(), 11);
    ASSERT_TRUE(q.arbitrate(11, 12, 12, send));
    EXPECT_EQ(q.queued(), 1u);
    EXPECT_EQ(q.next(), MaxTick);
    q.complete(Order::Write);
    EXPECT_EQ(q.next(), MaxTick);
    q.offer(0, Order::Read, 13);
    EXPECT_EQ(q.next(), 13);
    ASSERT_TRUE(q.arbitrate(25, 26, 26, send));
    EXPECT_EQ(attempts, 4u);
    q.complete(Order::Read);
    q.complete(Order::Read);
    EXPECT_TRUE(q.empty());
}

TEST(CommandOrder, WaitForRealRetryAndRespectClockCrossing)
{
    Order q(2);
    q.offer(0, Order::Read, 8);
    EXPECT_FALSE(q.arbitrate(8, 12, 12,
        [](auto...) { return false; }));
    EXPECT_EQ(q.next(), MaxTick);
    q.offer(1, Order::Write, 8);
    EXPECT_EQ(q.next(), 12);
    q.offer(0, Order::Read, 16);
    EXPECT_TRUE(q.arbitrate(12, 16, 16, [](unsigned lane, auto...) {
        EXPECT_EQ(lane, 1);
        return true;
    }));
    EXPECT_EQ(q.next(), 16);
}

} // anonymous namespace
} // namespace gem5::ruby
