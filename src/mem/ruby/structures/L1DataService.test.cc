// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "mem/ruby/structures/L1DataService.hh"

#include <gtest/gtest.h>

#include "mem/ruby/common/WriteMask.hh"
#include "mem/ruby/structures/L2CacheService.hh"

namespace gem5::ruby
{

TEST(L2CacheService, ReturnCreditDoesNotWaitForAnOlderLine)
{
    L2CacheService cache;
    cache.setReadWindow(2, 1);
    cache.issueRead(0, 1);
    cache.issueRead(128, 2);
    EXPECT_TRUE(cache.canIssueRead(64, 3));
    cache.completeRead(128, 4);
    EXPECT_FALSE(cache.canIssueRead(256, 4));
    EXPECT_TRUE(cache.canIssueRead(256, 5));
    cache.issueRead(128, 5);
    cache.completeRead(0, 6);
    cache.completeRead(128, 6);
    EXPECT_FALSE(cache.canIssueRead(0, 6));
    cache.issueRead(0, 7);
    EXPECT_TRUE(cache.canIssueRead(128, 7));
}

TEST(L1DataService, MemoryOwnershipParitiesHaveIndependentReturnCredits)
{
    L1DataService service(64);
    auto reserve = [&](Addr line, uint64_t cycle) {
        return uint64_t(service.reserveMemoryOwnership(
            line, cycle, Cycles(10), 1, 1));
    };
    EXPECT_EQ(reserve(0, 0), 0u);
    EXPECT_EQ(reserve(64, 0), 0u);
    EXPECT_EQ(reserve(128, 1), 9u);
    EXPECT_EQ(reserve(256, 2), 18u);
    EXPECT_EQ(reserve(192, 2), 8u);
    EXPECT_EQ(reserve(320, 21), 0u);
    EXPECT_EQ(reserve(384, 21), 9u);
}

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

TEST(OwnershipBandwidth, CreditRefillsAndIdleRestart)
{
    OwnershipBandwidth path;
    for (unsigned i = 0; i < 4; ++i)
        EXPECT_EQ(uint64_t(path.reserve(10 + i, Cycles(5), 4, 2)), 0u);
    EXPECT_EQ(uint64_t(path.reserve(14, Cycles(5), 4, 2)), 6u);
    EXPECT_EQ(uint64_t(path.reserve(15, Cycles(5), 4, 2)), 5u);
    EXPECT_EQ(uint64_t(path.reserve(16, Cycles(5), 4, 2)), 14u);
    for (unsigned i = 0; i < 4; ++i)
        EXPECT_EQ(uint64_t(path.reserve(61, Cycles(5), 4, 2)), 0u);
    EXPECT_EQ(uint64_t(path.reserve(61, Cycles(5), 4, 2)), 10u);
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
    EXPECT_TRUE(service.returnAvailable(7));
    EXPECT_TRUE(service.tryReturn(7));
    EXPECT_FALSE(service.returnAvailable(7));
    EXPECT_FALSE(service.tryReturn(7));
    EXPECT_TRUE(access->widthAvailable(true, 4, 3, 7));
    access->noteWidthAccess(true, 4, 3, 7);
    EXPECT_FALSE(access->widthAvailable(true, 4, 3, 7));
    access->noteWidthAccess(true, 4, 4, 8);
    access->noteWidthAccess(true, 4, 4, 8);
    EXPECT_FALSE(service.returnAvailable(8));
    EXPECT_FALSE(service.tryReturn(8));
    EXPECT_TRUE(service.returnAvailable(9));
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

TEST(L1DataService, OnlyObservedReadsBeforeTheNextBarrier)
{
    using Order = SequencerRequest::Order;
    using Fill = SequencerRequest::Fill;
    const SequencerRequest load(nullptr, RubyRequestType_LD,
                                RubyRequestType_LD, Cycles(3));
    LineRequests line;
    auto &early = line.emplace_back(load);
    auto &first = line.emplace_back(load);
    auto &other = line.emplace_back(load);
    auto &exclusive = line.emplace_back(load);
    auto &late = line.emplace_back(load);
    early.order = first.order = other.order = late.order = Order::Shareable;
    first.fill = Fill::Leader;
    other.fill = late.fill = Fill::Follower;
    exclusive.fill = Fill::Leader;

    // The earliest admission has not reached the protocol. It cannot
    // consume this return. The exclusive request cannot cross it either.
    EXPECT_EQ(L1DataService::selectFillReads(line), 2u);
    EXPECT_TRUE(first.selected());
    EXPECT_TRUE(other.selected());
    EXPECT_FALSE(early.selected());
    EXPECT_FALSE(exclusive.selected());
    EXPECT_FALSE(late.selected());
    EXPECT_EQ(L1DataService::selectFillReads(line), 0u);

    // Delivery can re-enter the Sequencer. Grant membership stays fixed.
    early.fill = Fill::Follower;
    EXPECT_FALSE(early.selected());
    first.fill = other.fill = Fill::None;
    EXPECT_EQ(L1DataService::selectFillReads(line), 2u);
    EXPECT_TRUE(early.selected());
    EXPECT_TRUE(exclusive.selected());
    EXPECT_FALSE(late.selected());
}

TEST(L1DataService, QueuedReadsKeepTheirSuppliedBytes)
{
    L1DataService service(64);
    service.setReturnWidths(1, 3);
    const SequencerRequest req(nullptr, RubyRequestType_LD,
                               RubyRequestType_LD, Cycles(3));
    DataBlock line(64);
    line.setByte(7, 10);
    service.enqueueResponse(req, line);
    line.setByte(7, 11);
    service.enqueueResponse(req, line);
    line.setByte(7, 12);
    EXPECT_TRUE(service.hasOverdueResponse(Cycles(8), Cycles(5)));
    auto a = service.dequeueResponse(8);
    ASSERT_TRUE(a);
    EXPECT_FALSE(service.dequeueResponse(8));
    auto b = service.dequeueResponse(9);
    ASSERT_TRUE(b);
    EXPECT_FALSE(service.hasPendingResponses());
    EXPECT_EQ(a->data.getByte(7), 10);
    EXPECT_EQ(b->data.getByte(7), 11);
    EXPECT_EQ(line.getByte(7), 12);
}

TEST(DataBlock, AtomicReturnCopiesKeepIndependentFifoOrder)
{
    DataBlock input(64), output(64), assigned(64);
    input.setByte(7, 2);
    AtomicOpAdd<uint8_t> add(3);
    std::vector<bool> enabled(64, true);
    WriteMask mask(64, enabled, {{7, &add}, {7, &add}});
    output.atomicPartial(input, mask, false);
    EXPECT_EQ(output.getByte(7), 8);
    DataBlock copy(output);
    assigned = output;
    EXPECT_TRUE(copy.equal(output));
    EXPECT_TRUE(assigned.equal(output));
    output.clearAtomicLogEntries();
    EXPECT_FALSE(copy.equal(output));
    for (auto *block : {&copy, &assigned}) {
        ASSERT_EQ(block->numAtomicLogEntries(), 2);
        std::unique_ptr<uint8_t[]> a(block->popAtomicLogEntryFront());
        std::unique_ptr<uint8_t[]> b(block->popAtomicLogEntryFront());
        EXPECT_EQ(a[7], 2);
        EXPECT_EQ(b[7], 5);
        EXPECT_TRUE(block->equal(output));
    }
    output.atomicPartial(input, mask, true);
    EXPECT_EQ(output.numAtomicLogEntries(), 0);
}

TEST(DataBlock, AssignmentReplacesAtomicReturns)
{
    DataBlock input(64), source(64), dest(64);
    AtomicOpAdd<uint8_t> add(3);
    std::vector<bool> enabled(64, true);
    WriteMask mask(64, enabled, {{7, &add}, {7, &add}});
    dest.atomicPartial(input, mask, false);
    input.setByte(7, 10);
    source.atomicPartial(input, mask, false);

    dest = source;
    EXPECT_TRUE(dest.equal(source));
    dest = source;
    const DataBlock &alias = dest;
    dest = alias;
    ASSERT_TRUE(dest.equal(source));
    source.clearAtomicLogEntries();
    source.setByte(7, 0);
    EXPECT_EQ(dest.getByte(7), 16);
    ASSERT_EQ(dest.numAtomicLogEntries(), 2);
    std::unique_ptr<uint8_t[]> a(dest.popAtomicLogEntryFront());
    std::unique_ptr<uint8_t[]> b(dest.popAtomicLogEntryFront());
    EXPECT_EQ(a[7], 10);
    EXPECT_EQ(b[7], 13);
    dest.atomicPartial(input, mask, false);
    dest = input;
    EXPECT_EQ(dest.numAtomicLogEntries(), 0);
    EXPECT_TRUE(dest.equal(input));
}

TEST(DataBlock, AssignmentResizesAndResets)
{
    DataBlock small(32), large(64), dest(32), empty;
    small.setByte(31, 42);
    AtomicOpAdd<uint8_t> add(1);
    std::vector<bool> enabled(64, true);
    WriteMask mask(64, enabled, {{63, &add}});
    large.atomicPartial(DataBlock(64), mask, false);
    EXPECT_FALSE(small.equal(large));
    EXPECT_FALSE(large.equal(small));
    dest = large;
    ASSERT_TRUE(dest.equal(large));
    EXPECT_EQ(dest.getByte(63), 1);
    EXPECT_EQ(dest.numAtomicLogEntries(), 1);
    dest = small;
    ASSERT_TRUE(dest.equal(small));
    EXPECT_EQ(dest.getByte(31), 42);
    EXPECT_EQ(dest.numAtomicLogEntries(), 0);

    dest = large;
    dest.setBlockSize(32);
    EXPECT_EQ(dest.numAtomicLogEntries(), 0);
    EXPECT_EQ(dest.getByte(31), 0);
    dest = large;
    dest = empty;
    EXPECT_FALSE(dest.isAlloc());
    EXPECT_EQ(dest.getBlockSize(), 0);
    EXPECT_EQ(dest.numAtomicLogEntries(), 0);
    EXPECT_TRUE(dest.equal(DataBlock(empty)));
    dest = small;
    EXPECT_TRUE(dest.equal(small));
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

TEST(L1DataService, DetachedReadJoinsAndCreditRelease)
{
    L1DataService service(64);
    service.allocate(0, true, false);
    service.allocate(64, true, false);
    service.allocate(128, true, false);
    service.markDetachedLeader(0);
    service.markDetachedLeader(64);
    EXPECT_EQ(service.consumerCount(), 1);
    EXPECT_FALSE(service.registerConsumer(128));
    EXPECT_TRUE(service.registerConsumer(64));
    EXPECT_FALSE(service.registerConsumer(64));
    EXPECT_EQ(service.consumerCount(), 2);
    EXPECT_EQ(service.demandReadCount(), 3);
    EXPECT_EQ(service.detachedLeaderCount(), 2);
    EXPECT_EQ(service.detachedOnlyCount(), 1);
    service.startReturn(0);
    EXPECT_FALSE(service.registerConsumer(0));
    EXPECT_EQ(service.consumerCount(), 2);
    EXPECT_EQ(service.demandReadCount(), 2);
    EXPECT_EQ(service.detachedLeaderCount(), 1);
    EXPECT_EQ(service.detachedOnlyCount(), 0);
    EXPECT_TRUE(service.release(0, L1DataService::Release::Cancelled));
    EXPECT_TRUE(service.release(64, L1DataService::Release::Cancelled));
    EXPECT_EQ(service.detachedLeaderCount(), 0);
    EXPECT_EQ(service.demandReadCount(), 1);
    service.allocate(64, true, false);
    service.markDetachedLeader(64);
    EXPECT_TRUE(service.release(64, L1DataService::Release::Cancelled));
    EXPECT_EQ(service.detachedOnlyCount(), 0);
    EXPECT_FALSE(service.registerConsumer(64));
    EXPECT_TRUE(service.release(128, L1DataService::Release::Cancelled));
    EXPECT_EQ(service.demandReadCount(), 0);
    EXPECT_EQ(service.consumerCount(), 0);
}

TEST(L1DataService, DetachedProbeIsBusyOnlyAfterDemandJoins)
{
    L1DataService service(64);
    service.allocate(0, true, false);
    service.markDetachedLeader(0);
    EXPECT_EQ(service.demandReadCount(), 1);
    EXPECT_EQ(service.occupiedCredits(), 1);
    EXPECT_EQ(service.consumerCount(), 0);
    EXPECT_TRUE(service.registerConsumer(0));
    EXPECT_EQ(service.consumerCount(), 1);
    EXPECT_EQ(service.occupiedCredits(), 1);
    service.startReturn(0);
    EXPECT_EQ(service.consumerCount(), 0);
    EXPECT_TRUE(service.release(0, L1DataService::Release::Cancelled));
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

TEST(L1DataService, PrivateReturnRecyclesBehindOffcoreRead)
{
    L1DataService service(64);
    service.setCapacity(4);
    service.setReadBankCapacity(2);
    service.allocate(0, true, false);
    service.allocate(128, true, false);
    service.startReturn(128);
    EXPECT_FALSE(service.canAllocateRead(256));
    service.markReady(128);
    EXPECT_EQ(service.demandReadCount(), 1);
    EXPECT_TRUE(service.canAllocateRead(256));
    EXPECT_TRUE(service.canAllocateRead(64));
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    service.startReturn(0);
    service.markReady(0);
    EXPECT_TRUE(service.canAllocateRead(128));
    service.allocate(128, true, false);
    service.allocate(256, true, false);
    EXPECT_TRUE(service.release(256, Release::Cancelled));
    EXPECT_TRUE(service.canAllocateRead(384));
    EXPECT_TRUE(service.release(128, Release::Cancelled));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_EQ(service.demandReadCount(), 0);
}

TEST(L1DataService, OffcoreFillsRecycleIndependently)
{
    L1DataService service(64);
    service.setCapacity(4);
    service.setReadBankCapacity(2);
    service.allocate(0, true, false);
    service.allocate(128, true, false);
    service.markReady(128);
    EXPECT_EQ(service.advanceInstall(128, 10, 64),
              L1DataService::InstallResult::Complete);
    EXPECT_TRUE(service.release(128, Release::Installed));
    EXPECT_TRUE(service.canAllocateRead(256));
    EXPECT_TRUE(service.canAllocateRead(64));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
    EXPECT_TRUE(service.canAllocateRead(256));
    EXPECT_EQ(service.demandReadCount(), 0);
}

TEST(L1DataService, BankCreditFollowsOffcoreInstall)
{
    L1DataService service(64);
    service.setCapacity(4);
    service.setReadBankCapacity(1, 0, 3);
    service.allocate(0, true, false);
    service.markReady(0);
    EXPECT_EQ(service.advanceInstall(0, 10, 64),
              L1DataService::InstallResult::Complete);
    EXPECT_TRUE(service.release(0, Release::Installed, 10));
    EXPECT_EQ(service.demandReadCount(), 0);
    service.reclaimReadPositions(128, 12);
    EXPECT_FALSE(service.canAllocateRead(128));
    EXPECT_TRUE(service.canAllocateRead(64));
    service.reclaimReadPositions(128, 13);
    EXPECT_TRUE(service.canAllocateRead(128));
    service.allocate(128, true, false);
    EXPECT_TRUE(service.release(128, Release::Cancelled, 14));
    EXPECT_TRUE(service.canAllocateRead(0));
}

TEST(L1DataService, CreditDelayStartsAtEachInstall)
{
    using Release = L1DataService::Release;
    L1DataService service(64);
    service.setCapacity(4);
    service.setReadBankCapacity(2, 0, 3);
    service.allocate(0, true, false);
    service.allocate(128, true, false);
    service.markReady(128);
    service.advanceInstall(128, 10, 64);
    EXPECT_TRUE(service.release(128, Release::Installed, 10));
    service.reclaimReadPositions(256, 12);
    EXPECT_FALSE(service.canAllocateRead(256));
    service.reclaimReadPositions(256, 13);
    EXPECT_TRUE(service.canAllocateRead(256));
    EXPECT_TRUE(service.contains(0));
    EXPECT_TRUE(service.release(0, Release::Cancelled));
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
    EXPECT_EQ(service.advanceInstall(64, 10, 64), Result::Blocked);
    service.reserveWriteback(11, Cycles(3));
    EXPECT_EQ(service.advanceInstall(0, 11, 64), Result::Complete);
    EXPECT_TRUE(service.release(0, Release::Installed));
    // A later writeback can postpone the next installation.
    EXPECT_EQ(service.advanceInstall(64, 15, 64), Result::Blocked);
    EXPECT_EQ(service.advanceInstall(64, 17, 64), Result::Blocked);
    EXPECT_FALSE(service.writebackAvailable(17));
    EXPECT_TRUE(service.writebackAvailable(18));
    EXPECT_EQ(service.advanceInstall(64, 18, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(64, 19, 64), Result::Complete);
    EXPECT_TRUE(service.release(64, Release::Installed));
}

TEST(L1DataService, GrantExpiresWithoutAControllerVisit)
{
    using Result = L1DataService::InstallResult;
    L1DataService service(8);
    service.setCapacity(2);
    service.allocate(0, true, false);
    service.allocate(64, false, true);
    service.markReady(0);
    service.markReady(64);
    EXPECT_EQ(service.advanceInstall(0, 10, 64), Result::InProgress);
    EXPECT_EQ(service.installServiceCycles(4, 13), 3u);
    EXPECT_EQ(service.installServiceCycles(13, 18), 4u);

    EXPECT_EQ(service.advanceInstall(64, 18, 64), Result::InProgress);
    EXPECT_EQ(service.advanceInstall(0, 19, 64), Result::Complete);
    EXPECT_TRUE(service.release(0, Release::Installed));
    EXPECT_EQ(service.installServiceCycles(18, 21), 3u);
    EXPECT_TRUE(service.release(64, Release::Cancelled));
    EXPECT_EQ(service.installServiceCycles(21, 30), 0u);
    EXPECT_FALSE(service.writebackAvailable(25));
    EXPECT_TRUE(service.writebackAvailable(26));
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
