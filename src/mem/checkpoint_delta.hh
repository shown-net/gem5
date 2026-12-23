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
    // Adjacent changed pages are consecutive both in RAM and on disk.
    // Coalesce only within this store, including a possible short last page.
    const auto changed = [&](size_t page) {
        return bitmap[page / 8] & (uint8_t(1) << (page % 8));
    };
    for (size_t page = 0; page < pages;) {
        if (!changed(page)) {
            ++page;
            continue;
        }
        const size_t offset = page * CheckpointPageSize;
        do {
            ++page;
        } while (page < pages && changed(page));
        const size_t end = page == pages ? size : page * CheckpointPageSize;
        visit(offset, end - offset);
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
