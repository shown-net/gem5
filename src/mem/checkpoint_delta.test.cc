// SPDX-License-Identifier: BSD-3-Clause
#include "mem/checkpoint_delta.hh"

#include <gtest/gtest.h>

namespace gem5::memory
{

TEST(CheckpointDelta, RoundTripIncludingClearedPagesAndTail)
{
    std::vector<uint8_t> base(9 * CheckpointPageSize + 37, 17);
    auto memory = base;
    std::fill_n(memory.begin() + CheckpointPageSize, CheckpointPageSize, 0);
    memory[3 * CheckpointPageSize + 11] = 29;
    memory.back() = 99;
    auto bitmap = checkpointBitmap(memory.data(), base.data(), memory.size());
    EXPECT_EQ(bitmap, (std::vector<uint8_t>{0x0a, 0x02}));
    EXPECT_EQ(checkpointDeltaSize(bitmap, memory.size()),
              2 * CheckpointPageSize + 37);
    std::vector<uint8_t> packed;
    visitCheckpointDelta(bitmap, memory.size(), [&](size_t off, size_t bytes) {
        packed.insert(packed.end(), memory.begin() + off,
                      memory.begin() + off + bytes);
    });
    auto restored = base;
    size_t position = 0;
    visitCheckpointDelta(bitmap, restored.size(), [&](size_t off, size_t bytes) {
        std::memcpy(restored.data() + off, packed.data() + position, bytes);
        position += bytes;
    });
    EXPECT_EQ(restored, memory);
    EXPECT_EQ(base.front(), 17);
    EXPECT_EQ(base[CheckpointPageSize], 17);
}

TEST(CheckpointDelta, EmptyAndZeroToNonzero)
{
    std::vector<uint8_t> base(8 * CheckpointPageSize);
    auto bitmap = checkpointBitmap(base.data(), base.data(), base.size());
    EXPECT_EQ(bitmap, (std::vector<uint8_t>{0}));
    EXPECT_EQ(checkpointDeltaSize(bitmap, base.size()), 0);
    auto memory = base;
    memory.back() = 1;
    bitmap = checkpointBitmap(memory.data(), base.data(), base.size());
    EXPECT_EQ(bitmap, (std::vector<uint8_t>{0x80}));
    EXPECT_EQ(checkpointDeltaSize(bitmap, base.size()), CheckpointPageSize);
    EXPECT_TRUE(checkpointBitmap(nullptr, nullptr, 0).empty());
}

TEST(CheckpointDelta, RejectsTruncatedOrOutOfRangeBitmap)
{
    EXPECT_THROW(checkpointDeltaSize({}, CheckpointPageSize),
                 std::invalid_argument);
    EXPECT_THROW(checkpointDeltaSize({0, 0}, CheckpointPageSize),
                 std::invalid_argument);
    EXPECT_THROW(checkpointDeltaSize({2}, CheckpointPageSize),
                 std::invalid_argument);
}

} // namespace gem5::memory
