// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/frontend.hh"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include "arch/x86/pcstate.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/cpu.hh"
#include "debug/FrontendDelivery.hh"

namespace gem5::o3
{
InstructionBytes::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(returnedBytes, statistics::units::Byte::get(),
               "Bytes returned by the native instruction request"),
      ADD_STAT(serviceBlocks, statistics::units::Count::get(),
               "Aligned byte blocks served to MITE"),
      ADD_STAT(invalidations, statistics::units::Count::get(),
               "Resident byte validity revocations"),
      ADD_STAT(translationWaitCycles, statistics::units::Cycle::get(),
               "Cycles Fetch waits for Execute translation"),
      ADD_STAT(responseWaitCycles, statistics::units::Cycle::get(),
               "Cycles Fetch waits for an instruction-cache response, including hits"),
      ADD_STAT(retryWaitCycles, statistics::units::Cycle::get(),
               "Cycles Fetch waits to retry the instruction-cache request")
{}

InstructionBytes::InstructionBytes(const InstructionBytesParams &p)
    : SimObject(p), budget(p.bytesPerCycle),
      blocks(p.residentBlocks), stats(this),
      requestDepth(p.requestDepth), sequentialDepth(p.sequentialDepth),
      tagLookupOverlap(p.tagLookupOverlap)
{
    fatal_if(!budget || (budget & (budget - 1)) || !p.bufferBytes ||
             p.bufferBytes % budget || !requestDepth ||
             blocks.size() < requestDepth + 1,
             "Invalid instruction byte geometry");
    for (auto &block : blocks)
        block.data.resize(p.bufferBytes);
}

void
InstructionBytes::waiting(Wait sample, uint64_t cycles)
{
    if (sample.translation)
        stats.translationWaitCycles += cycles;
    if (sample.response)
        stats.responseWaitCycles += cycles;
    if (sample.retry)
        stats.retryWaitCycles += cycles;
}

void
InstructionBytes::complete(Addr va, Addr pa, const uint8_t *bytes,
        unsigned count, uint64_t cycle, bool can_reuse,
        std::optional<fastsim::fst::TranslationFragment> facts,
        std::shared_ptr<InstFetchMisses> misses)
{
    auto &block = blocks[nextBlock];
    nextBlock = (nextBlock + 1) % blocks.size();
    fatal_if(count != block.data.size(), "Instruction response size mismatch");
    std::memcpy(block.data.data(), bytes, count);
    block.virtualBase = va;
    block.physicalBase = pa;
    block.valid = true;
    block.reusable = can_reuse;
    block.readyCycle = cycle + 1;
    block.translation = std::move(facts);
    block.misses = std::move(misses);
    stats.returnedBytes += count;
}

uint8_t
InstructionBytes::takeMisses(Addr address, Addr physical) const
{
    const auto *block = find(address);
    if (!block || block->physicalBase != physical || !block->misses)
        return 0;
    return block->misses->take(true);
}

const InstructionBytes::Block *
InstructionBytes::find(Addr address) const
{
    for (const auto &block : blocks)
        if (block.valid && address >= block.virtualBase &&
            address - block.virtualBase < block.data.size())
            return &block;
    return nullptr;
}

fastsim::fst::TranslationFragment
InstructionBytes::instructionTranslation(Addr address, unsigned count) const
{
    fastsim::fst::TranslationFragment result;
    result.virtual_address = address;
    result.size = count;
    const auto *block = find(address);
    if (!count || !block || find(address + count - 1) != block)
        return result;
    result.physical_address = block->physicalBase + address - block->virtualBase;
    if (block->translation)
        result.mapping = block->translation->mapping;
    return result;
}

bool
InstructionBytes::contains(Addr address) const
{
    return find(address);
}

bool
InstructionBytes::retainsMapping(Addr va, Addr pa) const
{
    const auto *block = find(va);
    return block && block->reusable && block->virtualBase == va &&
        block->physicalBase == pa;
}

uint64_t
InstructionBytes::nextReady(uint64_t cycle) const
{
    uint64_t due = ~uint64_t(0);
    for (const auto &block : blocks)
        if (block.valid && block.readyCycle > cycle)
            due = std::min(due, block.readyCycle);
    return due;
}

bool
InstructionBytes::matchesPhysicalBlock(Addr block, unsigned size) const
{
    return std::any_of(blocks.begin(), blocks.end(), [&](const auto &entry) {
        return entry.valid && entry.physicalBase / size == block / size;
    });
}


Addr
InstructionBytes::physical(Addr address) const
{
    const auto *block = find(address);
    assert(block);
    return block->physicalBase + address - block->virtualBase;
}

void
InstructionBytes::invalidate()
{
    byteService.invalidate();
    for (auto &block : blocks) {
        if (block.valid)
            ++stats.invalidations;
        block.valid = block.reusable = false;
        block.translation.reset();
    }
    nextBlock = 0;
}

void
InstructionBytes::removePage(Addr page, unsigned shift)
{
    for (auto &block : blocks) {
        if (block.valid && (block.virtualBase >> shift) == (page >> shift)) {
            byteService.invalidate();
            block.valid = block.reusable = false;
            block.translation.reset();
            ++stats.invalidations;
        }
    }
}

InstructionDeliveryQueue::Stats::Stats(statistics::Group *parent, unsigned cap)
    : statistics::Group(parent),
      ADD_STAT(sentOps, statistics::units::Count::get(), "Ops sent to Rename"),
      ADD_STAT(acceptedOps, statistics::units::Count::get(),
               "Functional members actually accepted by Rename"),
      ADD_STAT(cancelledOps, statistics::units::Count::get(),
               "Queued or in-flight ops cancelled before acceptance"),
      ADD_STAT(outstandingOps, statistics::units::Count::get(),
               "Queued or sent but unaccepted members at the endpoint"),
      ADD_STAT(bypassedOps, statistics::units::Count::get(),
               "New ready ops sent using the remaining ordered output budget"),
      ADD_STAT(sentUnits, statistics::units::Count::get(), "IDQ units sent downstream"),
      ADD_STAT(recycledUnits, statistics::units::Count::get(),
               "IDQ admissions using same-edge Rename acknowledgements"),
      ADD_STAT(fullRefillCycles, statistics::units::Cycle::get(),
               "Full IDQ at opening with at least one same-edge admission"),
      ADD_STAT(multiCycleDeliveries, statistics::units::Count::get(),
               "Deliveries whose slots were sent in more than one cycle"),
      ADD_STAT(partialDeliveryCancels, statistics::units::Count::get(),
               "Deliveries cancelled after sending some but not all slots"),
      ADD_STAT(occupancy, statistics::units::Count::get(),
               "Queued plus sent but unaccepted IDQ units")
{
    occupancy.init(0, cap, 1);
}

InstructionDeliveryQueue::InstructionDeliveryQueue(
        const InstructionDeliveryQueueParams &p)
    : SimObject(p), credits(p.capacity), stats(this, p.capacity)
{
    fatal_if(!p.capacity, "IDQ capacity must be positive");
    stats.outstandingOps.functor([this] {
        size_t count = sentMembers;
        for (const auto &record : records)
            count += record.remaining().size();
        return count;
    });
}

InstructionDeliveryQueue::Delivery &
InstructionDeliveryQueue::beginDelivery(std::vector<FrontendRecordPtr> members,
        unsigned units, uint64_t ready)
{
    fatal_if(members.empty(), "Empty IDQ delivery");
    if (!records.empty())
        fatal_if(records.back().members.back()->sequence >=
                     members.front()->sequence,
                 "IDQ delivery sequence order violation");
    unsigned declared = 0;
    InstSeqNum previous = 0;
    for (const auto &member : members) {
        fatal_if(previous && member->sequence <= previous,
                 "IDQ member sequence order violation");
        previous = member->sequence;
        declared += member->deliveryUnits;
    }
    fatal_if(declared != units, "IDQ delivery slot count mismatch");
    auto &delivery = records.emplace_back();
    delivery.ready = ready;
    delivery.expectedUnits = units;
    delivery.members = std::move(members);
    return delivery;
}

void
InstructionDeliveryQueue::enqueueUnit(Delivery &delivery)
{
    fatal_if(!freeEntries() || records.empty() ||
             &records.back() != &delivery ||
             delivery.arrivedUnits >= delivery.expectedUnits,
             "Invalid incremental IDQ delivery");
    fatal_if(!nextItemId, "IDQ delivery item identifier overflow");
    if (!delivery.arrivedUnits)
        delivery.firstItemId = nextItemId;
    ++nextItemId;
    ++delivery.arrivedUnits;
    credits.enqueue();
}

bool
InstructionDeliveryQueue::headReady(uint64_t cycle) const
{
    return !records.empty() && records.front().ready <= cycle &&
        (headSlots() ||
         records.front().sentUnits == records.front().expectedUnits);
}

// Only the metadata of whole, ready, one-member entries is visible.
// No item id, credit, DynInst or fetch-side decision is consumed here.
const FrontendRecord *
InstructionDeliveryQueue::previewSingle(unsigned index, uint64_t cycle) const
{
    if (index >= records.size())
        return nullptr;
    const auto &entry = records[index];
    if (entry.ready > cycle || !entry.fullyAdmitted() || entry.sentUnits ||
        entry.members.size() != 1 || entry.expectedUnits != 1)
        return nullptr;
    const auto &record = entry.head();
    if (record.fault || record.staleCode || record.notAnInstruction ||
        record.allocationGroup || record.stageDemand().allocationUnits != 1)
        return nullptr;
    return &record;
}

unsigned
InstructionDeliveryQueue::handoffCapacity() const
{
    // Software bound shared with Rename's skid buffer. A narrow IDQ can
    // still deliver every member of one maximum-width allocation group.
    return std::max(2 * credits.size(), unsigned(MaxWidth));
}

bool
InstructionDeliveryQueue::reserveHead(unsigned stride)
{
    const auto &delivery = records.front();
    if (delivery.sentUnits)
        return true; // The first physical unit reserved all of its members.

    // A positive item names all remaining members. A zero-cost delivery
    // exposes only the next member. Allocation boundaries need not coincide
    // with either, and sequence numbers can jump after a redirect.
    auto members = delivery.remaining();
    if (!headSlots())
        members = members.first(1);
    const auto before = reservations.size();
    for (const auto &member : members) {
        const auto &group = member->allocationGroup;
        const auto seq = member->sequence;
        const auto first = group ? group->leader : seq;
        const auto last = group ? group->end : seq;
        fatal_if(!first || first > seq || seq > last ||
                 (last - first) % stride || (seq - first) % stride ||
                 (last - first) / stride >= MaxWidth,
                 "Invalid allocation group for [sn:%llu]", seq);
        if (!reservations.empty() && first <= reservations.back().sequence) {
            fatal_if(last > reservations.back().sequence,
                     "Overlapping allocation groups at [sn:%llu]", seq);
            continue;
        }
        const auto count = (last - first) / stride + 1;
        if (reservations.size() + count > handoffCapacity()) {
            reservations.resize(before);
            return false;
        }
        for (unsigned i = 0; i < count; ++i)
            reservations.push_back({first + i * stride, group});
    }
    DPRINTF(FrontendDelivery,
            "IDQ_RESERVE seq=%llu added=%u reserved=%u sent=%u\n",
            delivery.head().sequence, unsigned(reservations.size() - before),
            unsigned(reservations.size()), sentMembers);
    return true;
}

InstructionDeliveryQueue::Sent
InstructionDeliveryQueue::send(uint64_t cycle, IdqCredits::Edge &edge)
{
    assert(headReady(cycle));
    auto &delivery = records.front();
    const unsigned units = headSlots();
    const auto item = units ? delivery.firstItemId + delivery.sentUnits : 0;
    DPRINTF(FrontendDelivery,
            "IDQ_SEND item=%llu seq=%llu units=%u sent=%u expected=%u "
            "queued=%u flight=%u\n",
            item, delivery.head().sequence, units, delivery.sentUnits,
            delivery.expectedUnits, credits.queued(), credits.inFlight());
    if (units) {
        if (!delivery.sentUnits) {
            delivery.firstSentCycle = cycle;
        } else if (!delivery.crossedCycle &&
                   delivery.firstSentCycle != cycle) {
            delivery.crossedCycle = true;
            ++stats.multiCycleDeliveries;
        }
        edge.send(item, delivery.head().sequence);
        ++delivery.sentUnits;
        ++stats.sentUnits;
    }
    FrontendRecordPtr record;
    if (delivery.sentUnits == delivery.expectedUnits) {
        if (delivery.ready == cycle)
            ++stats.bypassedOps;
        record = std::move(delivery.members[delivery.first++]);
        fatal_if(sentMembers >= reservations.size() ||
                 reservations[sentMembers].sequence != record->sequence,
                 "Unreserved IDQ member [sn:%llu]", record->sequence);
        ++sentMembers;
        ++stats.sentOps;
        if (delivery.remaining().empty())
            records.pop_front();
    }
    if (item)
        acceptedItem(item, edge);
    return {std::move(record)};
}

void
InstructionDeliveryQueue::accepted(InstSeqNum sequence)
{
    fatal_if(!sentMembers || reservations.front().sequence != sequence,
             "Out-of-order Rename acceptance [sn:%llu]", sequence);
    reservations.pop_front();
    --sentMembers;
    ++stats.acceptedOps;
    checkDrain();
}

void
InstructionDeliveryQueue::acceptedItem(uint64_t item, IdqCredits::Edge &edge)
{
    edge.accept(item);
    DPRINTF(FrontendDelivery, "IDQ_ACK item=%llu queued=%u flight=%u\n",
            item, credits.queued(), credits.inFlight());
    checkDrain();
}

void
InstructionDeliveryQueue::finishEdge(const IdqCredits::Edge &edge)
{
    edge.finish();
    if (edge.recycled()) stats.recycledUnits += edge.recycled();
    if (edge.fullRefill()) ++stats.fullRefillCycles;
    stats.occupancy.sample(occupied());
}

void
InstructionDeliveryQueue::cancelAfter(InstSeqNum through)
{
    DPRINTF(FrontendDelivery, "IDQ_CANCEL through=%llu queued=%u flight=%u\n",
            through, credits.queued(), credits.inFlight());
    unsigned cancelled = 0;
    while (!records.empty()) {
        auto &delivery = records.back();
        const auto group = delivery.head().deliveryGroup;
        while (!delivery.remaining().empty() &&
               delivery.members.back()->sequence > through) {
            if (const auto &allocation = delivery.members.back()->allocationGroup)
                allocation->truncate(through);
            delivery.members.pop_back();
            ++stats.cancelledOps;
        }
        if (group)
            group->truncate(through);
        if (!delivery.remaining().empty())
            break;
        if (delivery.sentUnits && delivery.sentUnits < delivery.expectedUnits)
            ++stats.partialDeliveryCancels;
        cancelled += delivery.arrivedUnits - delivery.sentUnits;
        records.pop_back();
    }
    // Unsent members are accounted at their source or in records above.
    // Only the sent prefix contributes additional cancelled operations.
    while (!reservations.empty() && reservations.back().sequence > through) {
        if (const auto &group = reservations.back().allocationGroup)
            group->truncate(through);
        reservations.pop_back();
    }
    if (sentMembers > reservations.size()) {
        stats.cancelledOps += sentMembers - reservations.size();
        sentMembers = reservations.size();
    }
    credits.cancel(through, cancelled);
    checkDrain();
}

void InstructionDeliveryQueue::reset() { cancelAfter(0); }
void InstructionDeliveryQueue::checkDrain()
{
    if (empty() && drainState() == DrainState::Draining)
        signalDrainDone();
}
DrainState InstructionDeliveryQueue::drain()
{
    return empty() ? DrainState::Drained : DrainState::Draining;
}

SourcePort::Stats::Stats(statistics::Group *parent, unsigned width)
    : statistics::Group(parent),
      ADD_STAT(acceptedInstructions, statistics::units::Count::get(),
               "Machine instructions accepted for preparation"),
      ADD_STAT(deliveredOps, statistics::units::Count::get(),
               "Functional members transferred to IDQ"),
      ADD_STAT(deliveredSlots, statistics::units::Count::get(),
               "Delivery units transferred to IDQ"),
      ADD_STAT(activeCycles, statistics::units::Cycle::get(),
               "Cycles transferring units or members to IDQ"),
      ADD_STAT(backpressureCycles, statistics::units::Cycle::get(),
               "Ready source cycles blocked by IDQ admission capacity"),
      ADD_STAT(cancelledOps, statistics::units::Count::get(),
               "Functional members cancelled before IDQ admission"),
      ADD_STAT(delivery, statistics::units::Count::get(),
               "Delivery units per selected cycle")
{
    delivery.init(0, width, 1);
}

void
PendingDeliveries::submit(SourcePort &port,
        std::vector<FrontendRecordPtr> records, unsigned instructions,
        uint64_t cycle, uint64_t earliest)
{
    const uint64_t ready = std::max(cycle + uint64_t(port.latency), earliest);
    for (auto &record : records) {
        const auto &group = record->deliveryGroup;
        if (!group || record->sequence == group->leader) {
            pending.push_back({&port, ready, 0, {}});
        } else {
            // A cross-cycle fused branch extends the unissued tail.
            assert(!pending.empty() && pending.back().port == &port &&
                   pending.back().members.back()->deliveryGroup == group);
            pending.back().ready = std::max(pending.back().ready, ready);
        }
        auto &entry = pending.back();
        port.outstanding += record->deliveryUnits;
        entry.units += record->deliveryUnits;
        entry.members.push_back(std::move(record));
    }
    port.stats.acceptedInstructions += instructions;
}

void
PendingDeliveries::waitForHead(bool no_credit)
{
    auto &stats = headPort().stats;
    stats.delivery.sample(0);
    if (no_credit) ++stats.backpressureCycles;
}

void
PendingDeliveries::deliver(InstructionDeliveryQueue &idq, uint64_t cycle,
        InstSeqNum before, bool accept_metadata, FrontendCoordinator &frontend)
{
    metadataBlocked = false;
    auto &port = headPort();
    const bool dsb = headInfo().source == FrontendSource::Dsb;
    if (dsb && branchCycle != cycle) {
        // Two branch positions per cycle, with a single unused
        // position carried across a delivery boundary. This allows
        // odd branch counts in a loop without rounding every trip up.
        branchCredits = branchCycle + 1 == cycle ?
            std::min(3u, branchCredits + 2) : 3;
        branchCycle = cycle;
    }
    Addr region = headInfo().pc->instAddr() >> 6;
    Addr last = region + frontend.dsb->adjacentDelivery;
    unsigned delivered = 0, slots = 0;
    while (!idle() && &headPort() == &port) {
        const auto &head = headInfo();
        if (head.sequence >= before || preparingHead(cycle) ||
            (dsb && ((head.pc->instAddr() >> 6) < region ||
                     (head.pc->instAddr() >> 6) > last)))
            break;
        if (!active) {
            auto &entry = pending.front();
            if (entry.members.back()->sequence >= before)
                break;
            if (!entry.units && !accept_metadata) {
                metadataBlocked = true;
                break;
            }
            if (entry.units && slots == port.width) break;
            if (entry.units && !idq.freeEntries()) {
                ++port.stats.backpressureCycles;
                break;
            }
            // A fused comparison still uses one branch position.
            // Reserve on admission only. A continuation in the IDQ
            // already owns the position of the original group.
            if (dsb && entry.members.back()->instruction->isControl()) {
                if (!branchCredits)
                    break;
                --branchCredits;
            }
            frontend.finishLookaheadThrough(entry.members.back()->sequence);
            active = &idq.beginDelivery(std::move(entry.members), entry.units, cycle);
            activePort = &port;
            pending.pop_front();
        }
        while (!active->fullyAdmitted() && slots < port.width &&
               idq.freeEntries()) {
            idq.enqueueUnit(*active);
            --port.outstanding;
            ++slots;
            frontend.observeDelivery(head, 1, active->fullyAdmitted(), cycle);
        }
        if (!active->fullyAdmitted()) {
            if (!idq.freeEntries()) ++port.stats.backpressureCycles;
            break;
        }
        bool taken = false;
        bool follow = false;
        for (const auto &member : active->remaining()) {
            if (!member->deliveryUnits)
                frontend.observeDelivery(*member, 0, true, cycle);
            taken |= member->prediction.taken;
            if (dsb && member->dsbNextTarget && region != last &&
                (member->pc->instAddr() >> 6) == region) {
                // The jump chooses the second region instead of the
                // sequential successor. No third region is available.
                region = last = member->predictedAddress() >> 6;
                follow = true;
            }
            deliveredThrough = member->sequence;
            ++delivered;
        }
        active = nullptr;
        if (dsb && taken && !follow) break;
    }
    port.stats.deliveredOps += delivered;
    port.stats.deliveredSlots += slots;
    if (delivered || slots) ++port.stats.activeCycles;
    port.stats.delivery.sample(slots);
}

void
PendingDeliveries::cancelAfter(InstSeqNum through)
{
    while (!pending.empty()) {
        auto &entry = pending.back();
        while (!entry.members.empty()) {
            const auto &member = entry.members.back();
            if (member->sequence <= through) return;
            if (member->allocationGroup) member->allocationGroup->truncate(through);
            if (member->deliveryGroup) member->deliveryGroup->truncate(through);
            entry.port->outstanding -= member->deliveryUnits;
            entry.units -= member->deliveryUnits;
            ++entry.port->stats.cancelledOps;
            entry.members.pop_back();
        }
        pending.pop_back();
    }
    if (active && active->head().sequence > through) {
        activePort->outstanding -= active->expectedUnits - active->arrivedUnits;
        active = nullptr;
    }
}

DsbTemplates::CacheStats::CacheStats(statistics::Group *parent)
    : statistics::Group(parent, "templates"),
      ADD_STAT(lookups, statistics::units::Count::get(), "Template lookups"),
      ADD_STAT(hits, statistics::units::Count::get(), "Validated template hits"),
      ADD_STAT(fills, statistics::units::Count::get(), "Complete template fills"),
      ADD_STAT(evictions, statistics::units::Count::get(),
               "Decoded entries removed by tag or data replacement"),
      ADD_STAT(bypassLookups, statistics::units::Count::get(),
               "Lookups hitting an overfull path"),
      ADD_STAT(pendingLookups, statistics::units::Count::get(),
               "Lookups arriving before an installed template is ready"),
      ADD_STAT(rejectedBodies, statistics::units::Count::get(),
               "Fills rejected for a missing or non-linear decoded body"),
      ADD_STAT(invalidatedTemplates, statistics::units::Count::get(),
               "Templates invalidated by L1I eviction, code or mapping changes"),
      ADD_STAT(staleFills, statistics::units::Count::get(),
               "Fills rejected after an intervening invalidation"),
      ADD_STAT(oversizeTemplates, statistics::units::Count::get(),
               "Templates exceeding entry width or path capacity"),
      ADD_STAT(mergedFills, statistics::units::Count::get(),
               "Duplicate fills retaining the first template's ready edge")
{}

DsbTemplates::DsbTemplates(const DsbTemplatesParams &p)
    : SourcePort(p, p.uopsPerCycle, p.latency),
      numSets(p.numSets), associativity(p.associativity),
      slotsPerEntry(p.slotsPerEntry), maxRegionEntries(p.maxRegionEntries),
      sets(std::max(1u, p.numSets / 2)), insertionPhase(sets.size()),
      cacheStats(this), adjacentDelivery(p.adjacentDelivery)
{
    fatal_if(!numSets || (numSets & (numSets - 1)) || !associativity ||
             !slotsPerEntry || !maxRegionEntries || maxRegionEntries > associativity,
             "Invalid DSB geometry or per-region entry budget");
}

unsigned
DsbTemplates::setIndex(Addr address) const
{
    // Neighbouring tag banks (PC[11] in the default geometry) share
    // the data ways, but keep independent limits on distinct lines.
    return (address >> 6) & (sets.size() - 1);
}

void
DsbTemplates::erase(Entry entry)
{
    auto &entries = sets[setIndex(entry->members.front().identity.address)];
    for (const auto &member : entry->members) {
        index.erase(member.identity);
        for (Addr block : member.blocks()) {
            auto found = physicalIndex.find(block);
            if (found == physicalIndex.end()) continue;
            found->second.erase(&*entry);
            if (found->second.empty()) physicalIndex.erase(found);
        }
    }
    entries.erase(entry);
}

const FrontendTemplate *
DsbTemplates::candidate(const FrontendCodeIdentity &identity,
        uint64_t cycle) const
{
    auto found = index.find(identity);
    if (found == index.end() ||
        found->second.entry->packing == Packing::Oversize)
        return nullptr;
    const auto &member = found->second.entry->members[found->second.member];
    return member.available <= cycle ? &member : nullptr;
}

DsbLookupResult
DsbTemplates::lookup(const FrontendCodeIdentity &identity,
        uint64_t cycle, const FrontendCoordinator &frontend)
{
    auto found = index.find(identity);
    if (found == index.end()) {
        ++cacheStats.lookups;
        return {DsbLookupResult::State::Miss};
    }
    const auto entry = found->second.entry;
    const size_t member_index = found->second.member;
    const auto &member = entry->members[member_index];
    if (entry->packing == Packing::Oversize ||
        member.available > cycle) {
        ++cacheStats.lookups;
        if (entry->packing == Packing::Oversize)
            ++cacheStats.bypassLookups;
        else
            ++cacheStats.pendingLookups;
        return {entry->packing == Packing::Oversize
                    ? DsbLookupResult::State::Bypass
                    : DsbLookupResult::State::Miss};
    }
    std::array<Addr, 2> validated;
    unsigned count;
    Addr missing = 0;
    if (!frontend.physicalBlocks(identity.address, member.bytes, validated,
                                 count, &missing))
        return {DsbLookupResult::State::NeedsValidation, nullptr, missing};
    ++cacheStats.lookups;
    if (count != member.blockCount ||
        !std::equal(validated.begin(), validated.begin() + count,
                    member.physical.begin())) {
        cacheStats.invalidatedTemplates += entry->members.size();
        erase(entry);
        return {DsbLookupResult::State::Miss};
    }
    auto &entries = sets[setIndex(identity.address)];
    entries.splice(entries.begin(), entries, entry);
    ++cacheStats.hits;
    return {DsbLookupResult::State::Hit, &entry->members[member_index]};
}

bool
DsbTemplates::fill(FrontendTemplate value, uint64_t accepted_epoch,
        uint64_t cycle, bool dedicated, bool fused_branch)
{
    if (accepted_epoch != codeEpoch) {
        ++cacheStats.staleFills;
        return false;
    }
    using Body = FrontendTemplate::Body;
    if (value.body == Body::Invalid ||
        (value.body == Body::Empty && !value.root->usesMicrocodeService())) {
        ++cacheStats.rejectedBodies;
        return false;
    }
    // Sequencer entry points occupy their own DSB entry. Delivery units
    // are selected independently when the template is used.
    unsigned units = dedicated ? slotsPerEntry :
        (fused_branch ? 0 : value.root->decodeCost.dsbSlots);
    if (units > slotsPerEntry) {
        ++cacheStats.oversizeTemplates;
        return false;
    }
    const unsigned set = setIndex(value.identity.address);
    auto &entries = sets[set];
    auto existing = index.find(value.identity);
    if (existing != index.end()) {
        const auto [entry, offset] = existing->second;
        const auto &prior = entry->members[offset];
        if (entry->packing == Packing::Oversize) {
            // A fall-through can overflow the region before a taken
            // prediction first closes this path. Repack on that new
            // boundary. Preserve valid entries and stable bypasses.
            if (!value.endsEntry || prior.endsEntry)
                return false;
            for (auto it = entries.begin(); it != entries.end(); ) {
                auto candidate = it++;
                if (candidate->packing == Packing::Oversize &&
                    candidate->sameRegion(value.identity))
                    erase(candidate);
            }
        } else if (prior.bytes == value.bytes &&
                   prior.encoding == value.encoding &&
                   prior.blockCount == value.blockCount &&
                   prior.physical == value.physical) {
            // Two traversals can decode the same bytes before the first
            // template becomes visible. Restarting its latency each time
            // prevents a one-cycle loop from ever seeing a hit.
            ++cacheStats.mergedFills;
            return false;
        } else {
            erase(entry);
        }
    }
    // Charge only the contiguous decoded run. Two independent branch
    // targets may share a line, including code reached after a return.
    // A sequencer entry closes packing without ending the run.
    std::array<CacheEntry *, 64> path;
    unsigned depth = 0;
    Addr start = value.identity.address;
    auto previous = entries.end();
    bool rejected = false;
    while (start & 63) {
        const auto it = std::find_if(entries.begin(), entries.end(),
            [&](const CacheEntry &entry) {
                const auto &last = entry.members.back();
                return entry.sameRegion(value.identity) &&
                    !last.endsEntry && last.identity.address < start &&
                    last.identity.address + last.bytes == start;
            });
        if (it == entries.end())
            break;
        if (!depth)
            previous = it;
        path[depth++] = &*it;
        start = it->members.front().identity.address;
        if (it->packing == Packing::Oversize) {
            rejected = true;
            break;
        }
    }
    auto target = entries.end();
    if (!dedicated && previous != entries.end() &&
        previous->packing == Packing::Open &&
        previous->units + units <= slotsPerEntry)
        target = previous;
    const unsigned region_entries = depth + (target == entries.end());
    if (target == entries.end())
        units = std::max(units, 1u);
    if (rejected || region_entries > maxRegionEntries) {
        for (unsigned i = 0; i < depth; ++i)
            path[i]->packing = Packing::Oversize;
        // Keep a negative lookup for the suffix, including its physical
        // validation index, until invalidation or capacity replacement.
        target = previous;
        rejected = true;
        ++cacheStats.oversizeTemplates;
    }
    if (target == entries.end()) {
        bool cold = false;
        // Count a multi-entry line once against its bank. A second
        // entry for the same region needs data capacity only.
        const auto same_bank = [&](const CacheEntry &e) {
            return ((e.members.front().identity.address >> 6) &
                    (numSets - 1)) ==
                   ((value.identity.address >> 6) & (numSets - 1));
        };
        unsigned lines = 0;
        if (entries.size() >= associativity) {
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (!same_bank(*it))
                    continue;
                if (it->sameRegion(value.identity)) {
                    lines = 0;
                    break;
                }
                if (std::none_of(entries.begin(), it, [&](const auto &e) {
                        return e.sameRegion(it->members.front().identity);
                    }))
                    ++lines;
            }
        }
        const bool tag_full = lines >= associativity;
        const auto ways = associativity * (numSets == 1 ? 1 : 2);
        if (tag_full || entries.size() >= ways) {
            // Repeated fills of one set within a sweep of the data
            // banks indicate concentrated conflict. Protect reused
            // lines there, but let a linear stream replace stale data.
            const bool pressured = std::any_of(
                entries.begin(), entries.end(), [&](const auto &e) {
                    return !e.sameRegion(value.identity) &&
                        e.members.back().available + sets.size() > cycle;
                });
            cold = pressured && (++insertionPhase[set] & 31) != 0;
            auto victim = std::prev(entries.end());
            while (victim != entries.begin() &&
                   ((tag_full && !same_bank(*victim)) ||
                    victim->sameRegion(value.identity)))
                --victim;
            // Eviction of one region releases all its decoded entries.
            const auto key = victim->members.front().identity;
            for (auto it = entries.begin(); it != entries.end(); ) {
                auto old = it++;
                if (old->sameRegion(key)) {
                    erase(old);
                    ++cacheStats.evictions;
                }
            }
        }
        target = entries.emplace(cold ? entries.end() : entries.begin());
    }
    value.available = cycle + 1;
    const bool closed = dedicated || value.endsEntry;
    target->members.push_back(std::move(value));
    target->units += units;
    if (rejected)
        target->packing = Packing::Oversize;
    else if (closed)
        target->packing = Packing::Closed;
    const size_t offset = target->members.size() - 1;
    index.emplace(target->members.back().identity, Location{target, offset});
    for (Addr block : target->members.back().blocks())
        physicalIndex[block].insert(&*target);
    if (rejected)
        return false;
    ++cacheStats.fills;
    return true;
}

