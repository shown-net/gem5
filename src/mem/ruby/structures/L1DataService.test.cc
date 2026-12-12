// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "mem/ruby/structures/L1DataService.hh"

#include <gtest/gtest.h>

namespace gem5::ruby
{

TEST(OwnershipBandwidth, BurstRecoveryAndIndependentHolders)
{
    OwnershipBandwidth a, b;
    EXPECT_EQ(uint64_t(a.reserve(10, Cycles(7), 3)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(10, Cycles(7), 3)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(11, Cycles(7), 3)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(12, Cycles(7), 3)), 5u);
    EXPECT_EQ(uint64_t(b.reserve(12, Cycles(7), 3)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(50, Cycles(7), 3)), 0u);
}

TEST(OwnershipBandwidth, OrderedAcrossTypes)
{
    OwnershipBandwidth a;
    EXPECT_EQ(uint64_t(a.reserve(0, Cycles(30), 1)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(1, Cycles(30), 1)), 29u);
    EXPECT_EQ(uint64_t(a.reserve(2, Cycles(20), 8)), 28u);
    EXPECT_EQ(uint64_t(a.reserve(3, Cycles(0), 1)), 0u);
    EXPECT_EQ(uint64_t(a.reserve(4, Cycles(30), 1)), 76u);
}

TEST(L1DataService, UpgradeConsumesCapacityWithoutAReadParticipant)
{
    L1DataService service(64);
    service.setCapacity(2);
    service.setWriteCapacity(1);
    service.reserveUpgrade();
    EXPECT_FALSE(service.canAllocate(true));
    EXPECT_TRUE(service.canAllocate(false));
    EXPECT_FALSE(service.contains(0));
    EXPECT_EQ(service.demandReadCount(), 0);
    EXPECT_EQ(service.readyCount(), 0);
    service.allocate(0, true, false);
    EXPECT_FALSE(service.canAllocate(false));
    EXPECT_EQ(service.size(), 2);
    service.releaseUpgrade();
    EXPECT_TRUE(service.canAllocate(true));
    EXPECT_EQ(service.demandReadCount(), 1);
    service.release(0);
    EXPECT_EQ(service.size(), 0);
}

TEST(L1DataService, PrepareBypassDoesNotConsumeAnInstallBeat)
{
    L1DataService service(32);
    service.setCapacity(2);
    service.allocate(0, false, true);
    service.allocate(64, true, false);
    service.release(0);
    service.markReady(64);
    using Result = L1DataService::InstallResult;
    EXPECT_EQ(service.advanceInstall(64, 12, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(64, 13, 64), Result::Complete);
    EXPECT_EQ(service.readyCount(), 1);
    service.release(64);
    EXPECT_EQ(service.readyCount(), 0);
    EXPECT_TRUE(service.canAllocate(true));
}

} // namespace gem5::ruby
