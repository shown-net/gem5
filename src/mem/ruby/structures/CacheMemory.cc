/*
 * Copyright (c) 2020-2021, 2026 Arm Limited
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
 * Copyright (c) 1999-2012 Mark D. Hill and David A. Wood
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#include "mem/ruby/structures/CacheMemory.hh"

#include <algorithm>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "mem/ruby/common/SPRBankHash.hh"
#include "debug/HtmMem.hh"
#include "debug/RubyCache.hh"
#include "debug/RubyCacheTrace.hh"
#include "debug/RubyResourceStalls.hh"
#include "debug/RubyStats.hh"
#include "mem/cache/replacement_policies/weighted_lru_rp.hh"
#include "mem/ruby/common/Address.hh"
#include "mem/cache/replacement_policies/qlru_h00_m1_r0_u1_rp.hh"
#include "mem/ruby/protocol/AccessPermission.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

std::ostream&
operator<<(std::ostream& out, const CacheMemory& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

CacheMemory::CacheMemory(const Params &p)
    : SimObject(p),
    dataArray(p.dataArrayBanks, p.dataAccessLatency, p.start_index_bit),
    tagArray(p.tagArrayBanks, p.tagAccessLatency, p.start_index_bit),
    atomicALUArray(p.atomicALUs, p.atomicLatency),
    llcRequestorCount(p.llc_requestor_count),
    l1DataService(p.fill_install_bytes_per_cycle),
    speculativeL1Lookup(p.speculative_l1_lookup),
    cacheMemoryStats(this)
{
    m_cache_size = p.size;
    m_cache_assoc = p.assoc;
    m_replacementPolicy_ptr = p.replacement_policy;
    m_start_index_bit = p.start_index_bit;
    m_index_divisor = p.index_divisor;
    fatal_if(!m_index_divisor, "Cache index divisor must be positive");
    fatal_if((p.sf_num_sets == 0) != (p.sf_assoc == 0),
             "Snoop filter sets and associativity must both be zero or positive");
    sfWays = p.sf_assoc;
    sfSets.resize(p.sf_num_sets);
    m_is_instruction_only_cache = p.is_icache;
    m_resource_stalls = p.resourceStalls;
    m_block_size = p.block_size;  // may be 0 at this point. Updated in init()
    l2CacheService.setFillCapacity(p.fill_capacity);
    l1DataService.setCapacity(p.fill_capacity);
    l1DataService.setWriteCapacity(p.write_fill_capacity);
    fatal_if(p.fill_install_bytes_per_cycle == 0,
             "L1 refill bandwidth must be positive");
    if (p.fill_stats_clock)
        dataFillClock = std::make_unique<DataFillClock>(*p.fill_stats_clock);
    fatal_if(speculativeL1Lookup && !p.fill_stats_clock,
             "Speculative L1 lookup requires the core clock domain");
    m_use_occupancy = dynamic_cast<replacement_policy::WeightedLRU*>(
                                    m_replacementPolicy_ptr) ? true : false;
}

bool
CacheMemory::canAllocateFill() const
{
    return l2CacheService.canAllocateFill();
}

void
CacheMemory::allocateFill()
{
    const auto occupancy = l2CacheService.allocateFill();
    ++cacheMemoryStats.fillAllocations;
    cacheMemoryStats.fillOccupancy = occupancy;
}

void
CacheMemory::releaseFill()
{
    const auto occupancy = l2CacheService.releaseFill();
    ++cacheMemoryStats.fillCompletions;
    cacheMemoryStats.fillOccupancy = occupancy;
}

void
CacheMemory::recordFillBlocked()
{
    ++cacheMemoryStats.fillBlockedRequests;
}

void
CacheMemory::recordL1DataHitRead()
{
    ++cacheMemoryStats.l1DataHitReadRequests;
}

void
CacheMemory::recordL1DataFillRead()
{
    ++cacheMemoryStats.l1DataFillReadResponses;
}

void
CacheMemory::recordL1OrderedStore(unsigned logical_stores, unsigned enabled_bytes)
{
    ++cacheMemoryStats.l1OrderedStorePackets;
    cacheMemoryStats.l1OrderedStoreLogicalStores += logical_stores;
    cacheMemoryStats.l1OrderedStoreEnabledBytes += enabled_bytes;
}

void
CacheMemory::registerDataFillRead(PacketPtr packet, bool follower,
                                  bool has_service_source)
{
    if (l1DataService.registerFillRead(packet, follower, has_service_source)) {
        ++cacheMemoryStats.l1FillReadRegistrations;
        if (follower)
            ++cacheMemoryStats.l1FillFollowerRegistrations;
    }
}

void
CacheMemory::cancelDataFillRead(PacketPtr packet)
{
    if (l1DataService.cancelFillRead(packet))
        ++cacheMemoryStats.l1FillReadCancellations;
}

std::vector<L1DataService::FillParticipant>
CacheMemory::selectDataFillReads(Addr line)
{
    auto selected = l1DataService.selectFillReads(line);
    cacheMemoryStats.l1FillReadSelections += selected.size();
    return selected;
}

uint64_t
CacheMemory::currentDataFillCycle() const
{
    return dataFillClock ? uint64_t(dataFillClock->curCycle()) :
                           uint64_t(m_ruby_system->curCycle());
}

void
CacheMemory::accountDataFillCycles()
{
    if (!m_ruby_system) return;
    const uint64_t now = currentDataFillCycle();
    const uint64_t elapsed = now - lastDataFillCycle;
    cacheMemoryStats.dataFillDemandReadPending +=
        elapsed * l1DataService.demandReadCount();
    cacheMemoryStats.dataFillReadyEntryCycles +=
        elapsed * l1DataService.readyCount();
    if (l1DataService.demandReadCount())
        cacheMemoryStats.dataFillDemandReadPendingCycles += elapsed;
    if ((demandFillReadWaiters && !l1DataService.canAllocate(false)) ||
        (demandFillWriteWaiters && !l1DataService.canAllocate(true)))
        cacheMemoryStats.dataFillDemandWaitFullCycles += elapsed;
    if (offcoreDemandRfos) cacheMemoryStats.offcoreDemandRfoCycles += elapsed;
    lastDataFillCycle = now;
}

bool
CacheMemory::canAllocateDataFill(bool write_initiated) const
{
    return l1DataService.canAllocate(write_initiated);
}

void
CacheMemory::allocateDataFill(Addr address, bool demand_read, bool write_initiated)
{
    assert(canAllocateDataFill(write_initiated));
    accountDataFillCycles();
    l1DataService.allocate(makeLineAddress(address), demand_read, write_initiated);
    ++cacheMemoryStats.fillAllocations;
    cacheMemoryStats.fillOccupancy = l1DataService.size();
}

void
CacheMemory::markDataFillReady(Addr address)
{
    accountDataFillCycles();
    l1DataService.markReady(makeLineAddress(address));
}

void
CacheMemory::markSoftwarePrefetchFill(Addr address)
{
    l1DataService.markSoftwarePrefetch(makeLineAddress(address));
}

void
CacheMemory::observeSoftwarePrefetchHit(Addr address)
{
    if (l1DataService.fromSoftwarePrefetch(makeLineAddress(address)))
        ++cacheMemoryStats.softwarePrefetchFillHits;
}

void
CacheMemory::releaseDataFill(Addr address)
{
    accountDataFillCycles();
    l1DataService.release(makeLineAddress(address));
    ++cacheMemoryStats.fillCompletions;
    cacheMemoryStats.fillOccupancy = l1DataService.size();
}

void
CacheMemory::finishDataFill(Addr address)
{
    // Permission-only transactions do not own a data fill. The protocol
    // calls this after its data action and local callbacks, independently of
    // deallocating the coherence transaction.
    if (l1DataService.contains(makeLineAddress(address))) {
        ++cacheMemoryStats.dataFillCancellations;
        releaseDataFill(address);
    }
}

bool
CacheMemory::dataFillPresent(Addr address) const
{
    return l1DataService.contains(makeLineAddress(address));
}

bool
CacheMemory::dataFillReady(Addr address) const
{
    return l1DataService.ready(makeLineAddress(address));
}

bool
CacheMemory::advanceDataFillInstall(Addr address)
{
    // Permission-only responses consume no refill service. Reserve actual
    // transfer beats, independently of the load issue pipeline latency.
    const Addr line = makeLineAddress(address);
    const auto result = l1DataService.advanceInstall(
        line, currentDataFillCycle(), m_ruby_system->getBlockSizeBytes());
    if (result == L1DataService::InstallResult::Blocked) {
        ++cacheMemoryStats.dataFillInstallBlocked;
        return false;
    }
    if (result == L1DataService::InstallResult::InProgress) {
        ++cacheMemoryStats.dataFillInstallServiceCycles;
        return false;
    }
    return true;
}

void
CacheMemory::installDataFill(Addr address)
{
    if (!dataFillPresent(address)) return;
    assert(dataFillReady(address) && l1DataService.installComplete(
        makeLineAddress(address), currentDataFillCycle()));
    ++cacheMemoryStats.dataFillInstalls;
    releaseDataFill(address);
}

void
CacheMemory::recordDemandFillBlocked()
{
    ++cacheMemoryStats.fillBlockedRequests;
    const uint64_t now = currentDataFillCycle();
    if (lastDemandFillBlockedCycle != now) {
        ++cacheMemoryStats.dataFillDemandBlockedCycles;
        lastDemandFillBlockedCycle = now;
    }
}

void
CacheMemory::beginDemandFillWait(PacketPtr packet, bool write_initiated)
{
    if (!packet) return;
    accountDataFillCycles();
    const auto [it, inserted] = demandFillWaiters.emplace(packet, write_initiated);
    assert(inserted || it->second == write_initiated);
    if (inserted) {
        if (write_initiated) ++demandFillWriteWaiters;
        else ++demandFillReadWaiters;
    }
}

void
CacheMemory::endDemandFillWait(PacketPtr packet)
{
    const auto it = demandFillWaiters.find(packet);
    if (it == demandFillWaiters.end()) return;
    accountDataFillCycles();
    if (it->second) {
        assert(demandFillWriteWaiters);
        --demandFillWriteWaiters;
    } else {
        assert(demandFillReadWaiters);
        --demandFillReadWaiters;
    }
    demandFillWaiters.erase(it);
}

bool
CacheMemory::dataFillPending(Addr address) const
{
    return l1DataService.pending(makeLineAddress(address));
}

void
CacheMemory::observeDataFillDemandRead(Addr address)
{
    const Addr line = makeLineAddress(address);
    if (!l1DataService.needsDemandRead(line)) return;
    accountDataFillCycles();
    l1DataService.observeDemandRead(line);
}

bool
CacheMemory::hasReadableData(Addr address) const
{
    const auto *entry = lookup(makeLineAddress(address));
    return entry && (entry->m_Permission == AccessPermission_Read_Only ||
                     entry->m_Permission == AccessPermission_Read_Write);
}

void
CacheMemory::invalidateSpeculativeLookups(Addr address)
{
    if (speculativeL1Lookup) {
        const auto set = addressToCacheSet(makeLineAddress(address));
        ++speculativeSetGeneration.at(set);
        const auto way = findTagInSetIgnorePermissions(set,
                                                        makeLineAddress(address));
        if (way >= 0)
            ++speculativeWayGeneration.at(set).at(way);
    }
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::captureSpeculativeLookup(Addr address, Tick ready,
                                      unsigned fragment_bytes)
{
    ready = std::max(ready, dataFillClock->clockEdge(dataArray.getLatency()));
    const auto set = addressToCacheSet(makeLineAddress(address));
    const unsigned offset = address - makeLineAddress(address);
    panic_if(!fragment_bytes || offset + fragment_bytes > m_block_size,
             "Speculative L1 lookup must fit within one cache line");
    auto result = std::make_shared<L1IndexPreparation>(ready, set);
    result->speculative = true;
    result->owner = this;
    result->generation = speculativeSetGeneration.at(set);
    result->wayGenerations = speculativeWayGeneration.at(set);
    ++cacheMemoryStats.numDataArrayReads;
    return result;
}

bool
CacheMemory::isSpeculativeLookupValid(const L1IndexPreparation &lookup,
                                      Addr address) const
{
    const Addr line = makeLineAddress(address);
    const auto set = addressToCacheSet(line);
    if (!speculativeL1Lookup || !lookup.speculative || lookup.owner != this ||
        lookup.index != set)
        return false;
    if (lookup.generation == speculativeSetGeneration.at(set))
        return true;
    // A change in another way does not invalidate this line's read.
    const auto way = findTagInSetIgnorePermissions(set, line);
    return way >= 0 && lookup.wayGenerations.at(way) ==
                       speculativeWayGeneration.at(set).at(way);
}

bool
CacheMemory::isSpeculativeLookupCurrent(const L1IndexPreparation &lookup,
                                        Addr address) const
{
    return isSpeculativeLookupValid(lookup, address) &&
        lookup.readyTick <= curTick();
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::beginInstructionLookup(Addr address, unsigned bytes)
{
    if (!speculativeL1Lookup || !m_is_instruction_only_cache)
        return nullptr;
    const auto cycle = currentDataFillCycle();
    if (lastInstructionLookupCycle == cycle)
        return nullptr;
    lastInstructionLookupCycle = cycle;
    return captureSpeculativeLookup(address, curTick(), bytes);
}

std::shared_ptr<L1IndexPreparation>
CacheMemory::beginDataLookup(Addr address, unsigned access_bytes,
                             unsigned fragment_bytes, uint64_t operation,
                             bool instruction)
{
    if (!speculativeL1Lookup) return nullptr;
    return l1DataService.dataAccess()->beginLookup(address,
        dataFillClock->clockEdge(dataArray.getLatency()),
        currentDataFillCycle(), access_bytes, fragment_bytes, operation,
        instruction);
}

bool
CacheMemory::canReadSnoop()
{
    return !speculativeL1Lookup || l1DataService.dataAccess()->
        readServiceAvailable(64, currentDataFillCycle());
}

void
CacheMemory::recordReadSnoop()
{
    if (speculativeL1Lookup) {
        l1DataService.dataAccess()->noteReadService(64, currentDataFillCycle());
        ++cacheMemoryStats.numDataArrayReads;
    }
}

void
CacheMemory::setL1Permission(Addr address, AccessPermission permission)
{
    auto *entry = lookup(makeLineAddress(address));
    panic_if(!entry, "Changing permission for absent L1 line %#x", address);
    if (entry->getPermission() != permission)
        invalidateSpeculativeLookups(address);
    entry->changePermission(permission);
}

void
CacheMemory::setRubySystem(RubySystem* rs)
{
    dataArray.setClockPeriod(rs->clockPeriod());
    tagArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setBlockSize(rs->getBlockSizeBytes());

    if (m_block_size == 0) {
        m_block_size = rs->getBlockSizeBytes();
    }

    m_ruby_system = rs;
}

void
CacheMemory::init()
{
    assert(m_block_size != 0);
    m_cache_num_sets = (m_cache_size / m_cache_assoc) / m_block_size;
    assert(m_cache_num_sets > 1);
    m_cache_num_set_bits = floorLog2(m_cache_num_sets);

    if (m_cache_num_sets * m_cache_assoc * m_block_size != m_cache_size) {
        fatal("Cache size %s is not a multiple of associativity %d * "
              "block size %d\n",
              m_cache_size, m_cache_assoc, m_block_size);
    }

    if ((1 << m_cache_num_set_bits) == m_cache_num_sets) {
        m_is_power_of_2_sets = true;
        assert(m_cache_num_set_bits > 0);
    } else {
        m_is_power_of_2_sets = false;
    }

    m_cache.resize(m_cache_num_sets,
                    std::vector<AbstractCacheEntry*>(m_cache_assoc, nullptr));
    if (speculativeL1Lookup) {
        fatal_if(m_cache_num_sets != 64 || m_block_size != 64 ||
                 m_start_index_bit != 6 || m_index_divisor != 1,
                 "Speculative L1 lookup requires page-offset set indexing");
        speculativeSetGeneration.resize(m_cache_num_sets, 0);
        speculativeWayGeneration.resize(
            m_cache_num_sets, std::vector<uint64_t>(m_cache_assoc, 0));
        if (!m_is_instruction_only_cache) {
            auto *budget = static_cast<L1DataAccessBudget*>(
                l1DataService.dataAccess());
            budget->setLookup([this](Addr address, Tick ready, unsigned bytes) {
                return captureSpeculativeLookup(address, ready, bytes);
            });
        }
    }
    replacement_data.resize(m_cache_num_sets,
                               std::vector<ReplData>(m_cache_assoc, nullptr));
    // instantiate all the replacement_data here
    for (int i = 0; i < m_cache_num_sets; i++) {
        for ( int j = 0; j < m_cache_assoc; j++) {
            replacement_data[i][j] =
                                m_replacementPolicy_ptr->instantiateEntry();
        }
    }
}

CacheMemory::~CacheMemory()
{
    if (m_replacementPolicy_ptr)
        delete m_replacementPolicy_ptr;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            delete m_cache[i][j];
        }
    }
}

// convert a Address to its location in the cache
int64_t
CacheMemory::addressToCacheSet(Addr address) const
{
    assert(address == makeLineAddress(address));
    if (m_index_divisor != 1) {
        const Addr line = sprL3IndexLine(address >> m_start_index_bit,
                                       m_index_divisor);
        return (line / m_index_divisor) %
               m_cache_num_sets;
    }
    if (m_is_power_of_2_sets) {
        return bitSelect(address, m_start_index_bit,
                         m_start_index_bit + m_cache_num_set_bits - 1);
    }
    // Exclude the block offset and any bank-selection bits before indexing.
    return (address >> m_start_index_bit) % m_cache_num_sets;
}

size_t
CacheMemory::addressToSfSet(Addr address) const
{
    assert(address == makeLineAddress(address));
    assert(sfEnabled());
    // Keep the same slice folding/divisor as the data cache, but use the
    // filter's independent set count rather than the data-way geometry.
    const Addr line = sprL3IndexLine(address >> m_start_index_bit,
                                    m_index_divisor);
    return (line / m_index_divisor) % sfSets.size();
}

bool
CacheMemory::sfContains(Addr address) const
{
    if (!sfEnabled())
        return false;
    const auto &set = sfSets[addressToSfSet(address)];
    return std::find(set.begin(), set.end(), address) != set.end();
}

bool
CacheMemory::sfHasSpace(Addr address) const
{
    if (!sfEnabled())
        return true;
    const auto &set = sfSets[addressToSfSet(address)];
    return set.size() < sfWays ||
        std::find(set.begin(), set.end(), address) != set.end();
}

Addr
CacheMemory::sfVictim(Addr address) const
{
    panic_if(!sfEnabled(), "Cannot select a victim from a disabled snoop filter");
    const auto &set = sfSets[addressToSfSet(address)];
    panic_if(set.size() < sfWays || sfContains(address),
             "Snoop-filter victim requested for a non-full insertion");
    return set.front();
}

void
CacheMemory::sfAllocate(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto old = std::find(set.begin(), set.end(), address);
    if (old != set.end()) {
        set.erase(old);
    } else {
        panic_if(set.size() >= sfWays,
                 "Snoop-filter insertion attempted before victim release");
    }
    set.push_back(address);
}

void
CacheMemory::sfTouch(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto it = std::find(set.begin(), set.end(), address);
    panic_if(it == set.end(), "Touch of missing snoop-filter entry %#x", address);
    set.erase(it);
    set.push_back(address);
}

void
CacheMemory::sfRelease(Addr address)
{
    if (!sfEnabled())
        return;
    auto &set = sfSets[addressToSfSet(address)];
    const auto it = std::find(set.begin(), set.end(), address);
    panic_if(it == set.end(), "Release of missing snoop-filter entry %#x", address);
    set.erase(it);
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSet(int64_t cacheSet, Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end())
        if (m_cache[cacheSet][it->second]->m_Permission !=
            AccessPermission_NotPresent)
            return it->second;
    return -1; // Not found
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSetIgnorePermissions(int64_t cacheSet,
                                           Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end())
        return it->second;
    return -1; // Not found
}

// Given an unique cache block identifier (idx): return the valid address
// stored by the cache block.  If the block is invalid/notpresent, the
// function returns the 0 address
Addr
CacheMemory::getAddressAtIdx(int idx) const
{
    Addr tmp(0);

    int set = idx / m_cache_assoc;
    assert(set < m_cache_num_sets);

    int way = idx - set * m_cache_assoc;
    assert (way < m_cache_assoc);

    AbstractCacheEntry* entry = m_cache[set][way];
    if (entry == NULL ||
        entry->m_Permission == AccessPermission_Invalid ||
        entry->m_Permission == AccessPermission_NotPresent) {
        return tmp;
    }
    return entry->m_Address;
}

bool
CacheMemory::tryCacheAccess(Addr address, RubyRequestType type,
                            DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "trying to access address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        if (entry->m_Permission == AccessPermission_Read_Write) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        if ((entry->m_Permission == AccessPermission_Read_Only) &&
            (type == RubyRequestType_LD || type == RubyRequestType_IFETCH)) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        // The line must not be accessible
    }
    DPRINTF(RubyCache, "Do not have permission to access address: %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

bool
CacheMemory::testCacheAccess(Addr address, RubyRequestType type,
                             DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "testing address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        DPRINTF(RubyCache, "have permission for address %#x?: %d\n",
                    address,
                    entry->m_Permission != AccessPermission_NotPresent);
        return entry->m_Permission != AccessPermission_NotPresent;
    }

    DPRINTF(RubyCache, "do not have permission for address %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

// tests to see if an address is present in the cache
bool
CacheMemory::isTagPresent(Addr address) const
{
    const AbstractCacheEntry* const entry = lookup(address);
    if (entry == nullptr) {
        // We didn't find the tag
        DPRINTF(RubyCache, "No tag match for address: %#x\n", address);
        return false;
    }
    DPRINTF(RubyCache, "address: %#x found\n", address);
    return true;
}

// Returns true if there is:
//   a) a tag match on this address or there is
//   b) an unused line in the same cache "way"
bool
CacheMemory::cacheAvail(Addr address) const
{
    assert(address == makeLineAddress(address));

    int64_t cacheSet = addressToCacheSet(address);

    for (int i = 0; i < m_cache_assoc; i++) {
        AbstractCacheEntry* entry = m_cache[cacheSet][i];
        if (entry != NULL) {
            if (entry->m_Address == address ||
                entry->m_Permission == AccessPermission_NotPresent) {
                // Already in the cache or we found an empty entry
                return true;
            }
        } else {
            return true;
        }
    }
    return false;
}

AbstractCacheEntry*
CacheMemory::allocate(Addr address, AbstractCacheEntry *entry)
{
    // TODO(SPR-MSR): If CAT is used, characterize CLOS fill eligibility;
    // changing cache size does not reproduce dynamic masks or existing lines.
    assert(address == makeLineAddress(address));
    assert(!isTagPresent(address));
    assert(cacheAvail(address));
    DPRINTF(RubyCache, "allocating address: %#x\n", address);

    entry->initBlockSize(m_block_size);
    entry->setRubySystem(m_ruby_system);

    // QLRU R2 takes the highest numbered invalid way; other policies
    // retain Ruby's normal first-open allocation.
    int64_t cacheSet = addressToCacheSet(address);
    std::vector<AbstractCacheEntry*> &set = m_cache[cacheSet];
    const auto *qlru = dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(
        m_replacementPolicy_ptr);
    const bool reverse = qlru && qlru->usesLastInvalid();
    for (int offset = 0; offset < m_cache_assoc; offset++) {
        const int i = reverse ? m_cache_assoc - 1 - offset : offset;
        if (!set[i] || set[i]->m_Permission == AccessPermission_NotPresent) {
            if (set[i] && (set[i] != entry)) {
                warn_once("This protocol contains a cache entry handling bug: "
                    "Entries in the cache should never be NotPresent! If\n"
                    "this entry (%#x) is not tracked elsewhere, it will memory "
                    "leak here. Fix your protocol to eliminate these!",
                    address);
            }
            set[i] = entry;  // Init entry
            set[i]->m_Address = address;
            set[i]->m_Permission = AccessPermission_Invalid;
            DPRINTF(RubyCache, "Allocate clearing lock for addr: 0x%x\n",
                    address);
            set[i]->m_locked = -1;
            m_tag_index[address] = i;
            // The selected way now holds a different tag. A pretranslation
            // lookup of the set must not use it without another array grant.
            invalidateSpeculativeLookups(address);
            set[i]->setPosition(cacheSet, i);
            set[i]->replacementData = replacement_data[cacheSet][i];
            set[i]->setLastAccess(curTick());

            // Call reset function here to set initial value for different
            // replacement policies.
            m_replacementPolicy_ptr->reset(entry->replacementData);

            return entry;
        }
    }
    panic("Allocate didn't find an available entry");
}

AbstractCacheEntry*
CacheMemory::lookupDirectory(Addr address)
{
    const auto it = m_directory.find(address);
    return it == m_directory.end() ? nullptr : it->second.get();
}

AbstractCacheEntry*
CacheMemory::allocateDirectory(Addr address, AbstractCacheEntry* entry)
{
    assert(address == makeLineAddress(address));
    assert(entry && !lookupDirectory(address));
    entry->m_Address = address;
    entry->m_Permission = AccessPermission_Invalid;
    entry->setRubySystem(m_ruby_system);
    m_directory.emplace(address, std::unique_ptr<AbstractCacheEntry>(entry));
    return entry;
}

void
CacheMemory::deallocateDirectory(Addr address)
{
    [[maybe_unused]] const auto erased = m_directory.erase(address);
    assert(erased == 1);
}

void
CacheMemory::deallocate(Addr address)
{
    DPRINTF(RubyCache, "deallocating address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    deallocate(entry);
}

void
CacheMemory::deallocate(AbstractCacheEntry *entry)
{
    assert(entry != nullptr);
    invalidateSpeculativeLookups(entry->m_Address);
    m_replacementPolicy_ptr->invalidate(entry->replacementData);
    uint32_t cache_set = entry->getSet();
    uint32_t way = entry->getWay();
    m_tag_index.erase(entry->m_Address);
    delete entry;
    m_cache[cache_set][way] = NULL;
}

void
CacheMemory::flushEntries()
{
    for (auto &sets : m_cache) {
        for (auto &entry : sets) {
            if (entry) {
                deallocate(entry);
            }
        }
    }
}

// Returns with the physical address of the conflicting cache line
Addr
CacheMemory::cacheProbe(Addr address) const
{
    assert(address == makeLineAddress(address));
    assert(!cacheAvail(address));

    int64_t cacheSet = addressToCacheSet(address);
    std::vector<ReplaceableEntry*> candidates;
    for (int i = 0; i < m_cache_assoc; i++) {
        candidates.push_back(static_cast<ReplaceableEntry*>(
                                                       m_cache[cacheSet][i]));
    }
    return m_cache[cacheSet][m_replacementPolicy_ptr->
                        getVictim(candidates)->getWay()]->m_Address;
}

// looks an address up in the cache
AbstractCacheEntry*
CacheMemory::lookup(Addr address)
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// looks an address up in the cache
const AbstractCacheEntry*
CacheMemory::lookup(Addr address) const
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// Sets the most recently used bit for a cache block
void
CacheMemory::setMRU(Addr address)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
    }
}

void
CacheMemory::setMRUOnFill(Addr address)
{
    // QLRU inserts when the miss reserves its way; the response completing
    // that same request is not a second reference to the inserted line.
    if (dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(m_replacementPolicy_ptr)) {
        if (auto *entry = lookup(makeLineAddress(address)))
            entry->setLastAccess(curTick());
    } else {
        setMRU(address);
    }
}

void
CacheMemory::setMRUOnMergedRequest(Addr address)
{
    const auto *qlru = dynamic_cast<replacement_policy::QLRUH00M1R0U1*>(
        m_replacementPolicy_ptr);
    if (qlru && qlru->usesLastInvalid())
        setMRU(address);
}

void
CacheMemory::setMRU(AbstractCacheEntry *entry)
{
    assert(entry != nullptr);
    m_replacementPolicy_ptr->touch(entry->replacementData);
    entry->setLastAccess(curTick());
}

void
CacheMemory::setMRU(Addr address, int occupancy)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        // m_use_occupancy can decide whether we are using WeightedLRU
        // replacement policy. Depending on different replacement policies,
        // use different touch() function.
        if (m_use_occupancy) {
            static_cast<replacement_policy::WeightedLRU*>(
                m_replacementPolicy_ptr)->touch(
                entry->replacementData, occupancy);
        } else {
            m_replacementPolicy_ptr->touch(entry->replacementData);
        }
        entry->setLastAccess(curTick());
    }
}

int
CacheMemory::getReplacementWeight(int64_t set, int64_t loc)
{
    assert(set < m_cache_num_sets);
    assert(loc < m_cache_assoc);
    int ret = 0;
    if (m_cache[set][loc] != NULL) {
        ret = m_cache[set][loc]->getNumValidBlocks();
        assert(ret >= 0);
    }

    return ret;
}

void
CacheMemory::recordCacheContents(int cntrl, CacheRecorder* tr,
                                 AbstractController *owner) const
{
    uint64_t warmedUpBlocks = 0;
    [[maybe_unused]] uint64_t totalBlocks = (uint64_t)m_cache_num_sets *
                                         (uint64_t)m_cache_assoc;

    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                AccessPermission perm = m_cache[i][j]->m_Permission;
                if (perm != AccessPermission_Invalid &&
                    perm != AccessPermission_NotPresent) {
                    // The controller knows whether a Busy tag is already
                    // data/permission-ready in an FB, or still unavailable.
                    perm = owner->getAccessPermission(m_cache[i][j]->m_Address);
                }
                RubyRequestType request_type = RubyRequestType_NULL;
                if (perm == AccessPermission_Read_Only) {
                    if (m_is_instruction_only_cache) {
                        request_type = RubyRequestType_IFETCH;
                    } else {
                        request_type = RubyRequestType_LD;
                    }
                } else if (perm == AccessPermission_Read_Write) {
                    request_type = RubyRequestType_ST;
                }

                if (request_type != RubyRequestType_NULL) {
                    Tick lastAccessTick;
                    lastAccessTick = m_cache[i][j]->getLastAccess();
                    tr->addRecord(cntrl, m_cache[i][j]->m_Address,
                                  0, request_type, lastAccessTick,
                                  m_cache[i][j]->getDataBlk());
                    warmedUpBlocks++;
                }
            }
        }
    }

    DPRINTF(RubyCacheTrace, "%s: %lli blocks of %lli total blocks"
            "recorded %.2f%% \n", name().c_str(), warmedUpBlocks,
            totalBlocks, (float(warmedUpBlocks) / float(totalBlocks)) * 100.0);
}

void
CacheMemory::print(std::ostream& out) const
{
    out << "Cache dump: " << name() << std::endl;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: " << *m_cache[i][j] << std::endl;
            } else {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: NULL" << std::endl;
            }
        }
    }
}

void
CacheMemory::printData(std::ostream& out) const
{
    out << "printData() not supported" << std::endl;
}

void
CacheMemory::setLocked(Addr address, int context)
{
    DPRINTF(RubyCache, "Setting Lock for addr: %#x to %d\n", address, context);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->setLocked(context);
}

void
CacheMemory::clearLocked(Addr address)
{
    DPRINTF(RubyCache, "Clear Lock for addr: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->clearLocked();
}

void
CacheMemory::clearLockedAll(int context)
{
    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i) {
        std::vector<AbstractCacheEntry*> set = *i;
        for (auto j = set.begin(); j != set.end(); ++j) {
            AbstractCacheEntry *line = *j;
            if (line && line->isLocked(context)) {
                DPRINTF(RubyCache, "Clear Lock for addr: %#x\n",
                    line->m_Address);
                line->clearLocked();
            }
        }
    }
}

bool
CacheMemory::isLocked(Addr address, int context)
{
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    DPRINTF(RubyCache, "Testing Lock for addr: %#llx cur %d con %d\n",
            address, entry->m_locked, context);
    return entry->isLocked(context);
}

CacheMemory::
CacheMemoryStats::CacheMemoryStats(CacheMemory *parent)
    : statistics::Group(parent),
      owner(parent),
      ADD_STAT(numDataArrayReads, "Number of data array reads"),
      ADD_STAT(numDataArrayWrites, "Number of data array writes"),
      ADD_STAT(numTagArrayReads, "Number of tag array reads"),
      ADD_STAT(numTagArrayWrites, "Number of tag array writes"),
      ADD_STAT(numTagArrayStalls, "Number of stalls caused by tag array"),
      ADD_STAT(numDataArrayStalls, "Number of stalls caused by data array"),
      ADD_STAT(numAtomicALUOperations, "Number of atomic ALU operations"),
      ADD_STAT(numAtomicALUArrayStalls, "Number of stalls caused by atomic ALU array"),
      ADD_STAT(fillAllocations, "New cache-line fill transactions allocated"),
      ADD_STAT(fillCompletions, "Cache-line fill transactions released"),
      ADD_STAT(fillBlockedRequests, "Fill admissions retried because the budget was full"),
      ADD_STAT(fillOccupancy, "Average number of live tracked line fills"),
      ADD_STAT(dataFillDemandBlockedCycles, "Candidate cycles a demand request waits for data fill-buffer capacity"),
      ADD_STAT(dataFillDemandWaitFullCycles, "Cycles with a previously FB-rejected demand request still waiting while its FB credit is unavailable; model candidate"),
      ADD_STAT(dataFillDemandReadPending, "Integral of L0 data fill entries containing a demand read"),
      ADD_STAT(dataFillDemandReadPendingCycles, "Cycles with at least one L0 demand-read data fill"),
      ADD_STAT(dataFillReadyEntryCycles, "Integral of data-ready fill entries awaiting L1 installation"),
      ADD_STAT(dataFillInstalls, "Data fill entries released by L1 installation"),
      ADD_STAT(dataFillCancellations, "Data fill entries released without L1 installation"),
      ADD_STAT(dataFillInstallBlocked, "L1 installation attempts waiting for refill bandwidth"),
      ADD_STAT(dataFillInstallServiceCycles, "Data-ready FB line cycles spent transferring into L1"),
      ADD_STAT(l1DataHitReadRequests, "L1 data-hit read requests completed by the controller"),
      ADD_STAT(l1DataFillReadResponses, "Read responses supplied by L1 data fill, including prefetch hints"),
      ADD_STAT(l1OrderedStorePackets, "Committed ordinary store packets published in L1"),
      ADD_STAT(l1OrderedStoreLogicalStores, "Logical stores represented by published committed store packets"),
      ADD_STAT(l1OrderedStoreEnabledBytes, "Enabled bytes in published committed store packets"),
      ADD_STAT(l1FillReadRegistrations, "Read requests newly registered with an L1 data fill"),
      ADD_STAT(l1FillFollowerRegistrations, "New L1 data fill registrations classified as followers"),
      ADD_STAT(l1FillReadSelections, "Registered reads selected for L1 data-fill supply"),
      ADD_STAT(l1FillReadCancellations, "Registered reads completed on a non-fill path"),
      ADD_STAT(demandDataReadHits, "Candidate cacheable demand data read requests observed hitting the private L2"),
      ADD_STAT(demandDataReadTrueMisses, "Candidate cacheable demand data read requests observed missing the private L2, excluding merges and upgrades"),
      ADD_STAT(codeReadHits, "Private L2 instruction read hits"),
      ADD_STAT(codeReadTrueMisses, "Private L2 instruction read true misses"),
      ADD_STAT(demandDataReadAccesses, "Private L2 consumed demand data and page-table read requests, including pending prefetch merges"),
      ADD_STAT(codeReadAccesses, "Private L2 consumed instruction read requests, including pending prefetch merges"),
      ADD_STAT(rfoHits, "Private L2 demand and prefetch ownership hits, including permission upgrades"),
      ADD_STAT(rfoTrueMisses, "Private L2 demand and prefetch ownership true misses, excluding pending merges"),
      ADD_STAT(softwarePrefetchHits, "Private L2 software-prefetch hits"),
      ADD_STAT(softwarePrefetchTrueMisses, "Private L2 software-prefetch true misses"),
      ADD_STAT(hardwarePrefetchHits, "Private L2 hardware-prefetch hits"),
      ADD_STAT(hardwarePrefetchTrueMisses, "Private L2 hardware-prefetch true misses"),
      ADD_STAT(storePrepareHits, "Private L2 store-prepare ownership hits, also included in RFO hits"),
      ADD_STAT(storePrepareTrueMisses, "Private L2 early store-prepare true misses"),
      ADD_STAT(dataLineFills, "Lines installed by private L2 line-fill transactions, including code and data"),
      ADD_STAT(dataReplacements, "Readable data lines evicted for capacity replacement; excludes empty insertions and invalidations"),
      ADD_STAT(allRfo, "Private L2 demand and prefetch ownership lookups, including Store_Prepare"),
      ADD_STAT(softwarePrefetchRfo, "Private L2 PREFETCHW ownership lookups"),
      ADD_STAT(softwarePrefetchFillHits, "Demand reads accepted while an FB from software prefetch exists"),
      ADD_STAT(offcoreDemandRfoRequests, "Private L2 ownership transactions sent to the shared hierarchy, including Store_Prepare and PREFETCHW"),
      ADD_STAT(offcoreDemandRfoCycles, "Core cycles with a private L2 demand ownership transaction pending"),
      ADD_STAT(offcorePrepareRequests, "Store_Prepare ownership transactions sent to the shared hierarchy"),
      ADD_STAT(offcoreSoftwareRfoRequests, "Software-prefetch ownership transactions sent to the shared hierarchy"),
      ADD_STAT(llcCoreReferences, "Accepted shared LLC data lookups by private-cache requestor"),
      ADD_STAT(llcCoreMisses, "Accepted shared LLC data misses by private-cache requestor"),
      ADD_STAT(llcLocalMemoryReads, "Shared LLC line fetches issued to the local memory directory"),
      ADD_STAT(llcLocalMemoryWrites, "Dirty shared LLC lines issued to the local memory directory"),
      ADD_STAT(htmTransCommitReadSet, "Read set size of a committed "
                                      "transaction"),
      ADD_STAT(htmTransCommitWriteSet, "Write set size of a committed "
                                       "transaction"),
      ADD_STAT(htmTransAbortReadSet, "Read set size of a aborted transaction"),
      ADD_STAT(htmTransAbortWriteSet, "Write set size of a aborted "
                                      "transaction"),
      ADD_STAT(m_demand_hits, "Number of cache demand hits"),
      ADD_STAT(m_demand_misses, "Number of cache demand misses"),
      ADD_STAT(m_demand_accesses, "Number of cache demand accesses",
               m_demand_hits + m_demand_misses),
      ADD_STAT(m_prefetch_hits, "Number of cache prefetch hits"),
      ADD_STAT(m_prefetch_misses, "Number of cache prefetch misses"),
      ADD_STAT(m_prefetch_accesses, "Number of cache prefetch accesses",
               m_prefetch_hits + m_prefetch_misses),
      ADD_STAT(m_accessModeType, "")
{
    llcCoreReferences.init(std::max(1u, owner->llcRequestorCount));
    llcCoreMisses.init(std::max(1u, owner->llcRequestorCount));
    numDataArrayReads
        .flags(statistics::nozero);

    numDataArrayWrites
        .flags(statistics::nozero);

    numTagArrayReads
        .flags(statistics::nozero);

    numTagArrayWrites
        .flags(statistics::nozero);

    numTagArrayStalls
        .flags(statistics::nozero);

    numDataArrayStalls
        .flags(statistics::nozero);

    numAtomicALUOperations
        .flags(statistics::nozero);

    numAtomicALUArrayStalls
        .flags(statistics::nozero);

    htmTransCommitReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransCommitWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    m_prefetch_hits
        .flags(statistics::nozero);

    m_prefetch_misses
        .flags(statistics::nozero);

    m_prefetch_accesses
        .flags(statistics::nozero);

    m_accessModeType
        .init(RubyRequestType_NUM)
        .flags(statistics::pdf | statistics::total);

    for (int i = 0; i < RubyAccessMode_NUM; i++) {
        m_accessModeType
            .subname(i, RubyAccessMode_to_string(RubyAccessMode(i)))
            .flags(statistics::nozero)
            ;
    }
}

void
CacheMemory::CacheMemoryStats::preDumpStats()
{
    owner->accountDataFillCycles();
    statistics::Group::preDumpStats();
}

void
CacheMemory::CacheMemoryStats::resetStats()
{
    owner->accountDataFillCycles();
    statistics::Group::resetStats();
}

// assumption: SLICC generated files will only call this function
// once **all** resources are granted
void
CacheMemory::recordRequestType(CacheRequestType requestType, Addr addr)
{
    DPRINTF(RubyStats, "Recorded statistic: %s\n",
            CacheRequestType_to_string(requestType));
    switch(requestType) {
    case CacheRequestType_DataArrayRead:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayReads++;
        return;
    case CacheRequestType_DataArrayWrite:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayWrites++;
        return;
    case CacheRequestType_TagArrayRead:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayReads++;
        return;
    case CacheRequestType_TagArrayWrite:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayWrites++;
        return;
    case CacheRequestType_AtomicALUOperation:
        if (m_resource_stalls)
            atomicALUArray.reserve(addr);
        cacheMemoryStats.numAtomicALUOperations++;
        return;
    default:
        warn("CacheMemory access_type not found: %s",
             CacheRequestType_to_string(requestType));
    }
}

bool
CacheMemory::checkResourceAvailable(CacheResourceType res, Addr addr)
{
    if (!m_resource_stalls) {
        return true;
    }

    if (res == CacheResourceType_TagArray) {
        if (tagArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Tag array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numTagArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_DataArray) {
        if (dataArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Data array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numDataArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_AtomicALUArray) {
        if (atomicALUArray.tryAccess(addr)) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Atomic ALU array stall on addr %#x in line address %#x\n",
                    addr, makeLineAddress(addr));
            cacheMemoryStats.numAtomicALUArrayStalls++;
            return false;
        }
    } else {
        panic("Unrecognized cache resource type.");
    }
}

bool
CacheMemory::isBlockInvalid(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission == AccessPermission_Invalid);
}

bool
CacheMemory::isBlockNotBusy(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission != AccessPermission_Busy);
}

/* hardware transactional memory */