void
DsbTemplates::invalidate(Addr physical_block)
{
    auto found = physicalIndex.find(physical_block);
    if (found == physicalIndex.end()) return;
    const auto affected = found->second;
    for (const auto *entry : affected) {
        const auto location = index.find(entry->members.front().identity);
        assert(location != index.end());
        cacheStats.invalidatedTemplates += entry->members.size();
        erase(location->second.entry);
    }
}

void
DsbTemplates::invalidateAll()
{
    ++codeEpoch;
    std::fill(insertionPhase.begin(), insertionPhase.end(), 0);
    if (index.empty())
        return;
    for (auto &entries : sets) {
        for (const auto &entry : entries)
            cacheStats.invalidatedTemplates += entry.members.size();
        entries.clear();
    }
    index.clear();
    physicalIndex.clear();
}

FrontendCoordinator::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(sourceSelections, statistics::units::Count::get(),
               "Cycles selecting the oldest pending delivery"),
      ADD_STAT(sourceWaitCycles, statistics::units::Cycle::get(),
               "Oldest source waiting on preparation, fusion or IDQ space"),
      ADD_STAT(sourceTransitions, statistics::units::Count::get(),
               "Source changes at actual IDQ handoff"),
      ADD_STAT(dsbToMiteDeliveries, statistics::units::Count::get(),
               "Observed DSB-to-MITE source transitions at IDQ handoff; model diagnostic"),
      ADD_STAT(switchWaitRenameBlocked, statistics::units::Cycle::get(),
               "Switch-wait cycles overlapping Rename backpressure"),
      ADD_STAT(switchWaitIdqFull, statistics::units::Cycle::get(),
               "Switch-wait cycles overlapping a full IDQ"),
      ADD_STAT(redirects, statistics::units::Count::get(), "Frontend cancellations"),
      ADD_STAT(translationValidations, statistics::units::Count::get(),
               "Native Execute translation completions used to validate code"),
      ADD_STAT(translationReplacements, statistics::units::Count::get(),
               "Instruction TLB capacity evictions revoking executable mappings"),
      ADD_STAT(allocationSlots, statistics::units::Count::get(),
               "Ordinary allocation units accepted by Rename"),
      ADD_STAT(backendAcceptingCycles, statistics::units::Cycle::get(),
               "IDQ output cycles with positive receiver capacity and no backward block"),
      ADD_STAT(backendBlockedCycles, statistics::units::Cycle::get(),
               "IDQ output cycles excluded by actual backward block or zero receiver capacity"),
      ADD_STAT(receiverUnknownCycles, statistics::units::Cycle::get(),
               "IDQ output cycles without a valid delayed receiver observation"),
      ADD_STAT(partialReceiverCycles, statistics::units::Cycle::get(),
               "Receiver-accepting IDQ output cycles with capacity below the full width"),
      ADD_STAT(allocationWidths, statistics::units::Count::get(),
               "Dynamic members accepted by ordinary Rename per cycle"),
      ADD_STAT(backendBlocks, statistics::units::Cycle::get(),
               "Exclusion reasons that may overlap")
{}

