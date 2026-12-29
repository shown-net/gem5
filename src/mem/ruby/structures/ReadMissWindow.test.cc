// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "mem/ruby/structures/ReadMissWindow.hh"

#include <gtest/gtest.h>

namespace gem5::ruby
{

TEST(ReadMissWindow, RoundTripAndNotificationCost)
{
    const auto tick = ReadMissWindow::notice(21, 36, 9);
    EXPECT_EQ(60, tick);
    ReadMissWindow window;
    EXPECT_EQ(0, window.sample(36, tick, 55, false).known);
    EXPECT_EQ(7, window.sample(36, tick, 67, true).known);
    EXPECT_EQ(51, ReadMissWindow::notice(21, 36, 0));
}

TEST(ReadMissWindow, ClipAtDumpsAndReset)
{
    ReadMissWindow window;
    const auto before = window.sample(20, 40, 32, false);
    EXPECT_EQ(12, before.home);
    EXPECT_EQ(0, before.known);
    EXPECT_FALSE(before.first);
    const auto first = window.sample(20, 40, 52, false);
    EXPECT_EQ(20, first.home);
    EXPECT_EQ(12, first.known);
    EXPECT_TRUE(first.first);
    const auto again = window.sample(20, 40, 52, false);
    EXPECT_EQ(0, again.home + again.known);
    EXPECT_FALSE(again.first);
    const auto end = window.sample(20, 40, 67, true);
    EXPECT_EQ(15, end.home);
    EXPECT_EQ(15, end.known);
    EXPECT_FALSE(end.first);
}

TEST(ReadMissWindow, PromotionClipsBothIntervals)
{
    ReadMissWindow window;
    const auto before = window.sample(20, 40, 50, false, 50);
    EXPECT_TRUE(before.first);
    EXPECT_EQ(0, before.home + before.known);
    const auto end = window.sample(20, 40, 65, true, 50);
    EXPECT_FALSE(end.first);
    EXPECT_EQ(15, end.home);
    EXPECT_EQ(15, end.known);
    ReadMissWindow early;
    const auto other = early.sample(20, 40, 65, true, 30);
    EXPECT_EQ(35, other.home);
    EXPECT_EQ(25, other.known);
}

TEST(ReadMissWindow, ResponseBeforeNotification)
{
    ReadMissWindow window;
    const auto end = window.sample(50, 92, 80, true);
    EXPECT_TRUE(end.first);
    EXPECT_EQ(30, end.home);
    EXPECT_EQ(0, end.known);
}

} // namespace gem5::ruby
