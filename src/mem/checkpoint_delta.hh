// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_CHECKPOINT_DELTA_HH__
#define __MEM_CHECKPOINT_DELTA_HH__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace gem5::memory
{

inline constexpr size_t CheckpointPageSize = 4096;

inline std::vector<uint8_t>
checkpointBitmap(const uint8_t *memory, const uint8_t *base, size_t size)
{
    const size_t pages = (size + CheckpointPageSize - 1) / CheckpointPageSize;
    std::vector<uint8_t> bitmap((pages + 7) / 8);
    for (size_t page = 0; page < pages; ++page) {
        const size_t offset = page * CheckpointPageSize;
        const size_t bytes = std::min(CheckpointPageSize, size - offset);
        if (std::memcmp(memory + offset, base + offset, bytes))
            bitmap[page / 8] |= uint8_t(1) << (page % 8);
    }
    return bitmap;
}

template <class Visit>
void
visitCheckpointDelta(const std::vector<uint8_t> &bitmap, size_t size,
                     Visit visit)
{
    const size_t pages = (size + CheckpointPageSize - 1) / CheckpointPageSize;
    if (bitmap.size() != (pages + 7) / 8 ||
        (pages % 8 && (bitmap.back() >> (pages % 8))))
        throw std::invalid_argument("invalid checkpoint page bitmap");
    for (size_t page = 0; page < pages; ++page) {
        if (bitmap[page / 8] & (uint8_t(1) << (page % 8))) {
            const size_t offset = page * CheckpointPageSize;
            visit(offset, std::min(CheckpointPageSize, size - offset));
        }
    }
}

inline size_t
checkpointDeltaSize(const std::vector<uint8_t> &bitmap, size_t size)
{
    size_t bytes = 0;
    visitCheckpointDelta(bitmap, size,
        [&](size_t, size_t count) { bytes += count; });
    return bytes;
}

} // namespace gem5::memory

#endif