FrontendCoordinator::FrontendCoordinator(const FrontendCoordinatorParams &p)
    : SimObject(p), miteRedirectCycles(p.miteRedirectCycles),
      dsbRedirectCycles(p.dsbRedirectCycles),
      dsbToMiteCycles(p.dsbToMiteCycles),
      stats(this),
      instructionBytes(p.instructionBytes), mite(p.mite), dsb(p.dsb),
      ms(p.ms), idq(p.idq)
{}

uint64_t
FrontendCoordinator::nextReady(uint64_t now) const
{
    if (!backpressured(now) && !empty())
        return now + 1;
    uint64_t due = idq->nextReady(now);
    // A parked tail may be the only obstacle to its otherwise ready batch.
    if (fusionTail && fusionHoldUntil > now)
        due = std::min(due, fusionHoldUntil);
    return std::min(due, deliveries.nextReady(now));
}

void
FrontendCoordinator::configure(unsigned threads, unsigned width, unsigned size)
{
    fatal_if(threads != 1 || !width || !size || (size & (size - 1)),
             "Component frontend requires one thread and valid geometry");
    outputWidth = width;
    lineSize = size;
    stats.allocationWidths.init(MaxWidth + 1);
    for (unsigned i = 0; i <= MaxWidth; ++i)
        stats.allocationWidths.subname(i, std::to_string(i));
    stats.backendBlocks.init(7);
    const char *reasons[] = {"signal", "recovery", "serialize", "rob", "iq", "lsq", "prf"};
    for (unsigned i = 0; i < 7; ++i) stats.backendBlocks.subname(i, reasons[i]);
}

