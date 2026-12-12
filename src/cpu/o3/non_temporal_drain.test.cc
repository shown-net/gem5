// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/non_temporal_drain.hh"

#include <gtest/gtest.h>

namespace gem5::o3
{

using Result = NonTemporalDrain::Result;

TEST(NonTemporalDrain, CoverageAndRepeatedBytes)
{
    NonTemporalDrain d;
    for (int i = 0; i < 8; ++i)
        EXPECT_EQ(d.write(0, 8, i, 8, 80, 40),
                  i ? Result::Combined : Result::Opened);
    EXPECT_EQ(d.seal(), 87);
    for (int i = 0; i < 16; ++i)
        EXPECT_EQ(d.write(60 - 4*i, 4, 100 + i, 8, 80, 40),
                  !i ? Result::Opened :
                  i == 15 ? Result::Full : Result::Combined);
    EXPECT_EQ(d.seal(), 155);
}

TEST(NonTemporalDrain, ParallelLinesAndBackpressure)
{
    NonTemporalDrain d;
    EXPECT_EQ(d.write(0, 4, 1, 8, 80, 40), Result::Opened);
    EXPECT_EQ(d.write(64, 8, 8, 8, 80, 40), Result::Blocked);
    EXPECT_EQ(d.write(4, 4, 8, 8, 80, 40), Result::Combined);
    for (int i = 0; i < 8; ++i)
        EXPECT_NE(d.write(64 + 8*i, 8, 9 + i, 8, 80, 40), Result::Blocked);
    EXPECT_EQ(d.seal(), 88);
    EXPECT_EQ(d.seal(), 88);
}

TEST(NonTemporalDrain, NewGroupAfterFenceOrExpiry)
{
    NonTemporalDrain d;
    EXPECT_EQ(d.seal(), 0);
    EXPECT_EQ(d.write(0, 8, 0, 8, 80, 40), Result::Opened);
    EXPECT_EQ(d.seal(), 80);
    EXPECT_EQ(d.write(8, 8, 80, 8, 80, 40), Result::Opened);
    EXPECT_EQ(d.write(16, 8, 160, 8, 80, 40), Result::Opened);
    EXPECT_EQ(d.seal(), 240);
}

} // namespace gem5::o3
