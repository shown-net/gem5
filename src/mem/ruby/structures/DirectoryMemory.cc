/*
 * Copyright (c) 2017,2019 ARM Limited
 * All rights reserved.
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
 * Copyright (c) 1999-2008 Mark D. Hill and David A. Wood
 * Copyright (c) 2017 Google Inc.
 * All rights reserved.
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

#include "mem/ruby/structures/DirectoryMemory.hh"

#include <utility>

#include "base/addr_range.hh"
#include "base/intmath.hh"
#include "debug/RubyCache.hh"
#include "debug/RubyStats.hh"
#include "mem/ruby/slicc_interface/RubySlicc_Util.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "sim/system.hh"

namespace gem5
{

namespace ruby
{

DirectoryMemory::DirectoryMemory(const Params &p)
    : SimObject(p), addrRanges(p.addr_ranges.begin(), p.addr_ranges.end())
{
    for (const auto &r: addrRanges) {
        m_size_bytes += r.size();
    }
    m_block_size = p.block_size;
    m_ruby_system = p.ruby_system;
}

void
DirectoryMemory::init()
{
    m_num_entries = m_size_bytes / m_block_size;
    pages.resize(divCeil(m_num_entries, EntriesPerPage));
}

bool
DirectoryMemory::isPresent(Addr address)
{
    for (const auto& r: addrRanges) {
        if (r.contains(address)) {
            return true;
        }
    }
    return false;
}

uint64_t
DirectoryMemory::mapAddressToLocalIdx(Addr address)
{
    uint64_t ret = 0;
    for (const auto& r: addrRanges) {
        if (r.contains(address)) {
            ret += r.getOffset(address);
            break;
        }
        ret += r.size();
    }
    return ret >> (floorLog2(m_block_size));
}

AbstractCacheEntry*
DirectoryMemory::lookup(Addr address)
{
    assert(isPresent(address));
    DPRINTF(RubyCache, "Looking up address: %#x\n", address);

    const auto idx = mapAddressToLocalIdx(address);
    assert(idx < m_num_entries);
    const auto &page = pages[idx / EntriesPerPage];
    return page ? (*page)[idx % EntriesPerPage].get() : nullptr;
}

AbstractCacheEntry*
DirectoryMemory::allocate(Addr address, AbstractCacheEntry *entry)
{
    return bind(address, Slot(entry));
}

AbstractCacheEntry*
DirectoryMemory::bind(Addr address, Slot entry)
{
    assert(isPresent(address));
    DPRINTF(RubyCache, "Looking up address: %#x\n", address);
    const auto idx = mapAddressToLocalIdx(address);
    assert(idx < m_num_entries);
    auto &page = pages[idx / EntriesPerPage];
    if (!page)
        page = std::make_unique<Page>();
    auto &slot = (*page)[idx % EntriesPerPage];
    assert(!slot);
    entry->changePermission(AccessPermission_Read_Only);
    entry->initBlockSize(m_block_size);
    entry->setRubySystem(m_ruby_system);
    slot = std::move(entry);
    return slot.get();
}

DirectoryMemory::Slot
DirectoryMemory::unbind(Addr address)
{
    assert(isPresent(address));
    DPRINTF(RubyCache, "Removing entry for address: %#x\n", address);
    const auto idx = mapAddressToLocalIdx(address);
    assert(idx < m_num_entries);
    auto &page = pages[idx / EntriesPerPage];
    assert(page && (*page)[idx % EntriesPerPage]);
    return std::move((*page)[idx % EntriesPerPage]);
}

void
DirectoryMemory::deallocate(Addr address)
{
    unbind(address);
}

void
DirectoryMemory::recycle(Addr address)
{
    idle.push_back(unbind(address));
}

AbstractCacheEntry*
DirectoryMemory::reuse(Addr address)
{
    assert(hasIdleEntry());
    auto entry = std::move(idle.back());
    idle.pop_back();
    return bind(address, std::move(entry));
}

void
DirectoryMemory::print(std::ostream& out) const
{
}

void
DirectoryMemory::recordRequestType(DirectoryRequestType requestType) {
    DPRINTF(RubyStats, "Recorded statistic: %s\n",
            DirectoryRequestType_to_string(requestType));
}

} // namespace ruby
} // namespace gem5