SourcePort &
FrontendCoordinator::port(FrontendSource source) const
{
    if (source == FrontendSource::Dsb) return *dsb;
    if (source == FrontendSource::Microcode) return *ms;
    return *mite;
}
bool FrontendCoordinator::canAccept(FrontendSource source) const
{
    return !stoppedThisCycle && port(source).available();
}

static bool
singleOperation(const StaticInstPtr &inst)
{
    return !inst->isMicroop() ||
           (inst->isFirstMicroop() && inst->isLastMicroop());
}

static bool
canFuseBranch(const FrontendRecord &previous, FrontendSource source,
              ThreadID tid, InstSeqNum next, InstSeqNum stride, Addr pc,
              const StaticInstPtr &op)
{
    const auto &producer = previous.instruction;
    if (source == FrontendSource::Microcode || previous.source != source ||
        previous.thread != tid || previous.prediction.taken ||
        previous.sequence + stride != next || previous.predictedAddress() != pc ||
        previous.pc->instAddr() + producer->size() != pc ||
        !FrontendCoordinator::fusionEligibleBranchAddress(pc) ||
        !singleOperation(op) || !producer->canStartMacroFusion() ||
        !producer->canMacroFuseWith(*op))
        return false;
    const auto &group = previous.allocationGroup;
    if (group)
        return !group->branch && group->end == previous.sequence;
    // An indexed load may split at RAT while its ALU still fuses at decode.
    const auto &delivery = previous.deliveryGroup;
    return singleOperation(producer) ||
        (delivery && delivery->end == previous.sequence && producer->isLastMicroop());
}

