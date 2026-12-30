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
