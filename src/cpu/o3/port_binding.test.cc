// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/port_binding.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

TEST(PortBacklog, PositionsShareOneOpeningView)
{
    PortBacklog ports(0);
    EXPECT_EQ(ports.reserve(0, 0), 0);
    EXPECT_EQ(ports.reserve(0, 1), 1);
    EXPECT_EQ(ports.reserve(0, 3), 1);
    EXPECT_EQ(ports.reserve(1, 3), 2);
    ports.release(1);
    ports.release(1);
    EXPECT_EQ(ports.reserve(1, 3), 2);
    EXPECT_EQ(ports.reserve(2, 3), 1);
    ports.release(2);
    ports.release(2);
    ports.release(1);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, OrdinaryReadyMembersDoNotContributeToWaiting)
{
    PortBacklog ports(0);
    ports.reserve(0, 1);
    ports.reserve(0, 2, true);
    EXPECT_EQ(ports.reserve(1, 3), 2);
    ports.release(2);
    ports.release(2, true);
    ports.reserve(1, 2, true);
    ports.setCandidate(2, false);
    ports.setCandidate(1, true);
    EXPECT_EQ(ports.reserve(1, 3), 2);
    EXPECT_EQ(ports.reserve(2, 3), 1);
    ports.release(1, true);
    ports.release(1);
    ports.release(2);
    ports.release(2);
    EXPECT_TRUE(ports.empty());
}

TEST(PortBacklog, LocalStreamRespectsMaskAndPressure)
{
    PortBacklog a(1), b(1);
    constexpr uint16_t fast = 1 << 11;
    constexpr uint16_t both = fast | 2;
    uint16_t seen = 0;
    for (int i = 0; i < 32; ++i) {
        const auto first = a.reserve(i, both);
        a.release(first);
        EXPECT_EQ(b.reserve(i, both), first);
        b.release(first);
        seen |= first;
    }
    EXPECT_EQ(seen, both);
    a.reserve(32, 2);
    a.reserve(32, 2);
    EXPECT_EQ(a.reserve(33, both), fast);
    a.release(fast);
    a.release(2);
    a.release(2);
    EXPECT_TRUE(a.empty());
}

} // anonymous namespace
} // namespace gem5::o3