bool
FrontendCoordinator::canAcceptFusionFollower(FrontendSource source,
        const StaticInstPtr &root, const PCStateBase &at, ThreadID tid,
        InstSeqNum next, const FrontendRecord *previous) const
{
    if (!previous) {
        if (!fusionTail || !deliveries.pendingFusionTail(fusionTail))
            return false;
        previous = fusionTail;
    }
    if (stoppedThisCycle || !owner || !root || root->usesMicrocodeService() ||
        (root->isMacroop() && root->functionalMicroops() != 1))
        return false;
    const auto op = root->isMacroop() ? root->fetchMicroop(0) : root;
    return op && canFuseBranch(*previous, source, tid, next,
                               owner->instSeqStride(), at.instAddr(), op);
}

void FrontendCoordinator::allocation(unsigned accepted, unsigned slots)
{
    panic_if(slots > outputWidth, "Rename acceptance exceeds allocation width");
    stats.allocationSlots += slots;
    ++stats.allocationWidths[accepted];
}
unsigned
FrontendCoordinator::observeDeficit(unsigned capacity, unsigned sent,
                                    uint64_t cycles)
{
    // Mask the signal before applying CMASK/INV. A blocked backend
    // contributes zero deficit, unlike an unobserved receiver.
    const unsigned partial = capacity - std::min(sent, capacity);
    bubbleStreak = partial ? std::min<uint64_t>(2, bubbleStreak + cycles) : 0;
    return partial;
}

void
FrontendCoordinator::accountWait(uint64_t cycles,
                                 const TimeStruct::RenameComm &receiver,
                                 bool rename_blocked)
{
    stats.allocationWidths[0] += cycles;
    idq->accountWait(cycles);
    const unsigned width = rename_blocked ? 0 :
        std::min(receiver.receiverCapacity, outputWidth);
    if (!receiver.receiverValid || !width)
        bubbleStreak = emptyDeliveryStreak = 0;
    if (msBusy())
        owner->decodeStats.MS_BUSY += cycles;
    if (receiver.receiverValid)
        owner->decodeStats.count(observeDeficit(width, 0, cycles), cycles);
    if (!receiver.receiverValid) {
        stats.receiverUnknownCycles += cycles;
    } else if (!width) {
        stats.backendBlockedCycles += cycles;
        const unsigned reasons = receiver.receiverBlocks |
            (rename_blocked ? unsigned(RenameSignal) : 0U);
        for (unsigned i = 0; i < 7; ++i)
            if (reasons & (1U << i))
                stats.backendBlocks[i] += cycles;
    } else {
        stats.backendAcceptingCycles += cycles;
        if (width < outputWidth) stats.partialReceiverCycles += cycles;
        emptyDeliveryStreak = std::min<uint64_t>(512, emptyDeliveryStreak + cycles);
    }
}

bool FrontendCoordinator::empty() const
{
    return deliveries.idle() &&
        idq->empty() && pendingFills.empty();
}

