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

} // anonymous namespace

} // namespace gem5::X86ISA
