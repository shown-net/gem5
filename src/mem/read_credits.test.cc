// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "mem/read_credits.hh"

#include <gtest/gtest.h>

namespace gem5::memory
{
namespace
{

TEST(ReadCredits, QueueRemovalIsNotCasOrDelivery)
{
    ReadCredits<int> q(1);
    q.admit(2);
    q.admit(3);
    ASSERT_TRUE(q.reserve(5, 11));
    q.plan(15);
    EXPECT_EQ(q.next(), 15);
    EXPECT_EQ(q.issue(14), 0u);
    EXPECT_EQ(q.pending(), 2u);
    EXPECT_EQ(q.rpqTicks(14), 23u);
    EXPECT_EQ(q.issue(15), 1u);
    EXPECT_EQ(q.pending(), 1u);
    EXPECT_EQ(q.next(), MaxTick);
    EXPECT_FALSE(q.reserve(16, 22));
    bool released;
    EXPECT_FALSE(q.sendResponse(17, 11, [] { return false; }, released));
    EXPECT_FALSE(released);
    EXPECT_TRUE(q.owns(11));
    EXPECT_FALSE(q.reserve(18, 22));
    // A write acknowledgment cannot release a read's return slot.
    EXPECT_TRUE(q.sendResponse(19, 33, [] { return true; }, released));
    EXPECT_FALSE(released);
    EXPECT_TRUE(q.sendResponse(23, 11, [] { return true; }, released));
    EXPECT_TRUE(released);
    EXPECT_EQ(q.returnTicks(23), 18u);
    EXPECT_EQ(q.rpqTicks(23), 33u);
    EXPECT_TRUE(q.reserve(23, 22));
    q.plan(23);
    EXPECT_EQ(q.issue(23), 1u);
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_EQ(q.reserved(), 1u);
}

TEST(ReadCredits, SplitRequestCanFinishWithOneSlot)
{
    ReadCredits<int> q(1);
    q.admit(1);
    q.admit(1);
    q.admit(2);
    ASSERT_TRUE(q.reserve(4, 9));
    q.plan(8);
    EXPECT_FALSE(q.reserve(5, 10));
    ASSERT_TRUE(q.reserve(6, 9));
    q.plan(9);
    EXPECT_EQ(q.planned(), 2u);
    EXPECT_EQ(q.reserved(), 1u);
    EXPECT_EQ(q.issue(10), 2u);
    EXPECT_EQ(q.rpqTicks(10), 23u);
    bool released;
    ASSERT_TRUE(q.sendResponse(15, 9, [] { return true; }, released));
    ASSERT_TRUE(released);
    ASSERT_TRUE(q.reserve(15, 10));
    q.plan(17);
    EXPECT_EQ(q.issue(17), 1u);
    EXPECT_EQ(q.issue(17), 0u);
    EXPECT_TRUE(q.sendResponse(19, 10, [] { return true; }, released));
    EXPECT_EQ(q.returnTicks(20), 15u);
    EXPECT_EQ(q.reserved(), 0u);
}

TEST(ReadCredits, EndpointsCutThroughBothOccupancies)
{
    ReadCredits<int> q(2);
    q.admit(1);
    ASSERT_TRUE(q.reserve(1, 10));
    q.plan(11);
    q.admit(4);
    ASSERT_TRUE(q.reserve(7, 20));
    q.plan(13);
    const auto r0 = q.rpqTicks(8);
    const auto d0 = q.returnTicks(8);
    EXPECT_EQ(q.issue(11), 1u);
    EXPECT_EQ(q.issue(13), 1u);
    bool released;
    EXPECT_TRUE(q.sendResponse(17, 20, [] { return true; }, released));
    EXPECT_TRUE(q.owns(10));
    EXPECT_EQ(q.rpqTicks(19) - r0, (11 - 8) + (13 - 8));
    EXPECT_EQ(q.returnTicks(19) - d0, (17 - 8) + (19 - 8));
}

} // anonymous namespace
} // namespace gem5::memory
