// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/pred/golden_path.hh"

#include <gtest/gtest.h>

namespace gem5::branch_prediction
{
namespace
{

TEST(GoldenPath, DirectionAndTakenPathCanRollBackTogether)
{
    GoldenPath path;
    path.observeDirection(true);
    path.append(0x1234, 0x1241);
    const auto snapshot = path;
    const auto key = path.correctionKey(0x1260);

    // A fall-through changes the direction stream, not the taken path.
    path.observeDirection(false);
    EXPECT_EQ(path.directionBits(), 2u);
    EXPECT_EQ(path.correctionKey(0x1260), key);
    path.observeDirection(true);
    path.append(0x1260, 0x1143);
    EXPECT_NE(path.correctionKey(0x1260), key);

    path = snapshot;
    EXPECT_EQ(path.directionBits(), 1u);
    EXPECT_EQ(path.correctionKey(0x1260), key);
    path.reset();
    EXPECT_EQ(path.directionBits(), 0u);
    EXPECT_EQ(path.correctionKey(0x1260), GoldenPath{}.correctionKey(0x1260));
}

TEST(GoldenPath, CorrectionBankFollowsTheFetchBlock)
{
    GoldenPath path;
    for (unsigned i = 0; i < GoldenPath::MaxBits; ++i) {
        path.observeDirection(i == 0);
        path.append(0x1337 + i, 0xab40 - i);
        // Two 32-byte blocks address disjoint halves of 2048 sets.
        EXPECT_EQ(path.correctionKey(0x1007) & 1024, 0u);
        EXPECT_EQ(path.correctionKey(0x1027) & 1024, 1024u);
    }
    EXPECT_EQ(path.directionBits(), 0u);
}

} // anonymous namespace
} // namespace gem5::branch_prediction
