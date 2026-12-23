/*
 * Copyright (c) 2021 ARM Limited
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

#include "mem/ruby/common/DataBlock.hh"

#include <cstring>
#include <utility>

#include "mem/ruby/common/Address.hh"
#include "mem/ruby/common/WriteMask.hh"

namespace gem5
{

namespace ruby
{

DataBlock::DataBlock(const DataBlock &cp)
{
    *this = cp;
}

void
DataBlock::appendAtomicLog(const DataBlock &source)
{
    for (const auto &image : source.m_atomicLog) {
        auto copy = std::make_unique_for_overwrite<uint8_t[]>(m_block_size);
        std::memcpy(copy.get(), image.get(), m_block_size);
        m_atomicLog.push_back(std::move(copy));
    }
}

void
DataBlock::alloc()
{
    assert(!m_alloc);

    if (!m_block_size) {
        return;
    }

    m_data = new uint8_t[m_block_size];
    m_alloc = true;
    clear();
}

void
DataBlock::realloc(int blk_size)
{
    // Each saved atomic return has the size of the old block.
    m_atomicLog.clear();
    m_block_size = blk_size;
    assert(m_block_size > 0);

    if (m_alloc) {
        delete [] m_data;
        m_alloc = false;
    }
    alloc();
}

void
DataBlock::clear()
{
    assert(m_alloc);
    assert(m_block_size > 0);
    memset(m_data, 0, m_block_size);
}

bool
DataBlock::equal(const DataBlock& obj) const
{
    if (m_block_size != obj.m_block_size)
        return false;
    if (!m_block_size)
        return true;
    assert(m_data && obj.m_data);
    size_t block_bytes = m_block_size;
    // Check that the block contents match
    if (memcmp(m_data, obj.m_data, block_bytes)) {
        return false;
    }
    if (m_atomicLog.size() != obj.m_atomicLog.size()) {
        return false;
    }
    auto other = obj.m_atomicLog.begin();
    for (const auto &image : m_atomicLog) {
        if (memcmp(image.get(), other->get(), block_bytes)) {
            return false;
        }
        ++other;
    }
    return true;
}

void
DataBlock::copyPartial(const DataBlock &dblk, const WriteMask &mask)
{
    assert(m_alloc);
    assert(m_block_size > 0);
    for (int i = 0; i < m_block_size; i++) {
        if (mask.getMask(i, 1)) {
            m_data[i] = dblk.m_data[i];
        }
    }
}

void
DataBlock::atomicPartial(const DataBlock &dblk, const WriteMask &mask,
        bool isAtomicNoReturn)
{
    assert(m_alloc);
    assert(m_block_size > 0);
    for (int i = 0; i < m_block_size; i++) {
        m_data[i] = dblk.m_data[i];
    }
    mask.performAtomic(m_data, m_atomicLog, isAtomicNoReturn);
}

void
DataBlock::print(std::ostream& out) const
{
    assert(m_alloc);
    assert(m_block_size > 0);
    int size = m_block_size;
    out << "[ ";
    for (int i = 0; i < size; i++) {
        out << std::setw(2) << std::setfill('0') << std::hex
            << "0x" << (int)m_data[i] << " " << std::setfill(' ');
    }
    out << std::dec << "]" << std::flush;
}

int
DataBlock::numAtomicLogEntries() const
{
    return m_atomicLog.size();
}
uint8_t*
DataBlock::popAtomicLogEntryFront()
{
    assert(m_atomicLog.size() > 0);
    auto *ret = m_atomicLog.front().release();
    m_atomicLog.pop_front();
    return ret;
}
void
DataBlock::clearAtomicLogEntries()
{
    assert(m_alloc);
    m_atomicLog.clear();
}

const uint8_t*
DataBlock::getData(int offset, int len) const
{
    assert(m_alloc);
    assert(m_block_size > 0);
    assert(offset + len <= m_block_size);
    return &m_data[offset];
}

uint8_t*
DataBlock::getDataMod(int offset)
{
    assert(m_alloc);
    return &m_data[offset];
}

void
DataBlock::setData(const uint8_t *data, int offset, int len)
{
    assert(m_alloc);
    memcpy(&m_data[offset], data, len);
}

void
DataBlock::setData(PacketPtr pkt)
{
    assert(m_alloc);
    assert(m_block_size > 0);
    int offset = getOffset(pkt->getAddr(), floorLog2(m_block_size));
    assert(offset + pkt->getSize() <= m_block_size);
    pkt->writeData(&m_data[offset]);
}

DataBlock &
DataBlock::operator=(const DataBlock &obj)
{
    if (this == &obj)
        return *this;

    if (!m_alloc || m_block_size != obj.m_block_size) {
        const int size = obj.m_block_size;
        auto *data = size ? new uint8_t[size] : nullptr;
        if (m_alloc)
            delete [] m_data;
        m_data = data;
        m_block_size = size;
        m_alloc = data != nullptr;
    }
    m_atomicLog.clear();
    if (!m_block_size)
        return *this;
    std::memcpy(m_data, obj.m_data, m_block_size);
    appendAtomicLog(obj);
    return *this;
}

} // namespace ruby
} // namespace gem5
