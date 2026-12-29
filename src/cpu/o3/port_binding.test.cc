// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/port_binding.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

TEST(PortBacklog, IsolatedAndAdjacentBranchesUseSeparatePriority)
{
    PortBacklog ports(4, 4);
    constexpr uint16_t both = (1u << 6) | 1;
    EXPECT_EQ(ports.reserve(1, both, false, 4).mask, 1u << 6);
    EXPECT_EQ(ports.reserve(1, both).mask, 1u);
    EXPECT_EQ(ports.reserve(1, both, false, 4).mask, 1u);
    EXPECT_EQ(ports.reserve(5, both, false, 4).mask, 1u << 6);
    EXPECT_EQ(ports.reserve(9, both, false, 4).mask, 1u);
    EXPECT_EQ(ports.reserve(13, both, false, 4).mask, 1u << 6);
    EXPECT_EQ(ports.reserve(21, both, false, 4).mask, 1u << 6);
    EXPECT_EQ(ports.reserve(21, both).mask, 1u << 6);
}

TEST(PortBacklog, PositionsShareOneOpeningView)
{
    PortBacklog ports(0, 0);
    EXPECT_EQ(ports.reserve(0, 0).mask, 0);
    auto fixed = ports.reserve(0, 1);
    auto flexible = ports.reserve(0, 3);
    EXPECT_EQ(fixed.mask, 1);
    EXPECT_TRUE(fixed.exclusive);
    EXPECT_EQ(flexible.mask, 1);
    EXPECT_FALSE(flexible.exclusive);
    auto first = ports.reserve(1, 3);
    EXPECT_EQ(first.mask, 2);
    ports.release(fixed);
    ports.release(flexible);
    auto second = ports.reserve(1, 3);
    EXPECT_EQ(second.mask, 2);
    auto next = ports.reserve(2, 3);
    EXPECT_EQ(next.mask, 1);
    ports.release(first);
    ports.release(second);
    ports.release(next);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, OrdinaryReadyMembersDoNotContributeToWaiting)
{
    PortBacklog ports(0, 0);
    auto waiting = ports.reserve(0, 3);
    auto ready = ports.reserve(0, 3, true);
    ASSERT_EQ(waiting.mask, 1);
    ASSERT_EQ(ready.mask, 2);
    auto first = ports.reserve(1, 3);
    EXPECT_EQ(first.mask, 2);
    ports.release(first);
    ports.setCandidate(ready.mask, false);
    ports.setCandidate(waiting.mask, true);
    auto same = ports.reserve(1, 3);
    EXPECT_EQ(same.mask, 2);
    auto next = ports.reserve(2, 3);
    EXPECT_EQ(next.mask, 1);
    ports.release(waiting, true);
    ports.release(ready);
    ports.release(same);
    ports.release(next);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, ReadySingleLaneClaimsRetainPressure)
{
    PortBacklog ports(1, 4);
    auto first = ports.reserve(0, 1, true);
    auto second = ports.reserve(0, 1, true);
    auto flexible = ports.reserve(1, 3);
    EXPECT_EQ(flexible.mask, 2);
    ports.release(flexible);
    ports.release(first, true);
    ports.release(second, true);
    EXPECT_EQ(first.mask, 0);
    EXPECT_FALSE(first.exclusive);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, ExclusiveClaimsConstrainOnlyOverlappingMasks)
{
    PortBacklog ports(0, 4);
    auto fixed = ports.reserve(0, 2);
    auto first = ports.reserve(1, 3);
    EXPECT_EQ(first.mask, 1);
    ports.release(first);
    auto second = ports.reserve(1, 3);
    EXPECT_EQ(second.mask, 1);
    ports.release(second);
    ports.release(fixed);
    auto next = ports.reserve(2, 3);
    EXPECT_EQ(next.mask, 2);
    ports.release(next);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, RotationRespectsMaskAndPressure)
{
    PortBacklog a(1, 1), b(1, 1);
    constexpr uint16_t fast = 1 << 11;
    constexpr uint16_t both = fast | 2;
    uint16_t seen = 0;
    for (int i = 0; i < 32; ++i) {
        auto first = a.reserve(i, both);
        auto second = b.reserve(i, both);
        EXPECT_EQ(second.mask, first.mask);
        seen |= first.mask;
        a.release(first);
        b.release(second);
    }
    EXPECT_EQ(seen, both);
    auto left = a.reserve(32, 2);
    auto right = a.reserve(32, 2);
    auto third = a.reserve(33, both);
    EXPECT_EQ(third.mask, fast);
    a.release(third);
    a.release(left);
    a.release(right);
    EXPECT_TRUE(a.empty());
}

TEST(PortBacklog, UniformIndependentRoutesKeepTheirPhase)
{
    PortBacklog ports(1, 1);
    for (int i = 0; i != 6; ++i) {
        auto primary = ports.reserve(0, 0x23);
        EXPECT_EQ(primary.mask, (i % 3 == 0 ? 1 : i % 3 == 1 ? 2 : 32));
        ports.release(primary);
        auto other = ports.reserve(0, 3);
        ports.release(other);
    }
    EXPECT_TRUE(ports.empty());
}

} // anonymous namespace
} // namespace gem5::o3