void
FrontendCoordinator::sendReady(uint64_t cycle, Fetch &fetch, SendBatch &batch)
{
    auto &edge = batch.edge;
    while (!batch.refused && !stoppedThisCycle && batch.records < MaxWidth &&
           idq->headReady(cycle) && edge.maySend(idq->headSlots())) {
        assert(!owner->renameRedirectPending(idq->headRecord()->thread));
        if (!idq->reserveHead(owner->instSeqStride())) {
            // Leave this item in place. Younger metadata cannot pass it.
            batch.refused = true;
            break;
        }
        if (batch.accepting && !edge.sent() && idq->headSlots()) {
            auto &head = *idq->headRecord();
            head.emptyDeliveryGap = std::max(head.emptyDeliveryGap, emptyDeliveryStreak);
            head.afterBubbles |= bubbleStreak >= 2;
            emptyDeliveryStreak = 0;
        }
        auto delivery = idq->send(cycle, edge);
        if (delivery.record)
            ++batch.records;
        if (!fetch.emitFrontendRecord(std::move(delivery))) {
            stoppedThisCycle = true;
        }
    }
}

void
FrontendCoordinator::observeDelivery(const FrontendRecord &record,
                                     unsigned units, bool complete,
                                     uint64_t at)
{
    if (units) {
        if (havePositiveDeliverySource &&
            positiveDeliverySource == FrontendSource::Dsb &&
            record.source == FrontendSource::Mite) {
            ++stats.dsbToMiteDeliveries;
        }
        positiveDeliverySource = record.source;
        if (record.source == FrontendSource::Dsb) {
            lastDsbDelivery = at;
        }
        havePositiveDeliverySource = true;
    }
    if (haveSource && selected != record.source) {
        ++stats.sourceTransitions;
    }
    selected = record.source;
    haveSource = true;
    owner->recordFrontendDelivery(record, units, at);
    if (complete && record.source == FrontendSource::Microcode) {
        // The next program cannot be issued to the IDQ until the
        // return's selector, privilege checks and IP are published.
        if (record.macroop && record.instruction->isLastMicroop() &&
            record.macroop->decodeCost.waitForReturn)
            farReturnFence = record.sequence;
        const auto it = std::find_if(
            msIntervals.begin(), msIntervals.end(),
            [&record](const MsInterval &interval) {
                return interval.last && interval.last == record.sequence;
            });
        if (it != msIntervals.end()) {
            if (it->returnCycles)
                nextSourceCycle = at + 1 + it->returnCycles;
            msIntervals.erase(it);
        }
    }
}

bool
FrontendCoordinator::msBusy() const
{
    // Younger work queued behind a serial interval cannot own the
    // sequencer during setup. The producer charges its own active
    // lookup cycles, even when progress on other stages is blocked.
    return !msIntervals.empty() &&
        (!msIntervals.front().setup || msIntervals.front().firstPayload) &&
        !owner->serialSetup(msIntervals.front().thread);
}

unsigned
FrontendCoordinator::admitSource(uint64_t cycle, bool rename_blocked,
                                 bool refused)
{
    if (deliveries.idle() || cycle < nextSourceCycle || farReturnFence)
        return 0;
    ++stats.sourceSelections;
    const auto source = deliveries.headInfo().source;
    InstSeqNum before = ~InstSeqNum(0);
    if (source == FrontendSource::Microcode && !msIntervals.empty()) {
        auto &flow = msIntervals.front();
        if (flow.setup) {
            // An emptying MMX stack and a DF update have distinct
            // control-store entries. The sequencer owns setup and
            // payload. Source selection resumes after the return gap.
            if (!flow.firstPayload) {
                flow.firstPayload = cycle + flow.setup;
                if (!owner->serialSetup(flow.thread))
                    owner->recordMsBusy();
            }
            if (cycle < flow.firstPayload)
                return 0;
            if (flow.last)
                before = std::min(before, flow.last + 1);
        }
    }
    if (fusionTail && cycle < fusionHoldUntil) {
        before = std::min(before, fusionTail->deliveryGroup
                                      ? fusionTail->deliveryGroup->leader
                                      : fusionTail->sequence);
    }
    // Give the switch a minimum separation, without charging unrelated
    // fetch, IDQ or decode waits as additional switch cycles.
    const bool switching = source == FrontendSource::Mite && havePositiveDeliverySource &&
        positiveDeliverySource == FrontendSource::Dsb &&
        cycle <= lastDsbDelivery + uint64_t(dsbToMiteCycles);
    if (switching && cycle > lastDsbDelivery) {
        ++owner->decodeStats.PENALTY_CYCLES;
        if (rename_blocked) {
            ++stats.switchWaitRenameBlocked;
        }
        if (!idq->freeEntries()) {
            ++stats.switchWaitIdqFull;
        }
    }
    if (deliveries.preparingHead(cycle) || deliveries.headInfo().sequence >= before ||
        switching) {
        ++stats.sourceWaitCycles;
        deliveries.waitForHead(false);
        return 0;
    }
    if (!idq->freeEntries() && deliveries.needsCredit()) {
        ++stats.sourceWaitCycles;
        deliveries.waitForHead(true);
        return 0;
    }

    const auto free = idq->freeEntries();
    deliveries.deliver(*idq, cycle, before, !refused, *this);
    const unsigned admitted = free - idq->freeEntries();
    if (deliveries.metadataDeliveryBlocked() ||
        (refused && !idq->freeEntries())) {
        stoppedThisCycle = true;
    }
    return admitted;
}

void
FrontendCoordinator::installTemplates(uint64_t cycle)
{
    const InstSeqNum delivered = deliveries.lastDelivered();
    while (!pendingFills.empty()) {
        auto &fill = pendingFills.front();
        const InstSeqNum through =
            fill.group ? std::max(fill.last, fill.group->end) : fill.last;
        if (through > delivered ||
            (fusionTail &&
             (fusionTail->sequence == fill.last ||
              (fill.group && fusionTail->allocationGroup == fill.group)))) {
            break;
        }
        const bool dedicated = owner &&
            sequenced(orderingForm(*owner, *fill.value.root));
        const bool fused_branch = fill.group &&
            fill.group->branch && fill.group->branch == fill.last;
        dsb->fill(std::move(fill.value), fill.epoch, cycle, dedicated,
                  fused_branch);
        pendingFills.pop_front();
    }
}

void
FrontendCoordinator::advance(uint64_t cycle, bool rename_blocked,
                             const TimeStruct::RenameComm &receiver,
                             Fetch &fetch, bool hold)
{
    stoppedThisCycle = hold;
    const bool accepting =
        receiver.receiverValid && !rename_blocked && receiver.receiverCapacity;
    if (!accepting) {
        bubbleStreak = emptyDeliveryStreak = 0;
    }

    const bool ms_active = msBusy();
    if (ms_active)
        owner->recordMsBusy();
    SendBatch batch{idq->beginEdge(outputWidth), rename_blocked, accepting};
    sendReady(cycle, fetch, batch);
    if (stoppedThisCycle || (batch.refused && !idq->freeEntries())) {
        stoppedThisCycle = true;
    } else {
        const unsigned admitted =
            admitSource(cycle, rename_blocked, batch.refused);
        installTemplates(cycle);
        // Opening vacancies alone can fund same-edge bypass.
        batch.edge.refilled(admitted);
        sendReady(cycle, fetch, batch);
    }

    const unsigned sent = batch.edge.sent();
    if (receiver.receiverValid) {
        const unsigned capacity = rename_blocked ? 0 :
            std::min(receiver.receiverCapacity, outputWidth);
        owner->decodeStats.deficit = observeDeficit(capacity, sent, 1);
    }
    if (accepting && !sent && emptyDeliveryStreak < 512) {
        ++emptyDeliveryStreak;
    }
    if (!receiver.receiverValid) {
        ++stats.receiverUnknownCycles;
    } else if (rename_blocked || !receiver.receiverCapacity) {
        ++stats.backendBlockedCycles;
        const unsigned reasons =
            receiver.receiverBlocks |
            (rename_blocked ? unsigned(RenameSignal) : 0U);
        for (unsigned i = 0; i < 7; ++i) {
            if (reasons & (1U << i)) {
                ++stats.backendBlocks[i];
            }
        }
    } else {
        ++stats.backendAcceptingCycles;
        const unsigned capacity =
            std::min(receiver.receiverCapacity, outputWidth);
        const unsigned missing = capacity - std::min(sent, capacity);
        if (missing) {
            // An unfinished decode or the oldest unready source can expose
            // this miss. Ready queued records hiding the delay do not.
            if (decodingMiss && !idq->hasQueuedRecords() && !fusionTail &&
                deliveries.idle()) {
                *decodingMiss = true;
            }
            const bool exposed_head =
                !deliveries.idle() && !idq->headReady(cycle) &&
                (!fusionTail || fusionTail->sequence > deliveries.headInfo().sequence);
            if (exposed_head && deliveries.preparingHead(cycle) &&
                deliveries.headInfo().dsbMissExposed) {
                *deliveries.headInfo().dsbMissExposed = true;
            }
        }
        if (capacity < outputWidth) {
            ++stats.partialReceiverCycles;
        }
    }
    idq->finishEdge(batch.edge);
    checkDrain();
}

