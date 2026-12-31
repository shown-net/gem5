// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/port_binding.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

TEST(IssuePorts, ContentionAndFailedProbesDoNotReserve)
{
    IssuePorts ports;
    constexpr uint16_t mask = 1 | (1 << 6);
    EXPECT_EQ(ports.choose(mask, mask), 0u);
    EXPECT_EQ(ports.choose(mask, 1 << 6), 6u);
    EXPECT_EQ(ports.choose(mask, mask), 0u);
    ports.grant(mask, 0);
    EXPECT_EQ(ports.choose(mask, mask), 6u);
    EXPECT_EQ(ports.choose(mask, 1), 0u);
    ports.grant(mask, 6);
    EXPECT_EQ(ports.choose(mask, mask), 0u);
}

TEST(IssuePorts, SingleRouteDemandIsAPreferenceForOneSelection)
{
    IssuePorts ports;
    constexpr uint16_t wide = 0x23;
    ports.grant(wide, 0);
    PortDemand demand;
    demand.observe(2);
    ports.setDemand(demand);
    EXPECT_EQ(ports.choose(wide, wide), 5u);
    EXPECT_EQ(ports.choose(wide, 3), 0u);
    EXPECT_EQ(ports.choose(wide, 2), 1u);
    EXPECT_EQ(ports.choose(2, 2), 1u);
    demand.observe(1);
    demand.observe(1 << 5);
    ports.setDemand(demand);
    EXPECT_EQ(ports.choose(wide, wide), 1u);
    ports.setDemand({});
    EXPECT_EQ(ports.choose(wide, wide), 1u);
    ports.grant(wide, 1);
    EXPECT_EQ(ports.choose(wide, wide), 5u);
}

TEST(IssuePorts, NarrowRoutesHavePriorityButNeverBlock)
{
    PortDemand demand;
    constexpr uint16_t shift = 1 | (1 << 6);
    constexpr uint16_t scaled = shift | (1 << 11);
    constexpr uint16_t alu = scaled | 2 | (1 << 5);
    demand.observe(0);
    demand.observe(alu);
    EXPECT_EQ(demand.preferred(alu), alu);
    demand.observe(shift);
    EXPECT_EQ(demand.preferred(alu), alu & ~shift);
    EXPECT_EQ(demand.preferred(shift), shift);
    demand.observe(scaled);
    EXPECT_EQ(demand.preferred(alu), 2 | (1 << 5));
    EXPECT_EQ(demand.preferred(scaled), 1 << 11);
    demand.observe(2);
    EXPECT_EQ(demand.preferred(alu), 1 << 5);
    EXPECT_EQ(demand.preferred(shift | 2), shift);
    for (unsigned mask = 1; mask < 4096; ++mask) {
        const auto preferred = demand.preferred(mask);
        EXPECT_NE(preferred, 0);
        EXPECT_EQ(preferred & ~mask, 0);
    }
}

TEST(IssuePorts, OnlySingleRouteResidentsSteerBeforeReady)
{
    ResidentPorts ports;
    EXPECT_EQ(ports.arrive(0), 0);
    EXPECT_EQ(ports.arrive(3), 0);
    EXPECT_EQ(ports.snapshot().preferred(7), 7);
    auto ready = ports.snapshot();
    ready.observe(3);
    EXPECT_EQ(ready.preferred(7), 4);
    EXPECT_EQ(ports.arrive(2), 2);
    ports.arrive(2);
    ports.release(2);
    EXPECT_EQ(ports.snapshot().preferred(7), 5);
    ports.release(2);
    ports.release(0);
    EXPECT_EQ(ports.snapshot().preferred(7), 7);
}

TEST(IssuePorts, FusedGrantUsesIntersection)
{
    constexpr uint16_t branches = 1 | (1 << 6);
    EXPECT_EQ(IssuePorts::fusedPorts(3, branches), 1u);
    EXPECT_EQ(IssuePorts::fusedPorts(0xff, branches), branches);
}

TEST(IssuePorts, SelectionRespectsEveryEligibleSubset)
{
    IssuePorts ports;
    constexpr uint16_t mask = 0xfff;
    for (unsigned start = 0; start < 12; ++start) {
        ports.grant(mask, (start + 11) % 12);
        for (unsigned subset = 1; subset <= mask; ++subset) {
            auto expected = start;
            while (!(subset & (1u << expected)))
                expected = (expected + 1) % 12;
            ASSERT_EQ(ports.choose(mask, subset), expected);
        }
    }
}

} // anonymous namespace
} // namespace gem5::o3
