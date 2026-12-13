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

TEST(L1DataService, LoadAndFillShareACoreCycleNotAnLsqReset)
{
    L1DataService service(64);
    service.setReturnWidths(0, 3);
    EXPECT_TRUE(service.hasReturnLimit());
    auto *access = service.dataAccess();
    // Probing availability or rejecting a send does not consume a slot.
    EXPECT_TRUE(access->widthAvailable(true, 8, 1, 100));
    EXPECT_TRUE(access->widthAvailable(true, 8, 1, 100));
    access->noteWidthAccess(true, 8, 1, 100);
    EXPECT_TRUE(service.tryReturn(100));
    // Neither an independent store nor the L1 array uses a shared slot.
    access->noteWidthAccess(false, 8, 1, 100);
    access->noteReadService(64, 100);
    EXPECT_TRUE(service.tryReturn(100));
    EXPECT_FALSE(service.tryReturn(100));
    EXPECT_FALSE(access->widthAvailable(true, 8, 2, 100));
    EXPECT_TRUE(access->widthAvailable(false, 32, 2, 100));
    EXPECT_TRUE(access->widthAvailable(true, 64, 2, 101));
    access->noteWidthAccess(true, 64, 2, 101);
    access->noteWidthAccess(true, 64, 2, 101);
    EXPECT_FALSE(access->widthAvailable(true, 8, 2, 101));
    EXPECT_TRUE(service.tryReturn(101));
    EXPECT_FALSE(service.tryReturn(101));
}

TEST(L1DataService, ReturnWidthAndSharedLimitRejectIndependently)
{
    L1DataService service(64);
    service.setReturnWidths(1, 2);
    auto *access = service.dataAccess();
    EXPECT_TRUE(service.tryReturn(7));
    EXPECT_FALSE(service.tryReturn(7));
    EXPECT_TRUE(access->widthAvailable(true, 4, 3, 7));
    access->noteWidthAccess(true, 4, 3, 7);
    EXPECT_FALSE(access->widthAvailable(true, 4, 3, 7));
    access->noteWidthAccess(true, 4, 4, 8);
    access->noteWidthAccess(true, 4, 4, 8);
    EXPECT_FALSE(service.tryReturn(8));
    EXPECT_TRUE(service.tryReturn(9));
    L1DataService separate(64);
    separate.setReturnWidths(3, 0);
    for (unsigned i = 0; i < 3; ++i) {
        separate.dataAccess()->noteWidthAccess(true, 4, 4, 7);
        EXPECT_TRUE(separate.tryReturn(7));
    }
    EXPECT_FALSE(separate.tryReturn(7));
    EXPECT_TRUE(separate.dataAccess()->widthAvailable(true, 4, 4, 7));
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

TEST(L1DataService, ReadBanksShareTotalWithWrites)
{
    L1DataService service(64);
    service.setCapacity(2);
    service.setReadBankCapacity(1);
    service.allocate(0, false, false);
    EXPECT_FALSE(service.canAllocateRead(128));
    EXPECT_TRUE(service.canAllocateRead(64));
    service.observeDemandRead(0);
    EXPECT_EQ(service.demandReadCount(), 1);
    EXPECT_TRUE(service.canAllocate(true));
    service.allocate(128, false, true);
    EXPECT_FALSE(service.canAllocateRead(64));
    service.release(128);
    EXPECT_FALSE(service.canAllocateRead(128));
    service.release(0);
    EXPECT_TRUE(service.canAllocateRead(128));
}

TEST(L1DataService, PrivateReadAdmissionByLineParity)
{
    L1DataService service(64);
    EXPECT_TRUE(service.privateReadAvailable(0, 0));
    service.reservePrivateRead(0, 0, Cycles(2));
    EXPECT_TRUE(service.privateReadAvailable(64, 0));
    EXPECT_FALSE(service.privateReadAvailable(128, 1));
    EXPECT_TRUE(service.privateReadAvailable(256, 2));
    service.reservePrivateRead(64, 2, Cycles(2));
    EXPECT_TRUE(service.privateReadAvailable(128, 2));
    EXPECT_FALSE(service.privateReadAvailable(192, 3));
}

TEST(L1DataService, DirtyReplacementsDelayOnlyNewTransfers)
{
    L1DataService service(32);
    service.setCapacity(2);
    service.allocate(0, true, false);
    service.allocate(64, true, false);
    service.markReady(0);
    service.markReady(64);
    using Result = L1DataService::InstallResult;
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::InProgress);
    service.reserveWriteback(10, Cycles(3));
    service.reserveWriteback(11, Cycles(3));
    EXPECT_EQ(service.advanceInstall(0, 11, 64), Result::Complete);
    service.release(0);
    EXPECT_EQ(service.advanceInstall(64, 17, 64), Result::Blocked);
    EXPECT_FALSE(service.writebackAvailable(17));
    EXPECT_TRUE(service.writebackAvailable(18));
    EXPECT_EQ(service.advanceInstall(64, 18, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(64, 19, 64), Result::Complete);
    service.release(64);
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