void
FrontendCoordinator::submit(FrontendSource source,
        std::vector<FrontendRecordPtr> records, unsigned instructions,
        std::vector<FrontendFillCandidate> fills, uint64_t cycle, bool fusion_only)
{
    fatal_if(fusion_only && (records.size() != 1 ||
        !canAcceptFusionFollower(source, records.front()->instruction,
            *records.front()->pc, records.front()->thread,
            records.front()->sequence)), "Invalid zero-credit fusion follower");
    fatal_if(!fusion_only && !canAccept(source),
             "Frontend submitted while accepting is blocked");
    fuseAcrossBatches(records, cycle);
    if (source == FrontendSource::Microcode) {
        for (const auto &record : records) {
            if (!msInputOpen) {
                msIntervals.push_back({record->sequence, 0, record->thread});
                if (record->macroop && !record->notAnInstruction) {
                    const auto &cost = record->macroop->decodeCost;
                    msIntervals.back().setup = cost.setupCycles;
                    msIntervals.back().returnCycles = cost.returnCycles;
                }
                msInputOpen = true;
            }
            if (record->instruction->isLastMicroop() ||
                record->pc->instAddr() != record->predictedAddress()) {
                msIntervals.back().last = record->sequence;
                msInputOpen = false;
            }
        }
    }
    for (auto &record : records) {
        record->deliveryUnits = record->deliveryGroup ?
            unsigned(record->sequence == record->deliveryGroup->leader) :
            deliveryCost(*record->instruction, source, record->ordering);
    }
    for (auto &fill : fills)
        pendingFills.push_back({fill.first, fill.last, dsb->epoch(),
            fill.lastRecord->allocationGroup, std::move(fill.value)});
    const auto restart = source == FrontendSource::Mite ? miteReady :
                         source == FrontendSource::Dsb ? dsbReady : 0;
    deliveries.submit(port(source), std::move(records), instructions, cycle,
                      restart);
    if (owner) owner->refreshPipelineWake();
}

void FrontendCoordinator::accepted(InstSeqNum sequence)
{
    idq->accepted(sequence);
    checkDrain();
}
void FrontendCoordinator::cancelAfter(InstSeqNum through)
{
    if (farReturnFence > through)
        farReturnFence = 0;
    if (owner) owner->cancelFrontendDeliveries(0, through);
    decodingMiss.reset();
    haveSource = false;
    havePositiveDeliverySource = false;
    msIntervals.erase(std::remove_if(msIntervals.begin(), msIntervals.end(),
        [through](const MsInterval &interval) {
            return !interval.last || interval.first > through || interval.last > through;
        }), msIntervals.end());
    msInputOpen = false;
    fusionTail = nullptr;
    pendingFills.erase(std::remove_if(pendingFills.begin(), pendingFills.end(),
        [through](const PendingFill &fill) {
            return fill.first > through || fill.last > through ||
                (fill.group && fill.group->end > through);
        }), pendingFills.end());
    deliveries.cancelAfter(through);
    idq->cancelAfter(through);
    if (owner) owner->refreshPipelineWake();
    checkDrain();
}
void
FrontendCoordinator::redirect(InstSeqNum through, bool recovery)
{
    ++stats.redirects;
    cancelAfter(through);
    // Restart both front-end paths in parallel with map restoration.
    // Charge only the remaining delay at delivery. Older records keep
    // their own ready times and a non-speculative redirect adds no wait.
    miteReady = recovery ?
        uint64_t(owner->curCycle()) + uint64_t(miteRedirectCycles) : 0;
    dsbReady = recovery ?
        uint64_t(owner->curCycle()) + uint64_t(dsbRedirectCycles) : 0;
}

void FrontendCoordinator::reset()
{
    miteReady = 0;
    dsbReady = 0;
    nextSourceCycle = 0;
    bubbleStreak = emptyDeliveryStreak = 0;
    ++translationEpochValue;
    cancelAfter(0);
    pendingFills.clear();
    dsb->invalidateAll();
    instructionBytes->invalidate();
    leases.clear();
    haveSource = false;
    havePositiveDeliverySource = false;
}

bool
FrontendCoordinator::context(uint64_t space, uint64_t decoder)
{
    if (addressSpace != space || decoderContext != decoder) {
        // A same-CR3 privilege transition does not replace a translation.
        // Resident templates are tagged with the *full* decoder context.
        // Drop bytes and pending fills and require a new executable mapping
        // before an old template can hit again on return to its own CPL.
        X86ISA::HandyM5Reg previous = decoderContext;
        const X86ISA::HandyM5Reg current = decoder;
        previous.cpl = current.cpl;
        const bool privilege_only = addressSpace == space && previous == decoder;
        addressSpace = space;
        decoderContext = decoder;
        invalidateTranslations(privilege_only);
        return true;
    }
    return false;
}
FrontendCodeIdentity FrontendCoordinator::identity(Addr address) const
{
    return {address, addressSpace, decoderContext};
}
void
FrontendCoordinator::translated(Addr va, Addr pa,
        std::optional<fastsim::fst::TranslationFragment> facts,
        std::shared_ptr<InstFetchMisses> misses)
{
    va &= ~Addr(lineSize - 1);
    pa &= ~Addr(lineSize - 1);
    fetchedPages.set(pageIndex(pa));
    leases.erase(std::remove_if(leases.begin(), leases.end(),
        [&](const CodeLease &lease) { return lease.virtualBlock == va; }), leases.end());
    leases.push_back({va, pa, std::move(facts), std::move(misses)});
    // Predicted translations must not evict the current decode's lease
    // before its resident bytes can be turned into a DSB template.
    while (leases.size() > instructionBytes->residentCapacity())
        leases.pop_front();
    ++stats.translationValidations;
}

uint8_t
FrontendCoordinator::takeFetchMisses(const FrontendRecord &record) const
{
    uint8_t result = 0;
    Addr va = record.pc->instAddr() & ~Addr(lineSize - 1);
    for (unsigned i = 0; i < record.codeBlockCount; ++i, va += lineSize) {
        const Addr pa = record.codeBlocks[i];
        if (record.source != FrontendSource::Dsb) {
            result |= instructionBytes->takeMisses(va, pa);
        } else {
            for (const auto &lease : leases) {
                if (lease.virtualBlock == va && lease.physicalBlock == pa &&
                    lease.misses)
                    result |= lease.misses->take(false);
            }
        }
    }
    return result;
}

std::shared_ptr<const fastsim::fst::InstructionFetchFacts>
FrontendCoordinator::instructionTranslation(Addr address, unsigned bytes) const
{
    fastsim::fst::InstructionByteWitness witness;
    witness.begin_observed(address,addressSpace & ~uint64_t(0xfff));
    for (const auto& lease:leases) {
        fastsim::fst::TranslationFragment piece;
        piece.virtual_address=lease.virtualBlock;piece.physical_address=lease.physicalBlock;piece.size=lineSize;
        if (lease.translation) piece.mapping=lease.translation->mapping;
        witness.observe(piece);
    }
    return witness.snapshot(bytes);
}

bool
FrontendCoordinator::physicalBlocks(Addr address, unsigned bytes,
        std::array<Addr, 2> &out, unsigned &count, Addr *missing,
        std::span<const Addr> decoded) const
{
    // MITE decode, DSB validation and the dynamic record all need the same
    // executable mapping. An x86 instruction spans at most two lines.
    count = 0;
    const Addr mask = ~Addr(lineSize - 1);
    const Addr last = (address + std::max(bytes, 1u) - 1) & mask;
    for (Addr block = address & mask; ; block += lineSize) {
        auto found = std::find_if(leases.begin(), leases.end(),
            [block](const CodeLease &lease) {
                return lease.virtualBlock == block;
            });
        panic_if(count == out.size(), "Instruction spans too many code lines");
        // A translation-only lookahead may evict the separate lease
        // while MITE still has the original, executable bytes. Only a
        // completed byte decode can supply this evidence. A later DSB
        // hit still validates every block through the normal lease path.
        if (found != leases.end()) {
            out[count] = found->physicalBlock;
            if (!decoded.empty() &&
                (count >= decoded.size() || decoded[count] != out[count])) {
                count = 0;
                return false;
            }
        } else if (count < decoded.size() &&
                   instructionBytes->blockSize() == lineSize &&
                   instructionBytes->retainsMapping(block, decoded[count])) {
            out[count] = decoded[count];
        } else {
            if (missing)
                *missing = block;
            count = 0;
            return false;
        }
        ++count;
        if (block == last)
            return true;
    }
}