void
CacheMemory::htmAbortTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;

            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                if (line->getInHtmWriteSet()) {
                    line->invalidateEntry();
                }
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
            }
        }
    }

    cacheMemoryStats.htmTransAbortReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransAbortWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmAbortTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::htmCommitTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;
            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
             }
        }
    }

    cacheMemoryStats.htmTransCommitReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransCommitWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmCommitTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::profileDemandHit()
{
    cacheMemoryStats.m_demand_hits++;
}

void
CacheMemory::profileDemandMiss()
{
    cacheMemoryStats.m_demand_misses++;
}

void
CacheMemory::profileLlcLookup(int requestor, bool miss)
{
    if (requestor < 0 || unsigned(requestor) >= llcRequestorCount)
        return;
    ++cacheMemoryStats.llcCoreReferences[requestor];
    if (miss)
        ++cacheMemoryStats.llcCoreMisses[requestor];
}

void
CacheMemory::profileLlcReadRequest()
{
    ++cacheMemoryStats.llcLocalMemoryReads;
}

void
CacheMemory::profileLlcWriteRequest()
{
    ++cacheMemoryStats.llcLocalMemoryWrites;
}

void
CacheMemory::profileNativeReadAccess(int role)
{
    if (role == 1 || role == 4)
        ++cacheMemoryStats.demandDataReadAccesses;
    else if (role == 3)
        ++cacheMemoryStats.codeReadAccesses;
}

