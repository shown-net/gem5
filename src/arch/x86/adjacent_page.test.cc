// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "arch/x86/adjacent_page.hh"

namespace gem5::X86ISA
{

namespace
{

constexpr Addr
line(Addr page, unsigned offset)
{
    return page * 4096 + offset * 64;
}

TEST(AdjacentPage, DirectionalPairs)
{
    AdjacentPage tracker(4);
    EXPECT_FALSE(tracker.observe(line(4, 53), 2, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 2, 0));
    EXPECT_FALSE(tracker.observe(line(4, 54), 2, 0));
    EXPECT_FALSE(tracker.observe(line(6, 11), 2, 0));
    EXPECT_EQ(tracker.observe(line(4, 53) + 8, 2, 0), line(5, 0));
    EXPECT_FALSE(tracker.observe(line(4, 53), 2, 0));
    EXPECT_EQ(tracker.observe(line(6, 10), 2, 0), line(5, 0));
}

TEST(AdjacentPage, SharedHistory)
{
    AdjacentPage tracker(4);
    for (unsigned i = 1; i <= 4; ++i)
        EXPECT_FALSE(tracker.observe(line(i, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(1, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(5, 11), 1, 0));
    EXPECT_FALSE(tracker.observe(line(2, 53), 1, 0));
    EXPECT_EQ(tracker.observe(line(1, 53), 1, 0), line(2, 0));
    EXPECT_EQ(tracker.observe(line(5, 10), 1, 0), line(4, 0));
}

TEST(AdjacentPage, RetryAfterReplacement)
{
    AdjacentPage tracker(4);
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0, 1));
    EXPECT_EQ(tracker.observe(line(4, 53), 1, 0, 2), line(5, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0, 4096));
    EXPECT_FALSE(tracker.observe(line(4, 53), 1, 0, 4097));
    for (unsigned i = 6; i <= 8; ++i)
        EXPECT_FALSE(tracker.observe(line(i, 11), 1, 0));
    // A second line neither starts a new pair nor refreshes the old one.
    EXPECT_FALSE(tracker.observe(line(4, 53), 1, 0));
    EXPECT_FALSE(tracker.observe(line(9, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0));
    EXPECT_EQ(tracker.observe(line(4, 53), 1, 0), line(5, 0));
}

TEST(AdjacentPage, RefreshTriggeredPair)
{
    AdjacentPage tracker(4);
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0));
    EXPECT_EQ(tracker.observe(line(4, 53), 1, 0), line(5, 0));
    for (unsigned i = 6; i <= 7; ++i)
        EXPECT_FALSE(tracker.observe(line(i, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0));
    for (unsigned i = 8; i <= 10; ++i)
        EXPECT_FALSE(tracker.observe(line(i, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 0));
    EXPECT_FALSE(tracker.observe(line(4, 53), 1, 0));
    EXPECT_FALSE(tracker.observe(line(4, 52), 1, 1));
    EXPECT_EQ(tracker.observe(line(4, 53), 1, 1), line(5, 0));
}

TEST(AdjacentPage, ContextAndBounds)
{
    AdjacentPage tracker(4);
    EXPECT_FALSE(tracker.observe(line(4, 52), 2, 4));
    EXPECT_FALSE(tracker.observe(line(4, 53), 3, 4));
    EXPECT_FALSE(tracker.observe(line(4, 53), 2, 5));
    constexpr Addr last = (Addr{1} << 35) - 1;
    EXPECT_FALSE(tracker.observe(line(last, 52), 2, 5));
    EXPECT_FALSE(tracker.observe(line(last, 53), 2, 5));
    EXPECT_FALSE(tracker.observe(line(0, 11), 2, 5));
    EXPECT_FALSE(tracker.observe(line(0, 10), 2, 5));
    AdjacentPage disabled(0);
    EXPECT_FALSE(disabled.observe(line(4, 52), 2, 5));
    EXPECT_FALSE(disabled.observe(line(4, 53), 2, 5));
}

TEST(AdjacentPage, CopyBoundary)
{
    AdjacentPage tracker(4, 1);
    // Consecutive instructions touch adjacent lines, but neither
    // instruction presents both halves of the pair.
    EXPECT_FALSE(tracker.observe(line(4, 52), 0, 1, 0, 7, 3));
    EXPECT_FALSE(tracker.observe(line(4, 53), 0, 1, 1, 8, 3));
    EXPECT_FALSE(tracker.observe(line(5, 52), 0, 1, 1, 9, 3));
    EXPECT_EQ(tracker.observe(line(5, 53), 0, 1, 4, 9, 4), line(6, 0));
}

TEST(AdjacentPage, CopyGroups)
{
    AdjacentPage tracker(4, 1, 1);
    // Different translation cycles cannot split a single grant.
    EXPECT_FALSE(tracker.observe(line(3, 52), 0, 1, 5, 7, 1));
    EXPECT_FALSE(tracker.observe(line(3, 53), 0, 1, 6, 7, 1));
    EXPECT_FALSE(tracker.observe(line(4, 52), 0, 1, 7, 8, 2));
    EXPECT_EQ(tracker.observe(line(4, 53), 0, 1, 7, 8, 3), line(5, 0));
    EXPECT_FALSE(tracker.observe(line(6, 52), 0, 1, 8, 9, 5));
    EXPECT_FALSE(tracker.observe(line(6, 53), 0, 1, 9, 9, 4));
}

TEST(AdjacentPage, TriggerArbitration)
{
    AdjacentPage tracker(4, 1, 1);
    for (unsigned i = 3; i <= 5; ++i)
        EXPECT_FALSE(tracker.observe(line(i, 52), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(3, 53), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(7, 53), 0, 0, 1));
    EXPECT_EQ(tracker.observe(line(3, 53), 0, 0, 1), line(4, 0));
    EXPECT_FALSE(tracker.observe(line(4, 53), 0, 0, 1));
    EXPECT_EQ(tracker.observe(line(5, 53), 0, 0, 2), line(6, 0));
    // The losing match is consumed even if the pair is replayed.
    EXPECT_FALSE(tracker.observe(line(4, 52), 0, 0, 3));
    EXPECT_FALSE(tracker.observe(line(4, 53), 0, 0, 4));
}

TEST(AdjacentPage, DisplaceLivePairs)
{
    AdjacentPage tracker(2, 1);
    EXPECT_FALSE(tracker.observe(line(3, 52), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(5, 52), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(7, 52), 0, 0, 1));
    EXPECT_FALSE(tracker.observe(line(9, 52), 0, 0, 1));
    EXPECT_FALSE(tracker.observe(line(9, 53), 0, 0, 2));
    EXPECT_EQ(tracker.observe(line(5, 53), 0, 0, 2), line(6, 0));
    EXPECT_EQ(tracker.observe(line(7, 53), 0, 0, 3), line(8, 0));

    // Both entries have been consumed. They can be recycled together.
    EXPECT_FALSE(tracker.observe(line(10, 11), 0, 0, 4));
    EXPECT_FALSE(tracker.observe(line(11, 52), 0, 0, 4));
    EXPECT_EQ(tracker.observe(line(10, 10), 0, 0, 5), line(9, 0));
    EXPECT_EQ(tracker.observe(line(11, 53), 0, 0, 6), line(12, 0));
}

TEST(AdjacentPage, TimedPairs)
{
    AdjacentPage tracker(4, 1, 2);
    EXPECT_FALSE(tracker.observe(line(3, 0), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(3, 52), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(5, 11), 0, 0, 0));
    EXPECT_FALSE(tracker.observe(line(3, 53), 0, 0, 1));
    EXPECT_EQ(tracker.observe(line(3, 53), 0, 0, 2), line(4, 0));
    EXPECT_EQ(tracker.observe(line(5, 10), 0, 0, 3), line(4, 0));
    EXPECT_FALSE(tracker.observe(line(6, 11), 0, 0, 4));
    EXPECT_FALSE(tracker.observe(line(6, 11), 0, 0, 5));
    EXPECT_EQ(tracker.observe(line(6, 10), 0, 0, 6), line(5, 0));
    EXPECT_FALSE(tracker.observe(line(7, 52), 0, 0));
    EXPECT_EQ(tracker.observe(line(7, 53), 0, 0), line(8, 0));
}

} // anonymous namespace

} // namespace gem5::X86ISA
