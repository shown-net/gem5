// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/frontend_credit.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{

TEST(InstructionBytes, TagAdmissionAndParallelTranslation)
{
    InstructionTagInterval wait{100, 120};
    wait.translating(114, 6);
    wait.blocked(101, 120);
    EXPECT_EQ(0, wait.stalled());
    wait.translating(105, 6);
    wait.translating(107, 6);
    EXPECT_EQ(9, wait.stalled());
    wait.blocked(98, 104);
    EXPECT_EQ(16, wait.buffer);
    EXPECT_EQ(16, wait.stalled());
    wait.translating(90, 6);
    EXPECT_EQ(20, wait.stalled());
    InstructionTagInterval next{120, 124};
    next.blocked(98, 104);
    EXPECT_EQ(4, next.stalled());
}

TEST(InstructionBytes, UnalignedStartAndServiceContinuation)
{
    const auto first = instructionByteSpan(0x1003, 0, 15, 32);
    EXPECT_EQ(first.address, 0x1003);
    EXPECT_EQ(first.count, 15);
    EXPECT_FALSE(first.endsService);
    const auto last = instructionByteSpan(0x1ffd, 0, 15, 32);
    EXPECT_EQ(last.address, 0x1ffd);
    EXPECT_EQ(last.count, 3);
    EXPECT_TRUE(last.endsService);
    const auto rest = instructionByteSpan(0x1ffd, last.count, 12, 32);
    EXPECT_EQ(rest.address, 0x2000);
    EXPECT_EQ(rest.count, 12);
    EXPECT_FALSE(rest.endsService);
    EXPECT_TRUE(instructionByteSpan(0x1001, 0, 15, 16).endsService);
}

TEST(InstructionBytes, RetainedTailDoesNotProvideASecondReadPort)
{
    using Result = DecodeBlockService;
    DecodeBlockService queue;
    EXPECT_EQ(queue.take(0, 1, 1), Result::Read);
    EXPECT_EQ(queue.take(32, 1, 1), Result::Busy);
    EXPECT_EQ(queue.take(0, 2, 1), Result::Reused);
    EXPECT_EQ(queue.take(32, 2, 1), Result::Read);
    EXPECT_EQ(queue.take(64, 2, 1), Result::Busy);
    EXPECT_EQ(queue.take(32, 3, 3), Result::Read); // replacement
    queue.invalidate();
    EXPECT_EQ(queue.take(32, 3, 3), Result::Busy);
    EXPECT_EQ(queue.take(32, 4, 3), Result::Read);
    EXPECT_EQ(queue.take(32, 6, 3), Result::Read);
    EXPECT_EQ(queue.take(32, 7, 3, false), Result::Read);
    EXPECT_EQ(queue.take(64, 7, 3), Result::Busy);
}

TEST(IdqCredits, BlockedPrefixRetainsPhysicalSlots)
{
    IdqCredits queue(2);
    queue.enqueue();
    queue.enqueue();
    IdqCredits::Edge edge(1);
    edge.send();
    EXPECT_FALSE(edge.maySend(true));
    EXPECT_TRUE(edge.maySend(false));
    EXPECT_EQ(queue.free(), 0u);
    EXPECT_THROW(queue.enqueue(), GTestException);
    queue.release(1);
    queue.enqueue();
    EXPECT_FALSE(edge.maySend(true));
    EXPECT_THROW(edge.send(), GTestException);
}

TEST(IdqCredits, CancellationReleasesOnlySurvivingCharges)
{
    IdqCredits queue(3);
    queue.enqueue();
    queue.enqueue();
    queue.release(0);
    EXPECT_EQ(queue.occupied(), 2u);
    queue.release(2);
    EXPECT_EQ(queue.free(), 3u);
    EXPECT_THROW(queue.release(1), GTestException);
}

} // namespace gem5::o3