void
CacheMemory::profileNativeRequest(int role, bool miss, bool ownership)
{
    switch (role) {
      case 1:
      case 4: // Page-table demand reads also access this private L2.
        if (ownership) break;
        if (miss) ++cacheMemoryStats.demandDataReadTrueMisses;
        else ++cacheMemoryStats.demandDataReadHits;
        break;
      case 2:
        ++cacheMemoryStats.allRfo;
        if (miss) ++cacheMemoryStats.rfoTrueMisses;
        else ++cacheMemoryStats.rfoHits;
        break;
      case 3:
        if (miss) ++cacheMemoryStats.codeReadTrueMisses;
        else ++cacheMemoryStats.codeReadHits;
        break;
      case 5:
        if (miss) ++cacheMemoryStats.softwarePrefetchTrueMisses;
        else ++cacheMemoryStats.softwarePrefetchHits;
        break;
      case 6:
        // Store_Prepare sends a real GetX for an ordinary store. SPR's
        // L2_RQSTS RFO events include L1D demand RFOs and RFO prefetches.
        ++cacheMemoryStats.allRfo;
        if (miss) ++cacheMemoryStats.rfoTrueMisses;
        else ++cacheMemoryStats.rfoHits;
        if (miss) ++cacheMemoryStats.storePrepareTrueMisses;
        else ++cacheMemoryStats.storePrepareHits;
        break;
      case 7:
        if (miss) ++cacheMemoryStats.hardwarePrefetchTrueMisses;
        else ++cacheMemoryStats.hardwarePrefetchHits;
        break;
      case 8:
        ++cacheMemoryStats.allRfo;
        if (miss) ++cacheMemoryStats.rfoTrueMisses;
        else ++cacheMemoryStats.rfoHits;
        ++cacheMemoryStats.softwarePrefetchRfo;
        break;
    }
}

