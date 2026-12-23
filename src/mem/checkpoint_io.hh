// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_CHECKPOINT_IO_HH__
#define __MEM_CHECKPOINT_IO_HH__

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

#include "config/have_zstd.hh"
#if HAVE_ZSTD
#include <zstd.h>
#endif

#include "mem/checkpoint_delta.hh"

namespace gem5::memory
{

inline bool
checkpointReadAt(int fd, void *data, size_t size, off_t pos)
{
    auto p = static_cast<uint8_t *>(data);
    while (size) {
        const auto n = pread(fd, p, size, pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        size -= n;
        pos += n;
    }
    return true;
}

inline bool
checkpointCandidate(uint64_t entry)
{
    constexpr uint64_t present = 1ULL << 63;
    constexpr uint64_t swapped = 1ULL << 62;
    constexpr uint64_t file = 1ULL << 61;
    return (entry & swapped) || ((entry & present) && !(entry & file));
}

// Only an intact private mapping of this exact immutable boot store can
// supply unchanged bytes for absent PTEs and resident file pages.
inline bool
privateBootStore(const uint8_t *memory, size_t size, int fd)
{
#ifdef __linux__
    struct stat info;
    if (sysconf(_SC_PAGESIZE) != CheckpointPageSize ||
        fstat(fd, &info) || !S_ISREG(info.st_mode) ||
        size_t(info.st_size) != size)
        return false;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    const auto addr = reinterpret_cast<uintptr_t>(memory);
    while (std::getline(maps, line)) {
        unsigned long start, end, offset, inode;
        unsigned maj, min;
        char flags[5];
        if (sscanf(line.c_str(), "%lx-%lx %4s %lx %x:%x %lu",
                   &start, &end, flags, &offset, &maj, &min, &inode) != 7)
            return false;
        if (start == addr) {
            return end - start >= size && !offset && flags[3] == 'p' &&
                   inode == info.st_ino && makedev(maj, min) == info.st_dev;
        }
    }
#endif
    return false;
}

inline std::vector<uint8_t>
checkpointPrivateBitmap(const uint8_t *memory, const uint8_t *base,
                        size_t size, int fd)
{
    constexpr size_t page = CheckpointPageSize;
    const auto pages = (size + page - 1) / page;
    std::vector<uint8_t> bitmap((pages + 7) / 8);
    uint64_t entries[4096];
    const auto first = reinterpret_cast<uintptr_t>(memory) / page;
    for (size_t i = 0; i < pages; ) {
        const size_t count = std::min<size_t>(4096, pages - i);
        if (!checkpointReadAt(fd, entries, count * sizeof(uint64_t),
                              (first + i) * sizeof(uint64_t)))
            return checkpointBitmap(memory, base, size);
        for (size_t j = 0; j < count; ++j, ++i) {
            const size_t off = i * page;
            if (checkpointCandidate(entries[j]) &&
                std::memcmp(memory + off, base + off,
                            std::min(page, size - off)))
                bitmap[i / 8] |= uint8_t(1) << (i % 8);
        }
    }
    return bitmap;
}

inline std::vector<uint8_t>
checkpointChanged(const uint8_t *memory, const uint8_t *base,
                  size_t size, int base_fd)
{
    if (privateBootStore(memory, size, base_fd)) {
        int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            auto bitmap = checkpointPrivateBitmap(memory, base, size, fd);
            close(fd);
            return bitmap;
        }
    }
    return checkpointBitmap(memory, base, size);
}

// A failed MAP_FIXED can leave a hole. The caller must reinstall the
// entire base before retrying with ordinary reads.
inline bool
restoreRawDelta(int fd, uint8_t *memory,
                const std::vector<uint8_t> &bitmap, size_t size,
                bool map, int extra_flags = 0)
{
    const bool aligned = map && sysconf(_SC_PAGESIZE) == CheckpointPageSize;
    size_t pos = 0;
    bool ok = true;
    visitCheckpointDelta(bitmap, size, [&](size_t off, size_t bytes) {
        if (!ok)
            return;
        auto *address = memory + off;
        if (aligned && bytes >= 65536 && bytes % CheckpointPageSize == 0 &&
            pos % CheckpointPageSize == 0 &&
            reinterpret_cast<uintptr_t>(address) % CheckpointPageSize == 0) {
            ok = mmap(address, bytes, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_FIXED | extra_flags, fd, pos)
                 == address;
        } else {
            ok = checkpointReadAt(fd, address, bytes, pos);
        }
        pos += bytes;
    });
    return ok;
}

#if HAVE_ZSTD
// Decode exactly one checksummed frame. Never allocate the full payload.
inline bool
restoreZstdDelta(int fd, uint8_t *memory,
                 const std::vector<uint8_t> &bitmap, size_t size,
                 size_t stored, size_t expected)
{
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)>
        ctx(ZSTD_createDCtx(), ZSTD_freeDCtx);
    std::vector<uint8_t> input(ZSTD_DStreamInSize());
    if (!ctx || stored < 5 ||
        ZSTD_isError(ZSTD_DCtx_setParameter(ctx.get(), ZSTD_d_windowLogMax,
                                            23)))
        return false;
    size_t pos = 0;
    ZSTD_inBuffer in{input.data(), 0, 0};
    bool ended = false;
    auto pump = [&](ZSTD_outBuffer &out) {
        if (in.pos == in.size && pos < stored) {
            in.size = std::min(input.size(), stored - pos);
            in.pos = 0;
            if (!checkpointReadAt(fd, input.data(), in.size, pos))
                return false;
            if (!pos && (!(input[4] & 4) ||
                ZSTD_getFrameContentSize(input.data(), in.size) != expected))
                return false;
            pos += in.size;
        }
        const auto before = in.pos;
        const auto written = out.pos;
        auto ret = ZSTD_decompressStream(ctx.get(), &out, &in);
        ended = ret == 0;
        return !ZSTD_isError(ret) &&
               (ended || in.pos != before || out.pos != written);
    };
    bool ok = true;
    visitCheckpointDelta(bitmap, size, [&](size_t off, size_t bytes) {
        ZSTD_outBuffer out{memory + off, bytes, 0};
        while (ok && out.pos < bytes)
            ok = !ended && pump(out);
    });
    uint8_t extra;
    ZSTD_outBuffer tail{&extra, 1, 0};
    while (ok && !ended)
        ok = pump(tail) && !tail.pos;
    return ok && pos == stored && in.pos == in.size;
}
#endif

} // namespace gem5::memory

#endif
