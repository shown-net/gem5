// SPDX-License-Identifier: BSD-3-Clause
#include "mem/checkpoint_io.hh"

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

TEST(CheckpointDelta, CoalescesAcrossBytesButNotAcrossHoles)
{
    constexpr size_t page = CheckpointPageSize;
    const size_t size = 12 * page + 37;
    const std::vector<uint8_t> bitmap{0xc3, 0x1b};
    std::vector<size_t> offsets, lengths;
    visitCheckpointDelta(bitmap, size, [&](size_t off, size_t bytes) {
        offsets.push_back(off);
        lengths.push_back(bytes);
    });
    EXPECT_EQ(offsets, (std::vector<size_t>{0, 6 * page, 11 * page}));
    EXPECT_EQ(lengths, (std::vector<size_t>{2 * page, 4 * page, page + 37}));
    EXPECT_EQ(checkpointDeltaSize(bitmap, size), 7 * page + 37);
}

TEST(CheckpointDelta, SingleRunAndEmptyStore)
{
    size_t calls = 0;
    const auto visit = [&](size_t off, size_t bytes) {
        EXPECT_EQ(off, 0);
        EXPECT_EQ(bytes, 8 * CheckpointPageSize);
        ++calls;
    };
    visitCheckpointDelta({}, 0, visit);
    visitCheckpointDelta({0}, 8 * CheckpointPageSize, visit);
    EXPECT_EQ(calls, 0);
    visitCheckpointDelta({0xff}, 8 * CheckpointPageSize, visit);
    EXPECT_EQ(calls, 1);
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

TEST(CheckpointDelta, PagemapCandidatesAndFallback)
{
    constexpr uint64_t present = 1ULL << 63;
    EXPECT_FALSE(checkpointCandidate(0));
    EXPECT_FALSE(checkpointCandidate(present | (1ULL << 61)));
    EXPECT_TRUE(checkpointCandidate(present));
    EXPECT_TRUE(checkpointCandidate(1ULL << 62));
    std::vector<uint8_t> base(4100, 11), mem = base;
    mem.back() = 0;
    EXPECT_EQ(checkpointPrivateBitmap(mem.data(), base.data(), 4100, -1),
              (std::vector<uint8_t>{2}));
}

TEST(CheckpointDelta, PrivateMappingAndShortReads)
{
    constexpr size_t size = 18 * CheckpointPageSize;
    auto *file = tmpfile();
    ASSERT_NE(file, nullptr);
    int fd = fileno(file);
    std::vector<uint8_t> data(size, 7);
    ASSERT_EQ(write(fd, data.data(), size), ssize_t(size));
    auto *mem = static_cast<uint8_t *>(mmap(nullptr, size,
        PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
    ASSERT_NE(mem, MAP_FAILED);
    mem[1] = 0;
    mem[4096] = 9;
    mem[4096] = 7;
    EXPECT_EQ(checkpointChanged(mem, data.data(), size, fd),
              (std::vector<uint8_t>{1, 0, 0}));
    const std::vector<uint8_t> bits{0xff, 0xff, 2};
    EXPECT_FALSE(restoreRawDelta(-1, mem, bits, size, true));
    ASSERT_EQ(mmap(mem, size, PROT_READ | PROT_WRITE,
                   MAP_FIXED | MAP_PRIVATE, fd, 0), mem);
    EXPECT_TRUE(restoreRawDelta(fd, mem, bits, size, false));
    EXPECT_TRUE(restoreRawDelta(fd, mem, bits, size, true));
    EXPECT_EQ(mem[1], 7);
    mem[0] = 2;
    uint8_t before;
    EXPECT_TRUE(checkpointReadAt(fd, &before, 1, 0));
    EXPECT_EQ(before, 7);
    EXPECT_FALSE(checkpointReadAt(fd, &before, 1, size));
    munmap(mem, size);
    fclose(file);
}

#if HAVE_ZSTD
TEST(CheckpointDelta, SingleChecksummedFrame)
{
    std::vector<uint8_t> raw(8192, 42), mem(12288);
    std::vector<uint8_t> frame(ZSTD_compressBound(raw.size()));
    auto *ctx = ZSTD_createCCtx();
    ASSERT_NE(ctx, nullptr);
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_checksumFlag, 1);
    auto len = ZSTD_compress2(ctx, frame.data(), frame.size(), raw.data(),
                              raw.size());
    ASSERT_FALSE(ZSTD_isError(len));
    auto *file = tmpfile();
    ASSERT_NE(file, nullptr);
    const int fd = fileno(file);
    ASSERT_EQ(write(fd, frame.data(), len), ssize_t(len));
    ASSERT_EQ(write(fd, frame.data(), len), ssize_t(len));
    auto decode = [&](size_t n) {
        return restoreZstdDelta(fd, mem.data(), {5}, mem.size(), n,
                                raw.size());
    };
    EXPECT_TRUE(decode(len));
    EXPECT_EQ(mem[0], 42);
    EXPECT_EQ(mem[4096], 0);
    EXPECT_EQ(mem.back(), 42);
    EXPECT_FALSE(decode(len - 1));
    EXPECT_FALSE(decode(len + 1));
    EXPECT_FALSE(decode(2 * len));
    frame[len - 1] ^= 1;
    ASSERT_EQ(pwrite(fd, frame.data(), len, 0), ssize_t(len));
    EXPECT_FALSE(decode(len));
    len = ZSTD_compress2(ctx, frame.data(), frame.size(), nullptr, 0);
    ZSTD_freeCCtx(ctx);
    ASSERT_FALSE(ZSTD_isError(len));
    ASSERT_EQ(pwrite(fd, frame.data(), len, 0), ssize_t(len));
    EXPECT_TRUE(restoreZstdDelta(fd, mem.data(), {0}, mem.size(), len, 0));
    fclose(file);
}
#endif

} // namespace gem5::memory
