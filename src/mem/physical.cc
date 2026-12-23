/*
 * Copyright (c) 2012, 2014, 2018 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "mem/physical.hh"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

#include "base/intmath.hh"
#include "base/trace.hh"
#include "debug/AddrRanges.hh"
#include "debug/Checkpoint.hh"
#include "mem/abstract_mem.hh"
#include "mem/checkpoint_io.hh"
#include "sim/serialize.hh"
#include "sim/sim_exit.hh"

/**
 * On Linux, MAP_NORESERVE allow us to simulate a very large memory
 * without committing to actually providing the swap space on the
 * host. On FreeBSD or OSX the MAP_NORESERVE flag does not exist,
 * so simply make it 0.
 */
#if defined(__APPLE__) || defined(__FreeBSD__)
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#endif

namespace gem5
{

namespace memory
{

PhysicalMemory::PhysicalMemory(const std::string &_name,
                               const std::vector<AbstractMemory *> &_memories,
                               bool mmap_using_noreserve,
                               const std::string &shared_backstore,
                               bool auto_unlink_shared_backstore,
                               bool is_sparse_restore,
                               bool sparse_checkpoint,
                               const std::string &checkpoint_base)
    : _name(_name),
      size(0),
      mmapUsingNoReserve(mmap_using_noreserve),
      sharedBackstore(shared_backstore),
      sharedBackstoreSize(0),
      pageSize(sysconf(_SC_PAGE_SIZE)),
      isSparseRestore(is_sparse_restore),
      sparseCheckpoint(sparse_checkpoint),
      checkpointBase(checkpoint_base)
{
    fatal_if((sparseCheckpoint || !checkpointBase.empty()) &&
             !sharedBackstore.empty(),
             "Sparse checkpoints require private backing");
    // Register cleanup callback if requested.
    if (auto_unlink_shared_backstore && !sharedBackstore.empty()) {
        registerExitCallback([=]() { shm_unlink(shared_backstore.c_str()); });
    }

    if (mmap_using_noreserve)
        warn("Not reserving swap space. May cause SIGSEGV on actual usage\n");

    // add the memories from the system to the address map as
    // appropriate
    for (const auto& m : _memories) {
        // only add the memory if it is part of the global address map
        if (m->isInAddrMap()) {
            memories.push_back(m);

            // calculate the total size once and for all
            size += m->size();

            // add the range to our interval tree and make sure it does not
            // intersect an existing range
            fatal_if(addrMap.insert(m->getAddrRange(), m) == addrMap.end(),
                     "Memory address range for %s is overlapping\n",
                     m->name());

            const auto &sub_ranges = m->getAddrRange().subRanges();
            panic_if(sub_ranges.empty(), "Memory range has no subranges\n");
            validAddrMap.insert(validAddrMap.end(), sub_ranges.begin(),
                                sub_ranges.end());
        } else {
            // this type of memory is used e.g. as reference memory by
            // Ruby, and they also needs a backing store, but should
            // not be part of the global address map
            DPRINTF(AddrRanges,
                    "Skipping memory %s that is not in global address map\n",
                    m->name());

            // sanity check
            fatal_if(m->getAddrRange().interleaved(),
                     "Memory %s that is not in the global address map cannot "
                     "be interleaved\n", m->name());

            // simply do it independently, also note that this kind of
            // memories are allowed to overlap in the logic address
            // map
            std::vector<AbstractMemory*> unmapped_mems{m};
            createBackingStore(m->getAddrRange(), unmapped_mems,
                               m->isConfReported(), m->isInAddrMap(),
                               m->isKvmMap());
        }
    }

    // iterate over the increasing addresses and chunks of contiguous
    // space to be mapped to backing store, create it and inform the
    // memories
    std::vector<AddrRange> intlv_ranges;
    std::vector<AbstractMemory*> curr_memories;
    for (const auto& r : addrMap) {
        // simply skip past all memories that are null and hence do
        // not need any backing store
        if (r.second->isNull()) {
            continue;
        }

        // if the range is interleaved then save it for now
        if (r.first.interleaved()) {
            // if we already got interleaved ranges that are not
            // part of the same range, then first do a merge
            // before we add the new one
            if (!intlv_ranges.empty() &&
                !intlv_ranges.back().mergesWith(r.first)) {
                AddrRange merged_range(intlv_ranges);

                AbstractMemory *f = curr_memories.front();
                for (const auto &c : curr_memories) {
                    if (f->isConfReported() != c->isConfReported() ||
                        f->isInAddrMap() != c->isInAddrMap() ||
                        f->isKvmMap() != c->isKvmMap()) {
                        fatal("Inconsistent flags in an interleaved "
                              "range\n");
                    }
                }

                createBackingStore(merged_range, curr_memories,
                                   f->isConfReported(), f->isInAddrMap(),
                                   f->isKvmMap());

                intlv_ranges.clear();
                curr_memories.clear();
            }
            intlv_ranges.push_back(r.first);
            curr_memories.push_back(r.second);
        } else {
            std::vector<AbstractMemory *> single_memory{r.second};
            createBackingStore(r.first, single_memory,
                               r.second->isConfReported(),
                               r.second->isInAddrMap(), r.second->isKvmMap());
        }
    }

    // if there is still interleaved ranges waiting to be merged, go
    // ahead and do it
    if (!intlv_ranges.empty()) {
        AddrRange merged_range(intlv_ranges);

        AbstractMemory *f = curr_memories.front();
        for (const auto& c : curr_memories)
            if (f->isConfReported() != c->isConfReported() ||
                f->isInAddrMap() != c->isInAddrMap() ||
                f->isKvmMap() != c->isKvmMap())
                fatal("Inconsistent flags in an interleaved "
                      "range\n");

        createBackingStore(merged_range, curr_memories,
                           f->isConfReported(), f->isInAddrMap(),
                           f->isKvmMap());
    }

    warn_if(validAddrMap.empty(),
            "No valid address ranges found in physical memory\n");

    // Clean up the valid address map
    // 1. Sort: Pairs are compared by 'first', then 'second'
    std::sort(validAddrMap.begin(), validAddrMap.end());
    // 2. Unique: Move consecutive identical duplicates to the end
    auto last = std::unique(validAddrMap.begin(), validAddrMap.end());
    // 3. Erase: Shrink the vector to remove the "garbage" at the end
    validAddrMap.erase(last, validAddrMap.end());

    if (debug::AddrRanges) {
        for (const auto &r : validAddrMap) {
            DPRINTF(AddrRanges, "Valid address range: %#x - %#x\n", r.first,
                    r.second);
        }
    }
}

void
PhysicalMemory::createBackingStore(
    AddrRange range, const std::vector<AbstractMemory *> &_memories,
    bool conf_table_reported, bool in_addr_map, bool kvm_map)
{
    if (range.isSparse()) {
        // If it's sparse, then create a separate backing store for each
        // subrange. We assume that by this point the subranges are not
        // interleaved.
        for (auto const &r : range.subRanges()) {
            createBackingStore(AddrRange(r.first, r.second), _memories,
                               conf_table_reported, in_addr_map, kvm_map);
        }
        return;
    }

    panic_if(range.interleaved(),
             "Cannot create backing store for interleaved range %s\n",
             range.to_string());

    // perform the actual mmap
    DPRINTF(AddrRanges, "Creating backing store for range %s with size %d\n",
            range.to_string(), range.size());

    int shm_fd;
    int map_flags;
    off_t map_offset;

    if (sharedBackstore.empty()) {
        shm_fd = -1;
        map_flags =  MAP_ANON | MAP_PRIVATE;
        map_offset = 0;
    } else {
        // Newly create backstore will be located after previous one.
        map_offset = sharedBackstoreSize;
        // mmap requires the offset to be multiple of page, so we need to
        // upscale the range size.
        sharedBackstoreSize += roundUp(range.size(), pageSize);
        DPRINTF(AddrRanges, "Sharing backing store as %s at offset %llu\n",
                sharedBackstore.c_str(), (uint64_t)map_offset);
        shm_fd = shm_open(sharedBackstore.c_str(), O_CREAT | O_RDWR, 0666);
        if (shm_fd == -1)
               panic("Shared memory failed");
        if (ftruncate(shm_fd, sharedBackstoreSize))
               panic("Setting size of shared memory failed");
        map_flags = MAP_SHARED;
    }

    // to be able to simulate very large memories, the user can opt to
    // pass noreserve to mmap
    if (mmapUsingNoReserve) {
        map_flags |= MAP_NORESERVE;
    }

    uint8_t* pmem = (uint8_t*) mmap(NULL, range.size(),
                                    PROT_READ | PROT_WRITE,
                                    map_flags, shm_fd, map_offset);

    if (pmem == (uint8_t*) MAP_FAILED) {
        perror("mmap");
        fatal("Could not mmap %d bytes for range %s!\n", range.size(),
              range.to_string());
    }

    // remember this backing store so we can checkpoint it and unmap
    // it appropriately
    backingStore.emplace_back(range, pmem,
                              conf_table_reported, in_addr_map, kvm_map,
                              shm_fd, map_offset);

    // point the memories to their backing store
    for (const auto& m : _memories) {
        DPRINTF(AddrRanges, "Mapping memory %s to backing store\n", m->name());
        m->setBackingStore(pmem, range);
    }
}

PhysicalMemory::~PhysicalMemory()
{
    // unmap the backing store
    for (auto& s : backingStore)
        munmap((char*)s.pmem, s.range.size());
}

bool
PhysicalMemory::isMemAddr(Addr addr) const
{
    // This is a hot function. Instead of doing anything fancy, since we always
    // have few ranges, we have simple linear scan of the non-interleaved
    // address ranges.
    for (const auto &range : validAddrMap) {
        if (addr >= range.first && addr < range.second) {
            return true;
        }
        if (addr < range.first) {
            return false;
        }
    }
    return false;
}

AddrRangeList
PhysicalMemory::getConfAddrRanges() const
{
    // this could be done once in the constructor, but since it is unlikely to
    // be called more than once the iteration should not be a problem
    AddrRangeList ranges;
    std::vector<AddrRange> intlv_ranges;
    for (const auto& r : addrMap) {
        if (r.second->isConfReported()) {
            // if the range is interleaved then save it for now
            if (r.first.interleaved()) {
                // if we already got interleaved ranges that are not
                // part of the same range, then first do a merge
                // before we add the new one
                if (!intlv_ranges.empty() &&
                    !intlv_ranges.back().mergesWith(r.first)) {
                    ranges.push_back(AddrRange(intlv_ranges));
                    intlv_ranges.clear();
                }
                intlv_ranges.push_back(r.first);
            } else {
                // keep the current range
                ranges.push_back(r.first);
            }
        }
    }

    // if there is still interleaved ranges waiting to be merged,
    // go ahead and do it
    if (!intlv_ranges.empty()) {
        ranges.push_back(AddrRange(intlv_ranges));
    }

    return ranges;
}

void
PhysicalMemory::access(PacketPtr pkt)
{
    assert(pkt->isRequest());
    const auto& m = addrMap.contains(pkt->getAddrRange());
    assert(m != addrMap.end());
    m->second->access(pkt);
}

void
PhysicalMemory::functionalAccess(PacketPtr pkt)
{
    assert(pkt->isRequest());
    const auto& m = addrMap.contains(pkt->getAddrRange());
    assert(m != addrMap.end());
    m->second->functionalAccess(pkt);
}

void
PhysicalMemory::serialize(CheckpointOut &cp) const
{
    // serialize all the locked addresses and their context ids
    std::vector<Addr> lal_addr;
    std::vector<ContextID> lal_cid;

    for (auto& m : memories) {
        const std::list<LockedAddr>& locked_addrs = m->getLockedAddrList();
        for (const auto& l : locked_addrs) {
            lal_addr.push_back(l.addr);
            lal_cid.push_back(l.contextId);
        }
    }

    SERIALIZE_CONTAINER(lal_addr);
    SERIALIZE_CONTAINER(lal_cid);

    // serialize the backing stores
    unsigned int nbr_of_stores = backingStore.size();
    SERIALIZE_SCALAR(nbr_of_stores);

    unsigned int store_id = 0;
    // store each backing store memory segment in a file
    for (auto& s : backingStore) {
        ScopedCheckpointSection sec(cp, csprintf("store%d", store_id));
        serializeStore(cp, store_id++, s.range, s.pmem);
    }
}

// These stores are immutable inputs for independent MAP_PRIVATE restores.
// Never truncate an existing image, which may itself still be mapped.
// Holes are zero-filled by the filesystem, including a partial final page.
static void
writeSparseStore(const std::string &path, const uint8_t *memory, Addr size)
{
    const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL,
                        S_IRUSR);
    fatal_if(fd < 0 || ftruncate(fd, size),
             "Cannot create sparse physical memory image %s", path);
    static constexpr uint8_t zero[4096]{};
    Addr start = 0;
    auto flush = [&](Addr end) {
        while (start < end) {
            const auto bytes = pwrite(fd, memory + start, end - start, start);
            if (bytes < 0 && errno == EINTR)
                continue;
            fatal_if(bytes <= 0, "Write failure in physical image %s", path);
            start += bytes;
        }
    };
    for (Addr pos = 0; pos < size; ) {
        const auto count = std::min<Addr>(sizeof(zero), size - pos);
        if (std::memcmp(memory + pos, zero, count) == 0) {
            flush(pos);
            start = pos + count;
        }
        pos += count;
    }
    flush(size);
    fatal_if(close(fd), "Close failure in physical image %s", path);
}

static uint8_t *
mapCheckpointStore(const std::string &path, Addr size, uint8_t *address = nullptr,
                   bool noreserve = false, int *source = nullptr)
{
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat info;
    fatal_if(fd < 0 || fstat(fd, &info) || !S_ISREG(info.st_mode) ||
             info.st_size < 0 || Addr(info.st_size) != size,
             "Invalid checkpoint base %s (expected %llu bytes)", path, size);
    const int flags = MAP_PRIVATE | (address ? MAP_FIXED : 0) |
        (noreserve ? MAP_NORESERVE : 0);
    void *mapped = mmap(address, size, PROT_READ | (address ? PROT_WRITE : 0),
                        flags, fd, 0);
    if (source)
        *source = fd;
    else
        close(fd);
    fatal_if(mapped == MAP_FAILED || (address && mapped != address),
             "Cannot map checkpoint base %s", path);
    return static_cast<uint8_t *>(mapped);
}

static void
checkpointTransfer(int fd, uint8_t *buffer, size_t size, bool writing,
                   const std::string &path)
{
    while (size) {
        const auto count = writing ? write(fd, buffer, size) :
                                     read(fd, buffer, size);
        if (count < 0 && errno == EINTR)
            continue;
        fatal_if(count <= 0, "Checkpoint transfer failed in %s", path);
        buffer += count;
        size -= count;
    }
}

void
PhysicalMemory::serializeStore(CheckpointOut &cp, unsigned int store_id,
                               AddrRange range, uint8_t* pmem) const
{
    // we cannot use the address range for the name as the
    // memories that are not part of the address map can overlap
    std::string filename =
        name() + ".store" + std::to_string(store_id) + ".pmem";
    if (!checkpointBase.empty())
        filename += ".delta";
    else if (sparseCheckpoint)
        filename += ".raw";
    Addr range_size = range.size();

    DPRINTF(Checkpoint, "Serializing physical memory %s with size %d\n",
            filename, range_size);

    SERIALIZE_SCALAR(store_id);
    SERIALIZE_SCALAR(filename);
    SERIALIZE_SCALAR(range_size);

    // write memory file
    std::string filepath = CheckpointIn::dir() + "/" + filename.c_str();
    if (!checkpointBase.empty()) {
        unsigned delta_format = 1;
        std::string delta_base = checkpointBase + "/" + name() + ".store" +
            std::to_string(store_id) + ".pmem.raw";
        std::string bitmap_filename = filename + ".bitmap";
        SERIALIZE_SCALAR(delta_format);
        SERIALIZE_SCALAR(delta_base);
        SERIALIZE_SCALAR(bitmap_filename);
        int base_fd;
        auto *base = mapCheckpointStore(delta_base, range_size, nullptr,
                                        false, &base_fd);
        auto bitmap = checkpointChanged(pmem, base, range_size, base_fd);
        close(base_fd);
        munmap(base, range_size);
        const int fd = open(filepath.c_str(),
            O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, S_IRUSR);
        const std::string bitmap_path = CheckpointIn::dir() + "/" +
                                       bitmap_filename;
        const int index = open(bitmap_path.c_str(),
            O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, S_IRUSR);
        fatal_if(fd < 0 || index < 0, "Cannot create checkpoint delta %s",
                 filepath);
        checkpointTransfer(index, bitmap.data(), bitmap.size(), true,
                           bitmap_path);
        visitCheckpointDelta(bitmap, range_size, [&](size_t off, size_t bytes) {
            checkpointTransfer(fd, pmem + off, bytes, true, filepath);
        });
        fatal_if(close(index) || close(fd), "Cannot close delta %s", filepath);
        return;
    }
    if (sparseCheckpoint)
        return writeSparseStore(filepath, pmem, range_size);
    gzFile compressed_mem = gzopen(filepath.c_str(), "wb");
    if (compressed_mem == NULL)
        fatal("Can't open physical memory checkpoint file '%s'\n",
              filename);

    uint64_t pass_size = 0;

    // gzwrite fails if (int)len < 0 (gzwrite returns int)
    for (uint64_t written = 0; written < range.size();
         written += pass_size) {
        pass_size = (uint64_t)INT_MAX < (range.size() - written) ?
            (uint64_t)INT_MAX : (range.size() - written);

        if (gzwrite(compressed_mem, pmem + written,
                    (unsigned int) pass_size) != (int) pass_size) {
            fatal("Write failed on physical memory checkpoint file '%s'\n",
                  filename);
        }
    }

    // close the compressed stream and check that the exit status
    // is zero
    if (gzclose(compressed_mem))
        fatal("Close failed on physical memory checkpoint file '%s'\n",
              filename);

}

void
PhysicalMemory::unserialize(CheckpointIn &cp)
{
    // unserialize the locked addresses and map them to the
    // appropriate memory controller
    std::vector<Addr> lal_addr;
    std::vector<ContextID> lal_cid;
    UNSERIALIZE_CONTAINER(lal_addr);
    UNSERIALIZE_CONTAINER(lal_cid);
    for (size_t i = 0; i < lal_addr.size(); ++i) {
        const auto& m = addrMap.contains(lal_addr[i]);
        m->second->addLockedAddr(LockedAddr(lal_addr[i], lal_cid[i]));
    }

    // unserialize the backing stores
    unsigned int nbr_of_stores;
    UNSERIALIZE_SCALAR(nbr_of_stores);

    for (unsigned int i = 0; i < nbr_of_stores; ++i) {
        ScopedCheckpointSection sec(cp, csprintf("store%d", i));
        unserializeStore(cp);
    }

}

void
PhysicalMemory::unserializeStore(CheckpointIn &cp)
{
    const uint32_t chunk_size = 16384;

    unsigned int store_id;
    UNSERIALIZE_SCALAR(store_id);

    std::string filename;
    UNSERIALIZE_SCALAR(filename);
    std::string filepath = cp.getCptDir() + "/" + filename;

    // we've already got the actual backing store mapped
    fatal_if(store_id >= backingStore.size(),
             "Unknown physical store %u in %s", store_id, filename);
    uint8_t* pmem = backingStore[store_id].pmem;
    AddrRange range = backingStore[store_id].range;

    Addr range_size;
    UNSERIALIZE_SCALAR(range_size);

    DPRINTF(Checkpoint, "Unserializing physical memory %s with size %d\n",
            filename, range_size);

    if (range_size != range.size())
        fatal("Memory range size has changed! Saw %lld, expected %lld\n",
              range_size, range.size());

    const bool zstd = filename.ends_with(".pmem.delta.zst");
    if (zstd || filename.ends_with(".pmem.delta")) {
        unsigned delta_format;
        std::string delta_base, bitmap_filename;
        UNSERIALIZE_SCALAR(delta_format);
        UNSERIALIZE_SCALAR(delta_base);
        UNSERIALIZE_SCALAR(bitmap_filename);
        fatal_if(delta_format != (zstd ? 2U : 1U) || !sharedBackstore.empty(),
                 "Unsupported checkpoint delta %s", filename);
        const size_t pages = (range_size + CheckpointPageSize - 1) /
                             CheckpointPageSize;
        std::vector<uint8_t> bitmap((pages + 7) / 8);
        const std::string index_path = cp.getCptDir() + "/" + bitmap_filename;
        const int index = open(index_path.c_str(), O_RDONLY | O_CLOEXEC);
        const int fd = open(filepath.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat index_info, data_info;
        fatal_if(index < 0 || fd < 0 || fstat(index, &index_info) ||
                 fstat(fd, &data_info) || !S_ISREG(data_info.st_mode) ||
                 !S_ISREG(index_info.st_mode) || data_info.st_size < 0 ||
                 index_info.st_size != static_cast<off_t>(bitmap.size()),
                 "Invalid checkpoint delta files %s", filename);
        checkpointTransfer(index, bitmap.data(), bitmap.size(), false,
                           index_path);
        close(index);
        size_t bytes = 0;
        try {
            bytes = checkpointDeltaSize(bitmap, range_size);
        } catch (const std::invalid_argument &error) {
            fatal("%s: %s", filename, error.what());
        }
        fatal_if(!zstd && data_info.st_size != static_cast<off_t>(bytes),
                 "Truncated or oversized checkpoint delta %s", filename);
        mapCheckpointStore(delta_base, range_size, pmem, mmapUsingNoReserve);
        if (zstd) {
#if HAVE_ZSTD
            fatal_if(!restoreZstdDelta(fd, pmem, bitmap, range_size,
                                      data_info.st_size, bytes),
                     "Invalid Zstd checkpoint delta %s", filename);
#else
            fatal("Zstd support required for checkpoint %s", filename);
#endif
        } else if (!restoreRawDelta(fd, pmem, bitmap, range_size, true,
                                    mmapUsingNoReserve ? MAP_NORESERVE : 0)) {
            mapCheckpointStore(delta_base, range_size, pmem,
                               mmapUsingNoReserve);
            fatal_if(!restoreRawDelta(fd, pmem, bitmap, range_size, false),
                     "Cannot read checkpoint delta %s", filename);
        }
        close(fd);
        return;
    }

    // A batch may materialize this particular store once. Retain the
    // addresses installed in AbstractMemory and KVM, but let the host
    // share untouched pages between independent restores. MAP_FIXED is
    // confined to the anonymous mapping allocated by createBackingStore.
    constexpr std::string_view suffix = ".pmem.raw";
    if (filename.size() >= suffix.size() &&
        filename.compare(filename.size() - suffix.size(), suffix.size(),
                         suffix) == 0) {
        fatal_if(!sharedBackstore.empty(),
                 "Private checkpoint mapping requires anonymous backing");
        const int fd = open(filepath.c_str(), O_RDONLY | O_CLOEXEC);
        fatal_if(fd < 0, "Cannot open physical memory image %s", filename);
        struct stat info;
        fatal_if(fstat(fd, &info) || !S_ISREG(info.st_mode) ||
                 info.st_size < 0 || Addr(info.st_size) != range_size,
                 "Invalid raw physical memory image %s (expected %llu bytes)",
                 filename, range_size);
        const int flags = MAP_FIXED | MAP_PRIVATE |
            (mmapUsingNoReserve ? MAP_NORESERVE : 0);
        void *mapped = mmap(pmem, range_size, PROT_READ | PROT_WRITE,
                            flags, fd, 0);
        close(fd);
        fatal_if(mapped != pmem, "Cannot map physical memory image %s",
                 filename);
        return;
    }

    gzFile compressed_mem = gzopen(filepath.c_str(), "rb");
    if (compressed_mem == NULL)
        fatal("Can't open physical memory checkpoint file '%s'", filename);
    Addr remaining = range_size;
    const auto readChunk = [&](uint8_t *destination) {
        const unsigned limit = std::min<Addr>(remaining, chunk_size);
        const int count = gzread(compressed_mem, destination, limit);
        fatal_if(count <= 0, "Short read in %s", filename);
        remaining -= count;
        return count;
    };
    if (isSparseRestore) {
        static_assert(chunk_size >= 4096 && (chunk_size % 4096 == 0),
                      "chunk_size must be a multiple of the 4KB page size");
        static_assert(
            chunk_size <= 65536,
            "chunk_size too large, smaller chunks improve sparse efficiency");

        uint8_t buffer[chunk_size];
        uint8_t zeros[chunk_size] = {0};
        while (remaining) {
            const int bytes_read = readChunk(buffer);

            bool all_zero = (memcmp(buffer, zeros, bytes_read) == 0);

            if (!all_zero) {
                memcpy(pmem, buffer, bytes_read);
            }

            pmem += bytes_read;
        }
    } else {
        while (remaining)
            pmem += readChunk(pmem);
    }

    uint8_t extra;
    fatal_if(gzread(compressed_mem, &extra, 1) != 0 || !gzeof(compressed_mem),
             "Invalid end of physical memory image %s", filename);
    if (gzclose(compressed_mem))
        fatal("Close failed on physical memory checkpoint file '%s'\n",
              filename);
}

} // namespace memory
} // namespace gem5
