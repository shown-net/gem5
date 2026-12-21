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

using Release = L1DataService::Release;

TEST(L1DataService, PrivateReturnReusesCreditWhileJoinsArePending)
{
    L1DataService service(64);
    service.setCapacity(1);
    service.setReadBankCapacity(1);
    service.allocate(0, true, false);
    EXPECT_FALSE(service.canAllocateRead(128));
    service.startReturn(0);
    EXPECT_TRUE(service.pending(0));
    EXPECT_TRUE(service.returning(0));
    EXPECT_EQ(service.demandReadCount(), 0);
    EXPECT_EQ(service.occupiedCredits(), 0);
    EXPECT_FALSE(service.canAllocateRead(128));
    EXPECT_TRUE(service.canAllocateRead(64));
    service.markReady(0);
    EXPECT_TRUE(service.canAllocateRead(128));
    service.allocate(128, true, false);
    EXPECT_EQ(service.size(), 2);
    EXPECT_EQ(service.occupiedCredits(), 1);
    service.markReady(0);
    EXPECT_FALSE(service.returning(0));
    EXPECT_EQ(service.advanceInstall(0, 11, 64),
              L1DataService::InstallResult::Complete);
    EXPECT_TRUE(service.release(0, Release::Installed));
    EXPECT_EQ(service.demandReadCount(), 1);
    EXPECT_FALSE(service.canAllocateRead(0));
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    EXPECT_TRUE(service.canAllocateRead(0));
}

TEST(L1DataService, CancelDuringReturnReleasesOnlyTheTransferBank)
{
    L1DataService service(64);
    service.setCapacity(1);
    service.setReadBankCapacity(1);
    service.allocate(0, true, false);
    service.startReturn(0);
    service.allocate(64, true, false);
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_EQ(service.demandReadCount(), 1);
    EXPECT_FALSE(service.readBankFull(0));
    EXPECT_TRUE(service.readBankFull(1));
    EXPECT_FALSE(service.canAllocateRead(128));
    EXPECT_TRUE(service.release(64, Release::Cancelled));
    EXPECT_TRUE(service.canAllocateRead(128));
}

TEST(L1DataService, LatePrefetchFollowerDoesNotReopenCredit)
{
    L1DataService service(64);
    service.allocate(0, false, false);
    service.markSoftwarePrefetch(0);
    EXPECT_TRUE(service.needsDemandRead(0));
    service.startReturn(0);
    EXPECT_TRUE(service.fromSoftwarePrefetch(0));
    EXPECT_FALSE(service.needsDemandRead(0));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_EQ(service.occupiedCredits(), 0);
    EXPECT_EQ(service.demandReadCount(), 0);
    service.allocate(0, false, false);
    service.observeDemandRead(0);
    EXPECT_EQ(service.demandReadCount(), 1);
    service.startReturn(0);
    EXPECT_EQ(service.demandReadCount(), 0);
    EXPECT_TRUE(service.release(0, Release::Cancelled));
}

TEST(L1DataService, ConcurrentHalvesShareCapacityUntilData)
{
    L1DataService service(64);
    service.setCapacity(8);
    service.setReadBankCapacity(2, 1);
    service.allocate(128, true, false);
    service.allocate(0, true, false);
    EXPECT_FALSE(service.canAllocateRead(256));
    EXPECT_TRUE(service.canAllocateRead(64));
    service.reservePrivateRead(0, 0, Cycles(2));
    EXPECT_FALSE(service.privateReadAvailable(256, 1));
    service.reservePrivateRead(256, 2, Cycles(2));
    EXPECT_TRUE(service.privateReadAvailable(512, 3));
    service.startReturn(128);
    EXPECT_FALSE(service.canAllocateRead(256));
    service.markReady(128);
    EXPECT_TRUE(service.canAllocateRead(256));
    service.reservePrivateRead(512, 3, Cycles(2));
    service.reservePrivateRead(768, 5, Cycles(2));
    EXPECT_FALSE(service.privateReadAvailable(1024, 6));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    EXPECT_FALSE(service.readBankFull(0));
}

TEST(L1DataService, ReturningSiblingOnlySharesTransfer)
{
    L1DataService service(64);
    service.setReadBankCapacity(2, 1);
    service.allocate(128, true, false);
    service.startReturn(128);
    service.reservePrivateRead(0, 0, Cycles(2));
    service.reservePrivateRead(256, 2, Cycles(2));
    EXPECT_FALSE(service.privateReadAvailable(512, 3));
    EXPECT_TRUE(service.privateReadAvailable(512, 4));

    EXPECT_TRUE(service.release(128, Release::Cancelled));
    service.allocate(128, true, false);
    service.reservePrivateRead(512, 4, Cycles(2));
    service.reservePrivateRead(768, 6, Cycles(2));
    EXPECT_TRUE(service.privateReadAvailable(1024, 7));
    service.startReturn(128);
    service.markReady(128);
    service.markReady(128);
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    EXPECT_FALSE(service.readBankFull(0));
}

