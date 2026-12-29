// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "cpu/o3/rep_service.hh"

namespace gem5::o3
{

TEST(RepService, ScalarDirectionAndAlignment)
{
    for (const bool copy : {false, true}) {
        auto back = RepService::select(copy, false, 32, 0, 0, true, true);
        EXPECT_EQ(32, back.iterations());
        EXPECT_EQ(copy ? 32 : 0, back.traffic().reads);
        EXPECT_EQ(32, back.traffic().writes);
        auto scalar = RepService::select(copy, true, 15, 0, 3, false, false);
        EXPECT_EQ(15, scalar.iterations());
        auto source = RepService::select(copy, true, 15, 3, 0, false, false);
        EXPECT_EQ(copy ? 15 : 4, source.iterations());
    }
}

TEST(RepService, MaskedBytesAndQwords)
{
    for (auto n : {0, 1, 127, 128, 129, 256, 257, 384}) {
        auto b = RepService::select(true, false, n, 0, 0, false, true);
        EXPECT_EQ(n <= 128 ? 2 : n <= 256 ? 4 : 6, b.iterations());
        EXPECT_EQ(b.iterations() * 3 / 2, b.traffic().writes);
        EXPECT_EQ(b.traffic().writes, b.traffic().reads);
    }
    EXPECT_EQ(0, RepService::select(false, true, 0, 0, 0, false, false)
                     .iterations());
    EXPECT_EQ(4, RepService::select(false, true, 1, 0, 0, false, false)
                     .iterations());
}

TEST(RepService, ControlAndTransferHaveDifferentBoundaries)
{
    for (bool copy : {false, true}) {
        for (bool wide : {false, true}) {
            auto run = [=](unsigned n) {
                return RepService::select(copy, wide, n, 0, 0, true, true);
            };
            EXPECT_EQ(run(1).heavy(), run(128).heavy());
            EXPECT_EQ(run(129).heavy(), run(512).heavy());
            EXPECT_EQ(run(129).control(), run(512).control());
            EXPECT_EQ(run(128).heavy() + (wide ? 0 : 9), run(129).heavy());
            EXPECT_EQ(129, run(129).iterations());
        }
    }
}

TEST(RepService, CompletePairAndTail)
{
    for (unsigned offset : {0, 1, 7, 32, 63}) {
        for (unsigned n : {512, 640, 4096}) {
            auto a = RepService::select(true, false, n - offset, 5,
                                        offset, false, false);
            auto b = RepService::select(true, false, n - offset + 1, 5,
                                        offset, false, false);
            EXPECT_EQ(n / 128 + 2, a.iterations());
            EXPECT_EQ(a.iterations() + 2, b.iterations());
            EXPECT_EQ(a.traffic().writes + 3, b.traffic().writes);
            EXPECT_EQ(n / 64 + 2, a.traffic().reads);
            EXPECT_EQ(a.traffic().reads + 1, a.traffic().writes);
        }
    }
    auto c = RepService::select(true, true, UINT64_MAX, 8, 56, false, false);
    EXPECT_EQ((UINT64_MAX / 16) + 1, c.pairs());
    EXPECT_EQ(48, c.tail());
}

TEST(RepService, SteeringDependsOnSetupAndTail)
{
    auto move = [](uint64_t bytes, bool reverse = false) {
        return RepService::select(true, false, bytes, 0, 0, reverse, true);
    };
    EXPECT_EQ(16, move(128, true).steeringActions());
    EXPECT_EQ(move(1, true).steeringActions(), move(128, true).steeringActions());
    EXPECT_EQ(move(129, true).steeringActions(), move(512, true).steeringActions());
    EXPECT_GT(move(0, true).steeringActions(), 0u);
    EXPECT_EQ(move(8).steeringActions(), move(128).steeringActions());
    EXPECT_GT(move(129).steeringActions(), move(128).steeringActions());
    EXPECT_GT(move(257).steeringActions(), move(256).steeringActions());
    EXPECT_EQ(move(512).steeringActions(), move(4096).steeringActions());
    EXPECT_GT(move(513).steeringActions(), move(512).steeringActions());
}

} // namespace gem5::o3