void
CacheMemory::profileDataLineFill()
{
    ++cacheMemoryStats.dataLineFills;
}

void
CacheMemory::beginOffcoreOwnership(Addr address, int role)
{
    if (role != 2 && role != 6 && role != 8) return;
    accountDataFillCycles();
    const bool inserted = offcoreOwnership.emplace(makeLineAddress(address), role).second;
    panic_if(!inserted, "Duplicate ownership transaction for the same private L2 line");
    ++offcoreDemandRfos;
    ++cacheMemoryStats.offcoreDemandRfoRequests;
    if (role == 6) ++cacheMemoryStats.offcorePrepareRequests;
    else if (role == 8) ++cacheMemoryStats.offcoreSoftwareRfoRequests;
}

void
CacheMemory::endOffcoreOwnership(Addr address)
{
    const auto it = offcoreOwnership.find(makeLineAddress(address));
    if (it == offcoreOwnership.end()) return;
    accountDataFillCycles();
    assert(offcoreDemandRfos);
    --offcoreDemandRfos;
    offcoreOwnership.erase(it);
}

void
CacheMemory::profileDataReplacement(Addr address)
{
    if (hasReadableData(address)) ++cacheMemoryStats.dataReplacements;
}

void
CacheMemory::profilePrefetchHit()
{
    cacheMemoryStats.m_prefetch_hits++;
}

void
CacheMemory::profilePrefetchMiss()
{
    cacheMemoryStats.m_prefetch_misses++;
}

} // namespace ruby
} // namespace gem5