TEST(L1DataService, ReturningSiblingStillOccupiesReturnPath)
{
    L1DataService service(64);
    service.setReadBankCapacity(2, 1);
    service.allocate(128, true, false);
    service.startReturn(128);
    // The shared beat already has a sibling in flight. With burst=1,
    // no new turnaround is due, so the other bank can still start now.
    service.reservePrivateRead(0, 0, Cycles(2), 1);
    EXPECT_TRUE(service.privateReadAvailable(64, 0));
    service.markReady(128);
    service.reservePrivateRead(256, 2, Cycles(2), 1);
    EXPECT_FALSE(service.privateReadAvailable(64, 2));
    EXPECT_TRUE(service.privateReadAvailable(64, 3));
    EXPECT_TRUE(service.release(128, Release::Cancelled));
}

TEST(L1DataService, RepeatedDeliveryOwnsOneReadyCredit)
{
    L1DataService service(64);
    service.setCapacity(1);
    service.setReadBankCapacity(1);
    using Result = L1DataService::InstallResult;
    // Permission-only traffic has no matching fill.
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::Complete);
    EXPECT_FALSE(service.release(0, Release::Installed));
    service.allocate(0, true, false);
    EXPECT_TRUE(service.pending(0));
    service.markReady(0);
    service.markReady(0);
    EXPECT_FALSE(service.pending(0));
    EXPECT_TRUE(service.ready(0));
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::Complete);
    service.markReady(0);
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::Complete);
    EXPECT_EQ(service.readyCount(), 1);
    EXPECT_TRUE(service.release(0, Release::Installed));
    EXPECT_FALSE(service.release(0, Release::Cancelled));
    EXPECT_EQ(service.readyCount(), 0);
    EXPECT_EQ(service.demandReadCount(), 0);
    EXPECT_TRUE(service.canAllocateRead(0));
}

TEST(L1DataService, CancelDuringInstallKeepsReservedBeats)
{
    L1DataService service(16);
    service.setCapacity(1);
    using Result = L1DataService::InstallResult;
    service.allocate(0, false, true);
    service.markReady(0);
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::InProgress);
    service.markReady(0);
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_EQ(service.readyCount(), 0);
    service.allocate(0, true, false);
    EXPECT_TRUE(service.pending(0));
    service.markReady(0);
    EXPECT_EQ(service.advanceInstall(0, 13, 64), Result::Blocked);
    EXPECT_EQ(service.advanceInstall(0, 14, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(0, 17, 64), Result::Complete);
    EXPECT_TRUE(service.release(0, Release::Installed));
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
    EXPECT_TRUE(service.release(0, Release::Cancelled));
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
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    EXPECT_FALSE(service.canAllocateRead(128));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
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

TEST(L1DataService, IssueSkewPrecedesBankReservation)
{
    L1DataService service(64);
    EXPECT_TRUE(service.canIssuePrivateRead(0, 0));
    service.reservePrivateRead(0, 0, Cycles(2));
    // The bank has lookahead, but the other lane has not issued.
    EXPECT_TRUE(service.privateReadAvailable(128, 0, Cycles(4)));
    EXPECT_FALSE(service.canIssuePrivateRead(128, 0));
    EXPECT_TRUE(service.canIssuePrivateRead(64, 0));
    service.reservePrivateRead(64, 0, Cycles(2));
    EXPECT_TRUE(service.canIssuePrivateRead(128, 0));
    EXPECT_FALSE(service.privateReadAvailable(128, 0));
    EXPECT_EQ(uint64_t(service.reservePrivateRead(128, 0, Cycles(2))), 2u);
    EXPECT_FALSE(service.canIssuePrivateRead(0, 2));
    EXPECT_TRUE(service.canIssuePrivateRead(0, 3));
    EXPECT_TRUE(service.canIssuePrivateRead(64, 3));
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
    EXPECT_TRUE(service.release(0, Release::Installed));
    EXPECT_EQ(service.advanceInstall(64, 17, 64), Result::Blocked);
    EXPECT_FALSE(service.writebackAvailable(17));
    EXPECT_TRUE(service.writebackAvailable(18));
    EXPECT_EQ(service.advanceInstall(64, 18, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(64, 19, 64), Result::Complete);
    EXPECT_TRUE(service.release(64, Release::Installed));
}

TEST(L1DataService, PrepareBypassDoesNotConsumeAnInstallBeat)
{
    L1DataService service(32);
    service.setCapacity(2);
    service.allocate(0, false, true);
    service.allocate(64, true, false);
    EXPECT_TRUE(service.release(0, Release::L2Only));
    service.markReady(64);
    using Result = L1DataService::InstallResult;
    EXPECT_EQ(service.advanceInstall(64, 12, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(64, 13, 64), Result::Complete);
    EXPECT_EQ(service.readyCount(), 1);
    EXPECT_TRUE(service.release(64, Release::Installed));
    EXPECT_EQ(service.readyCount(), 0);
    EXPECT_TRUE(service.canAllocate(true));
}

} // namespace gem5::ruby