DsbLookupResult
FrontendCoordinator::lookup(Addr address, uint64_t cycle)
{
    return dsb->lookup(identity(address), cycle, *this);
}

std::vector<Addr>
FrontendCoordinator::virtualCodeBlocks(Addr physical_block) const
{
    std::vector<Addr> blocks;
    for (const auto &lease : leases)
        if (lease.physicalBlock == physical_block)
            blocks.push_back(lease.virtualBlock);
    return blocks;
}

void FrontendCoordinator::invalidateCode(Addr block)
{
    fusionTail = nullptr;
    dsb->invalidate(block);
    // Physical invalidation revokes only templates using this line. A
    // global epoch change here would reject unrelated pending code fills
    // whenever the snooping instruction port observes a data eviction.
    pendingFills.erase(std::remove_if(pendingFills.begin(), pendingFills.end(),
        [block](const PendingFill &fill) {
            return fill.value.covers(block);
        }), pendingFills.end());
    leases.erase(std::remove_if(leases.begin(), leases.end(),
        [&](const CodeLease &lease) { return lease.physicalBlock == block; }), leases.end());
    if (instructionBytes->matchesPhysicalBlock(block, lineSize))
        instructionBytes->invalidate();
}

bool
InstructionDeliveryQueue::markCodeWrite(ThreadID tid, InstSeqNum after,
                                         Addr block)
{
    bool matched = false;
    for (auto &entry : records) {
        for (auto &member : entry.remaining())
            matched |= member->markCodeWrite(tid, after, block);
    }
    return matched;
}

FrontendRecord *
InstructionDeliveryQueue::findRecord(InstSeqNum sequence)
{
    for (auto &entry : records) {
        for (auto &member : entry.remaining())
            if (member->sequence == sequence) return member.get();
    }
    return nullptr;
}

bool
PendingDeliveries::markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
{
    bool matched = false;
    for (auto &entry : pending)
        for (auto &member : entry.members)
            matched |= member->markCodeWrite(tid, after, block);
    return matched;
}

FrontendRecord *
PendingDeliveries::findRecord(InstSeqNum sequence)
{
    for (auto &entry : pending)
        for (auto &member : entry.members)
            if (member->sequence == sequence) return member.get();
    return nullptr;
}

FrontendCoordinator::LateRetarget
FrontendCoordinator::retargetRecord(InstSeqNum sequence,
        const PCStateBase &target, uint64_t version, InstSeqNum &boundary,
        std::unique_ptr<PCStateBase> &restart)
{
    const auto find = [this](InstSeqNum seq) -> FrontendRecord * {
        auto *record = idq->findRecord(seq);
        return record ? record : deliveries.findRecord(seq);
    };
    auto *record = find(sequence);
    if (!record) return LateRetarget::Missing;
    InstSeqNum replay_leader = record->sequence;
    if (record->allocationGroup &&
        record->allocationGroup->leader != record->allocationGroup->end)
        replay_leader = std::min(replay_leader, record->allocationGroup->leader);
    if (record->deliveryGroup &&
        record->deliveryGroup->leader != record->deliveryGroup->end)
        replay_leader = std::min(replay_leader, record->deliveryGroup->leader);
    if (replay_leader != record->sequence ||
        (record->allocationGroup && record->allocationGroup->end > record->sequence) ||
        (record->deliveryGroup && record->deliveryGroup->end > record->sequence)) {
        auto *leader = find(replay_leader);
        if (!leader) return LateRetarget::AwaitBackend;
        boundary = replay_leader - 1;
        restart.reset(leader->pc->clone());
        return LateRetarget::Replay;
    }
    set(record->predictedPC, target);
    record->prediction.taken = true;
    record->prediction.targetValid = true;
    record->prediction.version = version;
    return LateRetarget::Applied;
}

bool
FrontendCoordinator::markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
{
    pendingFills.erase(std::remove_if(pendingFills.begin(), pendingFills.end(),
        [after, block](const PendingFill &fill) {
            return (fill.last > after || (fill.group && fill.group->end > after)) &&
                fill.value.covers(block);
        }), pendingFills.end());
    bool matched = idq->markCodeWrite(tid, after, block);
    matched |= deliveries.markCodeWrite(tid, after, block);
    return matched;
}
void
FrontendCoordinator::replaceTranslation(Addr page, unsigned shift)
{
    // Capacity replacement loses byte access. Reuse of any decoded
    // template requires a fresh physical-block match in lookup().
    ++stats.translationReplacements;
    instructionBytes->removePage(page, shift);
    leases.erase(std::remove_if(leases.begin(), leases.end(),
        [=](const CodeLease &lease) {
            return (lease.virtualBlock >> shift) == (page >> shift);
        }), leases.end());
}

void
FrontendCoordinator::invalidateTranslations(bool keep_decoded)
{
    ++translationEpochValue;
    fusionTail = nullptr;
    leases.clear();
    instructionBytes->invalidate();
    if (!keep_decoded)
        dsb->invalidateAll();
    pendingFills.clear();
}
void FrontendCoordinator::checkDrain()
{
    if (empty() && drainState() == DrainState::Draining) signalDrainDone();
}
DrainState FrontendCoordinator::drain()
{
    // No successor is required once fetch has stopped for drain.
    fusionTail = nullptr;
    return empty() ? DrainState::Drained : DrainState::Draining;
}

bool
FrontendCoordinator::fusionEligibleBranchAddress(Addr branch_pc)
{
    // For adjacent instructions, the producer's last byte must share a
    // 64-byte block with the branch's first byte.
    return branch_pc % 64 != 0;
}

bool
FrontendCoordinator::fuseBranch(FrontendRecord &previous,
                                FrontendRecord &record, InstSeqNum stride)
{
    if (!canFuseBranch(previous, record.source, record.thread, record.sequence,
                       stride, record.pc->instAddr(), record.instruction))
        return false;
    auto group = previous.allocationGroup;
    auto delivery = previous.deliveryGroup;
    if (!group) {
        group = std::make_shared<AllocationGroup>(
            previous.sequence, record.sequence, previous.sequence,
            record.sequence, stride);
    } else {
        group->branchProducer = previous.sequence;
        group->branch = group->end = record.sequence;
    }
    previous.allocationGroup = record.allocationGroup = std::move(group);
    if (!delivery) {
        delivery = std::make_shared<DeliveryGroup>(previous.sequence,
                                                   record.sequence, stride);
    } else {
        delivery->end = record.sequence;
    }
    previous.deliveryGroup = record.deliveryGroup = std::move(delivery);
    return true;
}

void
FrontendCoordinator::fuseAcrossBatches(std::vector<FrontendRecordPtr> &records,
                                      uint64_t cycle)
{
    if (records.empty()) return;
    auto &next = *records.front();
    if (fusionTail && fuseBranch(*fusionTail, next, owner->instSeqStride())) {
        const auto &group = next.allocationGroup;
        for (auto &fill : pendingFills)
            if (fill.last == fusionTail->sequence) fill.group = group;
    }
    fusionTail = nullptr;
    auto &last = *records.back();
    // Keep one flag-producing instruction as decode lookahead. This avoids
    // making a software preparation-batch boundary a hardware fusion limit.
    if (last.source != FrontendSource::Microcode && !last.prediction.taken &&
        !last.instruction->isControl() &&
        last.instruction->numDestRegs(CCRegClass) &&
        last.instruction->canStartMacroFusion() &&
        (!last.instruction->isMicroop() || last.instruction->isLastMicroop()) &&
        (!last.allocationGroup || !last.allocationGroup->branch)) {
        fusionTail = &last;
        // Give the follower one edge before allowing delivery. Keep the
        // opportunity while older work or a full IDQ prevents transfer.
        fusionHoldUntil = cycle + 2;
    }
}

}
