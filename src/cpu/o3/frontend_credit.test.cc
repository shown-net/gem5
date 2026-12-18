// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/frontend_credit.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{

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

TEST(IdqCredits, FullQueueOneRefillPerEdge)
{
    IdqCredits queue(144);
    while (queue.free()) queue.enqueue();
    IdqCredits::Edge edge(queue, 6);
    for (unsigned i = 1; i <= 6; ++i) {
        edge.send(i, i);
        edge.accept(i);
    }
    EXPECT_EQ(queue.queued(), 138);
    EXPECT_FALSE(edge.maySend(true));
    EXPECT_TRUE(edge.maySend(false));
    while (queue.free()) queue.enqueue();
    edge.refilled(6);
    EXPECT_EQ(queue.queued(), 144);
    EXPECT_EQ(edge.recycled(), 6);
    EXPECT_TRUE(edge.fullRefill());
    edge.finish();
}

TEST(IdqCredits, FullQueueUsesOnlyConfirmedCredits)
{
    IdqCredits queue(144);
    while (queue.free()) queue.enqueue();
    IdqCredits::Edge edge(queue, 6);
    for (unsigned i = 1; i <= 4; ++i) {
        edge.send(i, i);
        EXPECT_EQ(queue.inFlight(), 1);
        EXPECT_EQ(queue.free(), i - 1);
        edge.accept(i);
        EXPECT_EQ(queue.free(), i);
    }
    // The next group is refused at the input. Only four slots returned.
    for (unsigned i = 0; i < 4; ++i) queue.enqueue();
    edge.refilled(4);
    EXPECT_TRUE(edge.fullRefill());
    EXPECT_EQ(edge.recycled(), 4);
    EXPECT_EQ(queue.queued(), 144);
    EXPECT_EQ(queue.inFlight(), 0);
    EXPECT_THROW(edge.refilled(0), GTestException);
    edge.finish();
}

TEST(IdqCredits, BypassOnlyOpeningPrefix)
{
    IdqCredits queue(3);
    queue.enqueue();
    queue.enqueue();
    IdqCredits::Edge edge(queue, 6);
    edge.send(1, 1);
    edge.accept(1);
    edge.send(2, 2);
    edge.accept(2);
    while (queue.free()) queue.enqueue();
    edge.refilled(3);
    EXPECT_EQ(edge.recycled(), 2);
    EXPECT_TRUE(edge.maySend(true));
    edge.send(3, 3);
    edge.accept(3);
    EXPECT_FALSE(edge.maySend(true));
    EXPECT_TRUE(edge.deferredBypass());
    EXPECT_TRUE(edge.maySend(false));
    EXPECT_EQ(edge.sent(), 3);
    edge.finish();

    IdqCredits::Edge next(queue, 1);
    EXPECT_TRUE(next.maySend(true));
    next.send(4, 4);
    next.accept(4);
    EXPECT_FALSE(next.maySend(true));
    EXPECT_FALSE(next.deferredBypass());
    EXPECT_TRUE(next.maySend(false));
    next.finish();
}

TEST(IdqCredits, CancellationNeverAcknowledgesTwice)
{
    IdqCredits queue(3);
    queue.enqueue();
    queue.enqueue();
    queue.enqueue();
    IdqCredits::Edge edge(queue, 3);
    edge.send(1, 10);
    EXPECT_THROW(edge.accept(2), GTestException);
    edge.accept(1);
    EXPECT_THROW(edge.accept(1), GTestException);
    edge.send(2, 12);
    EXPECT_EQ(queue.cancel(12, 1), 1);
    EXPECT_EQ(queue.inFlight(), 1);
    EXPECT_EQ(queue.cancel(10, 0), 1);
    EXPECT_THROW(edge.accept(2), GTestException);
    EXPECT_EQ(queue.cancel(10, 0), 0);
    EXPECT_EQ(queue.free(), 3);
    EXPECT_THROW(queue.cancel(10, 1), GTestException);
}

TEST(IdqCredits, MissingAcknowledgementCannotFundRefill)
{
    IdqCredits queue(1);
    queue.enqueue();
    IdqCredits::Edge edge(queue, 6);
    edge.send(1, 42);
    EXPECT_EQ(queue.queued(), 0);
    EXPECT_EQ(queue.occupied(), 1);
    EXPECT_THROW(queue.enqueue(), GTestException);
    EXPECT_THROW(edge.refilled(1), GTestException);
    EXPECT_THROW(edge.finish(), GTestException);
    edge.accept(1);
    queue.enqueue();
    edge.refilled(1);
    EXPECT_FALSE(edge.maySend(true));
    EXPECT_TRUE(edge.maySend(false));
    edge.finish();
}

} // namespace gem5::o3
