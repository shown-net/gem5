// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/frontend.hh"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/pcstate.hh"
#include "base/logging.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/cpu.hh"
#include "debug/FrontendDelivery.hh"

namespace gem5::o3
{
namespace {
void describeDemand(FrontendRecord &r)
{
    r.demand = initialDemand(*r.instruction, r.source, r.ordering,
                             r.pc->microPC());
    if (r.deliveryGroup) {
        const bool first = r.sequence == r.deliveryGroup->leader;
        r.demand.frontendUnits = first;
        r.demand.idqUnits = first;
    }
    if (!r.allocationGroup) return;
    const auto &g = *r.allocationGroup;
    const bool first = r.sequence == g.leader;
    r.demand.allocationUnits = first;
    r.demand.allocationGroup = g.leader;
    r.demand.allocationLast = g.end;
    if (!g.independentBackendEntries) {
        r.demand.robUnits = first;
        r.demand.robGroup = g.leader;
        r.demand.robLast = g.end;
        r.demand.schedulerGroup = g.leader;
    }
    r.demand.retirementGroup = g.leader;
    r.demand.retirementLast = g.end;
    r.demand.retirementUops = first;
    r.demand.schedulerActions = r.sequence != g.branch;
}

}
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
    : SimObject(p), budget(p.bytesPerCycle), blocks(p.residentBlocks), stats(this),
      requestDepth(p.requestDepth)
{
    fatal_if(!budget || (budget & (budget - 1)) || !p.bufferBytes ||
             p.bufferBytes % budget || !requestDepth ||
             blocks.size() < requestDepth + 1,
             "Invalid instruction byte geometry");
    for (auto &block : blocks)
        block.data.resize(p.bufferBytes);
}

void
InstructionBytes::waiting(bool translation, bool response, bool retry)
{
    stats.translationWaitCycles += translation;
    stats.responseWaitCycles += response;
    stats.retryWaitCycles += retry;
}

void
InstructionBytes::complete(Addr va, Addr pa, const uint8_t *bytes,
        unsigned count, uint64_t cycle, bool can_reuse,
        std::optional<fastsim::fst::TranslationFragment> facts)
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
    stats.returnedBytes += count;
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

uint64_t
InstructionBytes::nextReady(uint64_t cycle) const
{
    // All replies become usable one cycle after insertion. Only replies
    // from this cycle need a wake, and the ring is invalidated as a whole.
    const auto &last = blocks[nextBlock ? nextBlock - 1 : blocks.size() - 1];
    return last.valid && last.readyCycle > cycle ?
        last.readyCycle : ~uint64_t(0);
}

bool
InstructionBytes::matchesPhysicalBlock(Addr block, unsigned size) const
{
    return std::any_of(blocks.begin(), blocks.end(), [&](const auto &entry) {
        return entry.valid && entry.physicalBase / size == block / size;
    });
}

InstructionBytes::ChunkResult
InstructionBytes::copyChunk(Addr address, unsigned count, uint64_t cycle,
        const std::function<bool(Addr)> &pendingWrite, void *output,
        Addr &physicalAddress, bool &reusable)
{
    if (!count) return ChunkResult::NotReady;
    const auto *first = find(address);
    const auto *last = find(address + count - 1);
    if (!first || !last) return ChunkResult::Missing;
    physicalAddress = first->physicalBase + address - first->virtualBase;
    if (pendingWrite(physicalAddress)) return ChunkResult::Invalidated;
    if (first != last || cycle < first->readyCycle ||
        (address + count - 1) / budget != address / budget)
        return ChunkResult::NotReady;
    const Addr service = address & ~Addr(budget - 1);
    if (serviceCycle == cycle && service != serviceBlock)
        return ChunkResult::NotReady;
    if (serviceCycle != cycle) {
        serviceCycle = cycle;
        serviceBlock = service;
        ++stats.serviceBlocks;
    }
    reusable = first->reusable;
    std::memcpy(output, first->data.data() + address - first->virtualBase, count);
    return ChunkResult::Served;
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
    for (auto &block : blocks) {
        if (block.valid)
            ++stats.invalidations;
        block.valid = block.reusable = false;
        block.translation.reset();
    }
    nextBlock = 0;
}

InstructionDeliveryQueue::Stats::Stats(statistics::Group *parent, unsigned cap)
    : statistics::Group(parent),
      ADD_STAT(enqueuedOps, statistics::units::Count::get(), "Admitted gem5 ops"),
      ADD_STAT(sentOps, statistics::units::Count::get(), "Ops sent to Rename"),
      ADD_STAT(acceptedOps, statistics::units::Count::get(),
               "Functional members actually accepted by Rename"),
      ADD_STAT(cancelledOps, statistics::units::Count::get(),
               "Queued or in-flight ops cancelled before acceptance"),
      ADD_STAT(bypassedOps, statistics::units::Count::get(),
               "New ready ops sent using the remaining ordered output budget"),
      ADD_STAT(sentUnits, statistics::units::Count::get(), "IDQ units sent downstream"),
      ADD_STAT(recycledUnits, statistics::units::Count::get(),
               "IDQ admissions using same-edge Rename acknowledgements"),
      ADD_STAT(fullRefillCycles, statistics::units::Cycle::get(),
               "Full IDQ at opening with at least one same-edge admission"),
      ADD_STAT(deferredBypassCycles, statistics::units::Cycle::get(),
               "Ready IDQ head deferred by recycled credit with width left"),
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
}

InstructionDeliveryQueue::DeliveryPtr
InstructionDeliveryQueue::beginDelivery(std::vector<FrontendRecordPtr> members,
        unsigned units, uint64_t ready)
{
    fatal_if(members.empty(), "Empty IDQ delivery");
    if (!records.empty())
        fatal_if(records.back()->members.back()->sequence >=
                     members.front()->sequence,
                 "IDQ delivery sequence order violation");
    unsigned declared = 0;
    InstSeqNum previous = 0;
    for (const auto &member : members) {
        fatal_if(previous && member->sequence <= previous,
                 "IDQ member sequence order violation");
        previous = member->sequence;
        declared += member->demand.idqUnits;
    }
    fatal_if(declared != units, "IDQ delivery slot count mismatch");
    auto delivery = std::make_shared<Delivery>();
    delivery->group = members.front()->deliveryGroup;
    delivery->ready = ready;
    delivery->expectedUnits = units;
    for (auto &member : members)
        delivery->members.push_back(std::move(member));
    stats.enqueuedOps += delivery->members.size();
    records.push_back(delivery);
    return delivery;
}

void
InstructionDeliveryQueue::enqueueUnit(const DeliveryPtr &delivery)
{
    fatal_if(!freeEntries() || records.empty() ||
             records.back() != delivery ||
             delivery->arrivedUnits >= delivery->expectedUnits,
             "Invalid incremental IDQ delivery");
    fatal_if(!nextItemId, "IDQ delivery item identifier overflow");
    if (!delivery->arrivedUnits)
        delivery->firstItemId = nextItemId;
    ++nextItemId;
    ++delivery->arrivedUnits;
    credits.enqueue();
}

bool
InstructionDeliveryQueue::headReady(uint64_t cycle) const
{
    return !records.empty() && records.front()->ready <= cycle &&
        (headSlots() ||
         records.front()->sentUnits == records.front()->expectedUnits);
}

DecodeDelivery
InstructionDeliveryQueue::peekDelivery() const
{
    const auto &delivery = *records.front();
    const bool send_item = headSlots();
    DecodeDelivery result;
    result.itemId = send_item ? delivery.firstItemId + delivery.sentUnits : 0;
    result.thread = delivery.members.front()->thread;
    for (const auto &member : delivery.members) {
        const auto &group = member->allocationGroup;
        result.members.push_back({member->sequence, delivery.expectedUnits,
            group ? group->leader : member->sequence,
            group ? group->end : member->sequence});
        if (!send_item)
            break;
    }
    return result;
}

InstructionDeliveryQueue::Sent
InstructionDeliveryQueue::send(uint64_t cycle, const DecodeDelivery &packet,
                               IdqCredits::Edge &edge)
{
    assert(headReady(cycle));
    const auto &delivery = records.front();
    const unsigned units = headSlots();
    DPRINTF(FrontendDelivery,
            "IDQ_SEND item=%llu units=%u refs=%u sent=%u expected=%u queued=%u flight=%u\n",
            packet.itemId, units, unsigned(packet.members.size()), delivery->sentUnits,
            delivery->expectedUnits, credits.queued(), credits.inFlight());
    for (const auto &ref : packet.members)
        DPRINTF(FrontendDelivery,
                "IDQ_REF item=%llu seq=%llu required=%u group=%llu..%llu\n",
                packet.itemId, ref.sequence, ref.requiredItems,
                ref.allocationFirst, ref.allocationLast);
    if (units) {
        if (!delivery->sentUnits) {
            delivery->firstSentCycle = cycle;
        } else if (!delivery->crossedCycle &&
                   delivery->firstSentCycle != cycle) {
            delivery->crossedCycle = true;
            ++stats.multiCycleDeliveries;
        }
        edge.send(packet.itemId, delivery->members.front()->sequence);
        ++delivery->sentUnits;
        ++stats.sentUnits;
    }
    FrontendRecordPtr record;
    if (delivery->sentUnits == delivery->expectedUnits) {
        if (delivery->ready == cycle)
            ++stats.bypassedOps;
        record = std::move(delivery->members.front());
        delivery->members.pop_front();
        fatal_if(!inFlight.emplace(record->sequence,
                 InFlight{record->allocationGroup, delivery->group}).second,
                 "Duplicate IDQ member send");
        ++stats.sentOps;
        if (delivery->members.empty())
            records.pop_front();
    }
    return {std::move(record)};
}

void
InstructionDeliveryQueue::accepted(InstSeqNum sequence)
{
    auto found = inFlight.find(sequence);
    fatal_if(found == inFlight.end(),
             "Rename acceptance without an outstanding IDQ operation");
    inFlight.erase(found);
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
    if (edge.deferredBypass()) ++stats.deferredBypassCycles;
    stats.occupancy.sample(occupied());
}

void
InstructionDeliveryQueue::collectTruncatedGroups(InstSeqNum through,
        std::set<AllocationGroupPtr> &groups) const
{
    for (const auto &entry : records)
        for (const auto &member : entry->members) {
            const auto &group = member->allocationGroup;
            if (group && group->leader <= through && group->end > through)
                groups.insert(group);
        }
    for (const auto &[sequence, entry] : inFlight) {
        const auto &group = entry.allocationGroup;
        if (group && group->leader <= through && group->end > through)
            groups.insert(group);
    }
}

void
InstructionDeliveryQueue::refreshGroups(const std::set<AllocationGroupPtr> &groups)
{
    for (auto &entry : records) {
        for (auto &member : entry->members)
            if (groups.count(member->allocationGroup))
                describeDemand(*member);
    }
}

void
InstructionDeliveryQueue::cancelAfter(InstSeqNum through)
{
    DPRINTF(FrontendDelivery, "IDQ_CANCEL through=%llu queued=%u flight=%u\n",
            through, credits.queued(), credits.inFlight());
    unsigned cancelled = 0;
    while (!records.empty()) {
        const auto &delivery = records.back();
        while (!delivery->members.empty() &&
               delivery->members.back()->sequence > through) {
            const auto &group = delivery->members.back()->allocationGroup;
            if (group)
                group->truncate(through);
            delivery->members.pop_back();
            ++stats.cancelledOps;
        }
        if (delivery->group)
            delivery->group->truncate(through);
        if (!delivery->members.empty())
            break;
        if (delivery->sentUnits && delivery->sentUnits < delivery->expectedUnits)
            ++stats.partialDeliveryCancels;
        cancelled += delivery->arrivedUnits - delivery->sentUnits;
        records.pop_back();
    }
    auto begin = inFlight.upper_bound(through);
    for (auto it = begin; it != inFlight.end(); ++it) {
        if (it->second.allocationGroup)
            it->second.allocationGroup->truncate(through);
        if (it->second.deliveryGroup)
            it->second.deliveryGroup->truncate(through);
    }
    stats.cancelledOps += std::distance(begin, inFlight.end());
    inFlight.erase(begin, inFlight.end());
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

MiteService::Stats::Stats(statistics::Group *parent, unsigned budget,
                          unsigned batch_limit)
    : statistics::Group(parent),
      ADD_STAT(acceptedInstructions, statistics::units::Count::get(),
               "Machine instructions accepted into source service"),
      ADD_STAT(deliveredOps, statistics::units::Count::get(),
               "Gem5 operations delivered from source service into IDQ"),
      ADD_STAT(deliveredSlots, statistics::units::Count::get(),
               "Delivery slots consumed at the source"),
      ADD_STAT(activeCycles, statistics::units::Cycle::get(),
               "Cycles delivering at least one item or functional record into IDQ"),
      ADD_STAT(cyclesGe6, statistics::units::Cycle::get(),
               "Cycles delivering at least six proxy operations, not maximum width"),
      ADD_STAT(backpressureCycles, statistics::units::Cycle::get(),
               "Ready source cycles blocked by IDQ admission capacity"),
      ADD_STAT(cancelledOps, statistics::units::Count::get(),
               "Service operations cancelled before IDQ admission"),
      ADD_STAT(delivery, statistics::units::Count::get(),
               "Per-cycle source delivery distribution"),
      ADD_STAT(sourceOps, statistics::units::Count::get(),
               "IDQ deliveries by model source; microcode loops are not hardware MS uops"),
      ADD_STAT(sourceCycles, statistics::units::Cycle::get(),
               "IDQ delivery cycles by source"),
      ADD_STAT(sourceCyclesGe6, statistics::units::Cycle::get(),
               "Source cycles delivering at least six proxy operations"),
      ADD_STAT(sourceWidths, statistics::units::Count::get(),
               "Nonempty delivery groups by source and operation count"),
      ADD_STAT(sourceSlots, statistics::units::Count::get(),
               "Delivery slots consumed by model source"),
      ADD_STAT(sourceSlotCycles, statistics::units::Cycle::get(),
               "Cycles delivering source slots"),
      ADD_STAT(sourceSlotCyclesGe6, statistics::units::Cycle::get(),
               "Source cycles delivering at least six source slots"),
      ADD_STAT(sourceSlotWidths, statistics::units::Count::get(),
               "Nonempty deliveries by source and source-slot count")
{
    const unsigned max_records = std::max({4 * budget, 4u * MaxWidth, batch_limit});
    delivery.init(0, max_records, 1);
    sourceWidths.init(3, max_records + 1);
    sourceSlotWidths.init(3, budget + 1);
    sourceWidths.subname(0, "mite");
    sourceWidths.subname(1, "dsb");
    sourceWidths.subname(2, "ms");
    sourceSlotWidths.subname(0, "mite");
    sourceSlotWidths.subname(1, "dsb");
    sourceSlotWidths.subname(2, "ms");
    for (unsigned i = 0; i <= max_records; ++i)
        sourceWidths.ysubname(i, std::to_string(i));
    for (unsigned i = 0; i <= budget; ++i)
        sourceSlotWidths.ysubname(i, std::to_string(i));
    for (auto *v : {&sourceOps, &sourceCycles, &sourceCyclesGe6,
                    &sourceSlots, &sourceSlotCycles, &sourceSlotCyclesGe6}) {
        v->init(3);
        v->subname(0, "mite");
        v->subname(1, "dsb");
        v->subname(2, "ms");
    }
}

MiteService::MiteService(const MiteServiceParams &p)
    : SimObject(p), instructionBudget(p.instructionsPerBatch),
      outputBudget(p.opsPerCycle), batchLimit(p.batchOps), latency(p.latency),
      stats(this, p.opsPerCycle, p.batchOps)
{
    fatal_if(!instructionBudget || !outputBudget || !batchLimit,
             "Source service budgets must be positive");
}

void
MiteService::submit(std::vector<FrontendRecordPtr> records,
        unsigned instructions, uint64_t cycle)
{
    fatal_if(records.empty() || instructions > instructionBudget,
             "Source accepting batch violates its capacity or budget");
    const uint64_t ready = std::max(cycle + uint64_t(latency),
        pending.empty() ? uint64_t(0) : pending.back().ready);
    for (auto &record : records) {
        const unsigned units = record->demand.frontendUnits;
        pending.push_back({std::move(record), ready, 0, units});
        unadmittedSlots += units;
    }
    refill();
    stats.acceptedInstructions += instructions;
}

bool
MiteService::hasUnadmitted() const
{
    return unadmittedSlots != 0;
}

void
MiteService::refill()
{
    if (!unadmittedSlots || !freeBatchSlots()) return;
    auto admit = [this](unsigned &unadmitted, unsigned &resident) {
        const unsigned n = std::min(unadmitted, freeBatchSlots());
        unadmitted -= n;
        unadmittedSlots -= n;
        resident += n;
        pendingSlots += n;
    };
    if (active) {
        admit(active->unadmitted, active->resident);
        if (!unadmittedSlots || !freeBatchSlots()) return;
    }
    for (auto &entry : pending) {
        admit(entry.unadmitted, entry.resident);
        if (!unadmittedSlots || !freeBatchSlots()) return;
    }
}

void
MiteService::collectTruncatedGroups(InstSeqNum through,
        std::set<AllocationGroupPtr> &groups) const
{
    if (active) {
        for (const auto &member : active->members) {
            const auto &group = member.allocationGroup;
            if (group && group->leader <= through && group->end > through)
                groups.insert(group);
        }
    }
    for (const auto &entry : pending) {
        const auto &group = entry.record->allocationGroup;
        if (group && group->leader <= through && group->end > through)
            groups.insert(group);
    }
}

void
MiteService::refreshGroups(const std::set<AllocationGroupPtr> &groups)
{
    for (auto &entry : pending) {
        if (!groups.count(entry.record->allocationGroup))
            continue;
        const unsigned before = entry.record->demand.frontendUnits;
        describeDemand(*entry.record);
        panic_if(before != entry.record->demand.frontendUnits,
                 "Delivery cost changed after source admission");
    }
    panic_if(pendingSlots > batchLimit, "Source credit overflow after truncation");
}

void
MiteService::refreshTailGroup(const AllocationGroupPtr &group)
{
    assert(group && !pending.empty() &&
           pending.back().record->allocationGroup == group);
    for (auto it = pending.rbegin(); it != pending.rend() &&
         it->record->allocationGroup == group; ++it) {
        const unsigned before = it->record->demand.frontendUnits;
        describeDemand(*it->record);
        panic_if(before != it->record->demand.frontendUnits,
                 "Delivery cost changed after source admission");
    }
    assert(pendingSlots <= batchLimit);
}

void
MiteService::waitForHead(bool no_credit)
{
    // Source-side replenishment is independent of IDQ eligibility.
    refill();
    stats.delivery.sample(0);
    if (no_credit) ++stats.backpressureCycles;
}

unsigned
MiteService::deliver(InstructionDeliveryQueue &idq, uint64_t cycle,
        InstSeqNum before, bool accept_metadata,
        const std::function<void(const FrontendDeliveryInfo &, unsigned, bool,
                                 uint64_t)> &observe)
{
    metadataBlocked = false;
    if (dsbTakenCycle == cycle)
        return 0;
    // Slots beyond source capacity remain unadmitted metadata. Refill once
    // per cycle, in program order, before using this cycle's source width.
    refill();
    if ((cycle & 4095) == 0 && !idle()) {
        const auto head = headInfo();
        DPRINTF(FrontendDelivery,
                "SOURCE_WAIT head=%llu pending=%u resident=%u unadmitted=%u "
                "active=%u sent=%u total=%u idq_free=%u\n",
                head.sequence, unsigned(pending.size()), pendingSlots,
                unadmittedSlots, bool(active), active ? active->sent : 0,
                active ? active->total : 0, idq.freeEntries());
    }
    unsigned delivered = 0, delivered_slots = 0;
    unsigned sources[3] = {}, source_slots[3] = {};
    while (delivered < 4 * outputBudget) {
        if (!active) {
            if (pending.empty() || pending.front().ready > cycle ||
                pending.front().record->sequence >= before)
                break;
            // DSB templates use a 64-byte region identity. A different
            // region needs the next source observation even if this edge
            // has unused width; keep the unconsumed record at the head.
            if (pending.front().record->source == FrontendSource::Dsb &&
                dsbRegionCycle == cycle && dsbRegion !=
                    (pending.front().record->pc->instAddr() >> 6)) {
                dsbTakenCycle = cycle;
                break;
            }
            const auto group = pending.front().record->deliveryGroup;
            auto end = pending.begin();
            unsigned total = 0, idq_units = 0, resident = 0, unadmitted = 0;
            InstSeqNum last = 0;
            do {
                if (end->ready > cycle || end->record->sequence >= before)
                    break;
                total += end->record->demand.frontendUnits;
                idq_units += end->record->demand.idqUnits;
                resident += end->resident;
                unadmitted += end->unadmitted;
                last = end->record->sequence;
                ++end;
            } while (group && end != pending.end() &&
                     end->record->deliveryGroup == group);
            if (group && last < group->end)
                break;
            panic_if(total != idq_units,
                     "Source and IDQ delivery item counts disagree");
            if (!total && !accept_metadata) {
                metadataBlocked = true;
                break;
            }
            if (total && delivered_slots == outputBudget)
                break;
            if (total && (!resident || !idq.freeEntries())) {
                if (!idq.freeEntries()) ++stats.backpressureCycles;
                break;
            }
            std::vector<FrontendRecordPtr> members;
            ActiveDelivery current;
            current.codeRegion = pending.front().record->pc->instAddr() >> 6;
            current.resident = resident;
            current.unadmitted = unadmitted;
            current.total = total;
            const auto count = std::distance(pending.begin(), end);
            const unsigned max_records =
                std::max({4 * outputBudget, 4u * MaxWidth, batchLimit});
            if (delivered && delivered + count > max_records)
                break;
            for (std::ptrdiff_t i = 0; i < count; ++i) {
                current.takenDsb |=
                    pending.front().record->source == FrontendSource::Dsb &&
                    pending.front().record->prediction.taken;
                current.members.emplace_back(*pending.front().record);
                members.push_back(std::move(pending.front().record));
                pending.pop_front();
            }
            current.delivery = idq.beginDelivery(std::move(members),
                                                  idq_units, cycle);
            active = std::move(current);
            DPRINTF(FrontendDelivery,
                    "SOURCE_BEGIN head=%llu members=%u total=%u resident=%u unadmitted=%u\n",
                    active->members.front().sequence, unsigned(active->members.size()),
                    active->total, active->resident, active->unadmitted);
        }
        auto &current = *active;
        if (current.members.front().sequence >= before)
            break;
        const unsigned source =
            static_cast<unsigned>(current.members.front().source);
        if (current.members.front().source == FrontendSource::Dsb) {
            dsbRegionCycle = cycle;
            dsbRegion = current.codeRegion;
        }
        while (current.sent < current.total && current.resident &&
               delivered_slots < outputBudget && idq.freeEntries()) {
            idq.enqueueUnit(current.delivery);
            --current.resident;
            --pendingSlots;
            ++current.sent;
            ++delivered_slots;
            ++source_slots[source];
            if (observe)
                observe(current.members.front(), 1,
                        current.sent == current.total, cycle);
        }
        if (current.sent != current.total) {
            if (!idq.freeEntries()) ++stats.backpressureCycles;
            break;
        }
        const bool taken_dsb = current.takenDsb;
        for (const auto &member : current.members) {
            const unsigned member_source = static_cast<unsigned>(member.source);
            ++sources[member_source];
            if (observe && !member.frontendUnits)
                observe(member, 0, true, cycle);
            deliveredThrough = member.sequence;
            ++delivered;
        }
        active.reset();
        if (taken_dsb) {
            // A taken target ends this DSB observation. Its remaining
            // width cannot supply the next target on the same cycle,
            // including a repeated coordinator call after refill.
            dsbTakenCycle = cycle;
            break;
        }
    }
    stats.deliveredOps += delivered;
    stats.deliveredSlots += delivered_slots;
    if (delivered || delivered_slots)
        ++stats.activeCycles;
    if (delivered >= 6)
        ++stats.cyclesGe6;
    stats.delivery.sample(delivered);
    for (unsigned i = 0; i < 3; ++i) {
        stats.sourceOps[i] += sources[i];
        if (sources[i]) ++stats.sourceCycles[i];
        if (sources[i] >= 6) ++stats.sourceCyclesGe6[i];
        if (collectSourceWidths && sources[i])
            ++stats.sourceWidths[i][sources[i]];
        stats.sourceSlots[i] += source_slots[i];
        if (source_slots[i]) ++stats.sourceSlotCycles[i];
        if (source_slots[i] >= 6) ++stats.sourceSlotCyclesGe6[i];
        if (collectSourceSlotWidths && source_slots[i])
            ++stats.sourceSlotWidths[i][source_slots[i]];
    }
    checkDrain();
    return delivered;
}

void
MiteService::cancelAfter(InstSeqNum through)
{
    if (active) {
        auto &members = active->members;
        const auto removed = std::remove_if(members.begin(), members.end(),
            [through](const FrontendDeliveryInfo &member) {
                if (member.allocationGroup)
                    member.allocationGroup->truncate(through);
                if (member.deliveryGroup)
                    member.deliveryGroup->truncate(through);
                return member.sequence > through;
            });
        stats.cancelledOps += std::distance(removed, members.end());
        members.erase(removed, members.end());
        if (members.empty()) {
            pendingSlots -= active->resident;
            unadmittedSlots -= active->unadmitted;
            active.reset();
        }
    }
    while (!pending.empty() && pending.back().record->sequence > through) {
        if (pending.back().record->allocationGroup)
            pending.back().record->allocationGroup->truncate(through);
        if (pending.back().record->deliveryGroup)
            pending.back().record->deliveryGroup->truncate(through);
        pendingSlots -= pending.back().resident;
        unadmittedSlots -= pending.back().unadmitted;
        pending.pop_back();
        ++stats.cancelledOps;
    }
    checkDrain();
}
void MiteService::reset() { cancelAfter(0); }
void MiteService::checkDrain()
{
    if (idle() && drainState() == DrainState::Draining)
        signalDrainDone();
}
DrainState MiteService::drain()
{
    return idle() ? DrainState::Drained : DrainState::Draining;
}

DsbTemplates::CacheStats::CacheStats(statistics::Group *parent)
    : statistics::Group(parent, "templates"),
      ADD_STAT(lookups, statistics::units::Count::get(), "Template lookups"),
      ADD_STAT(hits, statistics::units::Count::get(), "Validated template hits"),
      ADD_STAT(fills, statistics::units::Count::get(), "Complete template fills"),
      ADD_STAT(evictions, statistics::units::Count::get(), "Decoded entry LRU evictions"),
      ADD_STAT(invalidatedTemplates, statistics::units::Count::get(),
               "Templates invalidated by code or translation context changes"),
      ADD_STAT(staleFills, statistics::units::Count::get(),
               "Fills rejected after an intervening invalidation"),
      ADD_STAT(oversizeTemplates, statistics::units::Count::get(),
               "Templates exceeding the configured operation capacity")
{}

DsbTemplates::DsbTemplates(const DsbTemplatesParams &p)
    : MiteService(p), numSets(p.numSets), associativity(p.associativity),
      opsPerEntry(p.opsPerEntry), maxRegionOps(p.maxRegionOps),
      sets(p.numSets), cacheStats(this)
{
    fatal_if(!numSets || (numSets & (numSets - 1)) || !associativity ||
             !opsPerEntry, "DSB needs nonzero power-of-two sets and geometry");
}

unsigned
DsbTemplates::setIndex(Addr address) const
{
    return (address >> 6) & (numSets - 1);
}

void
DsbTemplates::erase(Entry entry)
{
    auto &entries = sets[setIndex(entry->members.front().identity.address)];
    for (const auto &member : entry->members) {
        index.erase(member.identity);
        for (Addr block : member.physicalBlocks) {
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
    if (found == index.end()) return nullptr;
    const auto &member = found->second.entry->members[found->second.member];
    return member.available <= cycle ? &member : nullptr;
}

DsbLookupResult
DsbTemplates::lookup(const FrontendCodeIdentity &identity,
        uint64_t cycle,
        const std::function<bool(Addr, unsigned, std::vector<Addr> &, Addr &)> &resolve)
{
    auto found = index.find(identity);
    if (found == index.end()) {
        ++cacheStats.lookups;
        return {DsbLookupResult::State::Miss};
    }
    const auto entry = found->second.entry;
    const size_t member_index = found->second.member;
    const auto &member = entry->members[member_index];
    if (member.available > cycle) {
        ++cacheStats.lookups;
        return {DsbLookupResult::State::Miss};
    }
    std::vector<Addr> validated_blocks;
    Addr missing = 0;
    if (!resolve(identity.address, member.bytes, validated_blocks, missing))
        return {DsbLookupResult::State::NeedsValidation, nullptr, missing};
    ++cacheStats.lookups;
    if (member.physicalBlocks != validated_blocks) {
        cacheStats.invalidatedTemplates += entry->members.size();
        erase(entry);
        return {DsbLookupResult::State::Miss};
    }
    auto &entries = sets[setIndex(identity.address)];
    entries.splice(entries.begin(), entries, entry);
    ++cacheStats.hits;
    return {DsbLookupResult::State::Hit, &entry->members[member_index]};
}

unsigned
FrontendTemplate::encodedSlots() const
{
    if (macroop && macroop->usesMicrocodeService())
        return std::max(1U, macroop->microcodePrefixOps());
    if (macroop && macroop->encodedDeliverySlots)
        return *macroop->encodedDeliverySlots;
    if (macroop && macroop->instructionGroups) {
        unsigned slots = 0;
        for (unsigned i = 0; i < operations.size(); ++i) {
            const auto group = instructionMemberGroup(macroop.get(), i, true);
            if (group.count > 1) {
                slots += i == group.first;
            } else {
                const auto &demand = operations[i]->memberDemand;
                slots += demand ? demand->encodedSlots : 1;
            }
        }
        return slots;
    }
    unsigned slots = 0;
    for (unsigned i = 0; i < operations.size(); ++i) {
        const auto &op = operations[i];
        const auto &demand = op->memberDemand;
        slots += demand ? demand->encodedSlots : 1;
    }
    return slots;
}

bool
DsbTemplates::fill(FrontendTemplate value, uint64_t accepted_epoch,
        uint64_t cycle, bool dedicated)
{
    if (accepted_epoch != codeEpoch) {
        ++cacheStats.staleFills;
        return false;
    }
    if ((value.operations.empty() &&
         !(value.macroop && value.macroop->usesMicrocodeService())) ||
        value.physicalBlocks.empty())
        return false;
    // Sequencer entry points occupy their own DSB entry. Delivery units
    // are selected independently when the template is used.
    const unsigned units = dedicated ? opsPerEntry : value.encodedSlots();
    if (units > opsPerEntry) {
        ++cacheStats.oversizeTemplates;
        return false;
    }
    for (size_t i = 0; i < value.operations.size(); ++i) {
        const auto &op = value.operations[i];
        if (op->isControl() && (i + 1 != value.operations.size() ||
            (op->isMicroop() && !op->isLastMicroop())))
            return false;
    }
    auto existing = index.find(value.identity);
    if (existing != index.end())
        erase(existing->second.entry);
    auto &entries = sets[setIndex(value.identity.address)];
    const auto same_region = [&value](const CacheEntry &entry) {
        const auto &identity = entry.members.front().identity;
        return identity.addressSpace == value.identity.addressSpace &&
            identity.decoderContext == value.identity.decoderContext &&
            (identity.address >> 6) == (value.identity.address >> 6);
    };
    if (maxRegionOps) {
        unsigned region_units = units;
        for (const auto &entry : entries)
            if (same_region(entry))
                region_units += entry.units;
        if (region_units > maxRegionOps) {
            // A failed region qualification discards its partial templates.
            // The bounded cache itself owns this state; redecoding on the
            // next traversal may qualify a different observed path.
            for (auto it = entries.begin(); it != entries.end();) {
                auto entry = it++;
                if (same_region(*entry))
                    erase(entry);
            }
            ++cacheStats.oversizeTemplates;
            return false;
        }
    }
    // Pack consecutive instructions from the same observed path. A taken
    // branch seals its entry; this is an effective model, not a physical tag.
    auto target = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const auto &first = it->members.front();
        const auto &last = it->members.back();
        if (!it->closed && it->units + units <= opsPerEntry &&
            first.identity.addressSpace == value.identity.addressSpace &&
            first.identity.decoderContext == value.identity.decoderContext &&
            (first.identity.address >> 6) == (value.identity.address >> 6) &&
            last.identity.address + last.bytes == value.identity.address)
            target = it;
    }
    if (target == entries.end()) {
        if (entries.size() >= associativity) {
            erase(std::prev(entries.end()));
            ++cacheStats.evictions;
        }
        entries.emplace_front();
        target = entries.begin();
    } else {
        entries.splice(entries.begin(), entries, target);
    }
    value.available = cycle + 1;
    const bool closed = value.endsEntry;
    target->members.push_back(std::move(value));
    target->units += units;
    target->closed = closed;
    const size_t offset = target->members.size() - 1;
    index.emplace(target->members.back().identity, Location{target, offset});
    for (Addr block : target->members.back().physicalBlocks)
        physicalIndex[block].insert(&*target);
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
               "Arbitrations among nonempty source queues"),
      ADD_STAT(sourceWaitCycles, statistics::units::Cycle::get(),
               "Oldest source waiting on preparation, fusion or IDQ space"),
      ADD_STAT(sourceTransitions, statistics::units::Count::get(),
               "Source changes at actual IDQ handoff"),
      ADD_STAT(dsbToMiteDeliveries, statistics::units::Count::get(),
               "Observed DSB-to-MITE source transitions at IDQ handoff; model diagnostic"),
      ADD_STAT(switchWaitCycles, statistics::units::Cycle::get(),
               "Observed frontend cycles in a DSB to MITE wait; not a certified hardware penalty"),
      ADD_STAT(switchWaitRenameBlocked, statistics::units::Cycle::get(),
               "Switch-wait cycles overlapping Rename backpressure"),
      ADD_STAT(switchWaitIdqFull, statistics::units::Cycle::get(),
               "Switch-wait cycles overlapping a full IDQ"),
      ADD_STAT(outputs, statistics::units::Count::get(), "IDQ output operations"),
      ADD_STAT(redirects, statistics::units::Count::get(), "Frontend cancellations"),
      ADD_STAT(translationValidations, statistics::units::Count::get(),
               "Native Execute translation completions used to validate code"),
      ADD_STAT(allocationOps, statistics::units::Count::get(),
               "Frontend records actually accepted by Rename"),
      ADD_STAT(allocationSlots, statistics::units::Count::get(),
               "Allocation units accepted by Rename, including fused pairs"),
      ADD_STAT(allocationCycles, statistics::units::Cycle::get(),
               "Observed active Rename cycles"),
      ADD_STAT(notDeliveredSlots, statistics::units::Count::get(),
               "Missing IDQ output units within the delayed receiver-capacity candidate"),
      ADD_STAT(fullReceiverNotDeliveredSlots, statistics::units::Count::get(),
               "Missing IDQ output units when the delayed receiver can accept the full output width"),
      ADD_STAT(backendAcceptingCycles, statistics::units::Cycle::get(),
               "IDQ output cycles with positive receiver capacity and no backward block"),
      ADD_STAT(backendBlockedCycles, statistics::units::Cycle::get(),
               "IDQ output cycles excluded by actual backward block or zero receiver capacity"),
      ADD_STAT(notDeliveredOps, statistics::units::Count::get(),
               "Missing IDQ output records, clipped to the receiver-capacity candidate"),
      ADD_STAT(zeroDeliveryCycles, statistics::units::Cycle::get(),
               "Receiver-accepting cycles with no actual IDQ output"),
      ADD_STAT(fullDeliveryCycles, statistics::units::Cycle::get(),
               "Receiver-accepting IDQ output cycles delivering the configured full width"),
      ADD_STAT(receiverUnknownCycles, statistics::units::Cycle::get(),
               "IDQ output cycles without a valid delayed receiver observation"),
      ADD_STAT(partialReceiverCycles, statistics::units::Cycle::get(),
               "Receiver-accepting IDQ output cycles with capacity below the full width"),
      ADD_STAT(allocationWidths, statistics::units::Count::get(),
               "Actual Rename acceptance width, independently of IDQ output"),
      ADD_STAT(backendBlocks, statistics::units::Cycle::get(),
               "Exclusion reasons; multiple reasons may overlap"),
      ADD_STAT(sqHeadroomAcceptingCycles, statistics::units::Cycle::get(),
               "Receiver-accepting IDQ output cycles by delayed free SQ entries"),
      ADD_STAT(sqHeadroomMissingSlots, statistics::units::Count::get(),
               "Missing IDQ output units by delayed free SQ entries; correlation only")
{}

FrontendCoordinator::FrontendCoordinator(const FrontendCoordinatorParams &p)
    : SimObject(p),
      stats(this),
      instructionBytes(p.instructionBytes), mite(p.mite), dsb(p.dsb),
      ms(p.ms), idq(p.idq)
{}

uint64_t
FrontendCoordinator::nextReady(uint64_t now) const
{
    uint64_t due = idq->nextReady(now);
    // A parked tail may be the only obstacle to its otherwise ready batch.
    if (fusionTail && fusionTailExpiry > now)
        due = std::min(due, fusionTailExpiry);
    for (auto *service : {mite, static_cast<MiteService *>(dsb),
                          static_cast<MiteService *>(ms)})
        due = std::min(due, service->nextReady(now));
    return due;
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
    stats.sqHeadroomAcceptingCycles.init(outputWidth + 1);
    stats.sqHeadroomMissingSlots.init(outputWidth + 1);
    for (unsigned i = 0; i <= outputWidth; ++i) {
        const std::string label = i == outputWidth ?
            "at_least_" + std::to_string(i) : std::to_string(i);
        stats.sqHeadroomAcceptingCycles.subname(i, label);
        stats.sqHeadroomMissingSlots.subname(i, label);
    }
}

MiteService *FrontendCoordinator::sourceService(FrontendSource source) const
{
    if (source == FrontendSource::Dsb) return dsb;
    if (source == FrontendSource::Microcode) return ms;
    return mite;
}
bool FrontendCoordinator::canAccept(FrontendSource source) const
{
    return !stoppedThisCycle && sourceService(source)->accepting();
}
bool
FrontendCoordinator::canAcceptFusionFollower(FrontendSource source,
        const StaticInstPtr &root, const PCStateBase &at, ThreadID tid,
        InstSeqNum next, uint64_t cycle) const
{
    if (stoppedThisCycle || !owner || !root || !fusionTail ||
        cycle >= fusionTailExpiry ||
        source == FrontendSource::Microcode || fusionTail->source != source ||
        fusionTail->thread != tid || fusionTail->prediction.taken ||
        next != fusionTail->sequence + owner->instSeqStride() ||
        !sourceService(source)->pendingFusionTail(fusionTail) ||
        fusionTail->predictedPC->instAddr() != at.instAddr() ||
        fusionTail->pc->instAddr() + fusionTail->instruction->size() != at.instAddr() ||
        !fusionEligibleBranchAddress(at.instAddr()))
        return false;
    if (root->usesMicrocodeService() ||
        (root->isMacroop() && root->functionalMicroops() != 1))
        return false;
    const auto op = root->isMacroop() ? root->fetchMicroop(0) : root;
    return op && (!op->isMicroop() || op->isLastMicroop()) &&
        fusionTail->instruction->canMacroFuseWith(*op);
}
void FrontendCoordinator::allocation(unsigned accepted, unsigned slots)
{
    panic_if(slots > outputWidth, "Rename acceptance exceeds allocation width");
    ++stats.allocationCycles;
    stats.allocationOps += accepted;
    stats.allocationSlots += slots;
    ++stats.allocationWidths[accepted];
}
void
FrontendCoordinator::accountWait(uint64_t cycles,
                                 const TimeStruct::RenameComm &receiver)
{
    stats.allocationCycles += cycles;
    stats.allocationWidths[0] += cycles;
    idq->accountWait(cycles);
    if (!receiver.receiverValid) {
        stats.receiverUnknownCycles += cycles;
    } else if (!receiver.receiverCapacity) {
        stats.backendBlockedCycles += cycles;
        for (unsigned i = 0; i < 7; ++i)
            if (receiver.receiverBlocks & (1U << i))
                stats.backendBlocks[i] += cycles;
    } else {
        const unsigned width = std::min(receiver.receiverCapacity, outputWidth);
        const unsigned sq = std::min(receiver.freeSQEntries, outputWidth);
        stats.backendAcceptingCycles += cycles;
        stats.notDeliveredSlots += cycles * width;
        stats.sqHeadroomAcceptingCycles[sq] += cycles;
        stats.sqHeadroomMissingSlots[sq] += cycles * width;
        if (width == outputWidth)
            stats.fullReceiverNotDeliveredSlots += cycles * width;
        else
            stats.partialReceiverCycles += cycles;
        stats.notDeliveredOps += cycles * width;
        stats.zeroDeliveryCycles += cycles;
        emptyDeliveryStreak = std::min<uint64_t>(512, emptyDeliveryStreak + cycles);
    }
}

bool FrontendCoordinator::empty() const
{
    return mite->idle() && dsb->idle() && ms->idle() &&
        idq->empty() && pendingFills.empty();
}

MiteService *
FrontendCoordinator::oldestSource()
{
    if (sourceOffer) return sourceOffer->service;

    auto &offer = sourceOffer.emplace();
    for (auto *service : {mite, static_cast<MiteService *>(dsb),
                          static_cast<MiteService *>(ms)}) {
        if (service->idle()) continue;
        if (!offer.service ||
            service->headSequence() < offer.service->headSequence()) {
            if (offer.service) offer.before = offer.service->headSequence();
            offer.service = service;
        } else {
            offer.before = std::min(offer.before, service->headSequence());
        }
    }
    if (offer.service) ++stats.sourceSelections;
    return offer.service;
}

void
FrontendCoordinator::discardSourceOffer()
{
    if (sourceOffer && sourceOffer->service) sourceOffer->wait.cancel();
    sourceOffer.reset();
}

void
FrontendCoordinator::advance(uint64_t cycle, bool rename_blocked,
        const TimeStruct::RenameComm &receiver,
        const std::function<bool(InstructionDeliveryQueue::Sent)> &emit, bool hold)
{
    expireFusionTail(cycle);
    stoppedThisCycle = hold;
    auto edge = idq->beginEdge(outputWidth);
    unsigned sent_records = 0, admitted = 0;
    bool receiverRefused = rename_blocked;
    const bool accepting = receiver.receiverValid && !rename_blocked &&
        receiver.receiverCapacity;
    if (!accepting) emptyDeliveryStreak = 0;
    auto output = [&] {
        while (!receiverRefused && !stoppedThisCycle &&
               sent_records < MaxWidth && idq->headReady(cycle) &&
               edge.maySend(idq->headSlots())) {
            const auto packet = idq->peekDelivery();
            if (!owner->receiveDelivery(packet)) {
                if ((cycle & 4095) == 0)
                    DPRINTF(FrontendDelivery,
                            "RECEIVER_REFUSED seq=%llu item=%llu idq_free=%u rename_blocked=%u\n",
                            idq->headRecord()->sequence,
                            packet.itemId, idq->freeEntries(),
                            rename_blocked);
                receiverRefused = true;
                break;
            }
            if (accepting && !edge.sent() && idq->headSlots() &&
                emptyDeliveryStreak) {
                idq->headRecord()->emptyDeliveryGap = emptyDeliveryStreak;
                emptyDeliveryStreak = 0;
            }
            auto delivery = idq->send(cycle, packet, edge);
            if (packet.itemId)
                idq->acceptedItem(packet.itemId, edge);
            if (delivery.record) {
                ++sent_records;
                ++stats.outputs;
            }
            if (!emit(std::move(delivery))) stoppedThisCycle = true;
        }
    };
    output();
    // When the Rename assembly buffer refuses its oldest item and every
    // physical credit is occupied, no younger source record can make
    // progress. Stop Fetch as well so zero-slot helper metadata cannot grow
    // without bound behind the blocked positive item.
    if (receiverRefused && !idq->freeEntries())
        stoppedThisCycle = true;
    if (!stoppedThisCycle) {
        // Sources prepare independently. Only the globally oldest source can
        // hand off this cycle, and it cannot pass another source's head.
        MiteService *oldest = oldestSource();
        InstSeqNum before = sourceOffer->before;
        if (fusionTail)
            before = std::min(before, fusionTail->deliveryGroup ?
                fusionTail->deliveryGroup->leader : fusionTail->sequence);
        if (haveSource && selected == FrontendSource::Dsb && oldest == mite &&
            mite->preparingHead(cycle)) {
            ++stats.switchWaitCycles;
            if (rename_blocked) ++stats.switchWaitRenameBlocked;
            if (!idq->freeEntries()) ++stats.switchWaitIdqFull;
        }
        const bool ms_active = !msIntervals.empty();
        bool positive_delivery = false;
        auto observe = [this, &positive_delivery](const FrontendDeliveryInfo &record,
                                                  unsigned units, bool complete,
                                                  uint64_t at) {
            if (units) {
                if (havePositiveDeliverySource &&
                    positiveDeliverySource == FrontendSource::Dsb &&
                    record.source == FrontendSource::Mite)
                    ++stats.dsbToMiteDeliveries;
                positiveDeliverySource = record.source;
                havePositiveDeliverySource = true;
            }
            positive_delivery |= units != 0;
            if (haveSource && selected != record.source)
                ++stats.sourceTransitions;
            selected = record.source;
            haveSource = true;
            if (deliveryObserver) deliveryObserver(record, units, at);
            if (complete && record.source == FrontendSource::Microcode) {
                const auto it = std::find_if(msIntervals.begin(), msIntervals.end(),
                    [&record](const MsInterval &interval) {
                        return interval.last && interval.last == record.sequence;
                    });
                if (it != msIntervals.end()) msIntervals.erase(it);
            }
        };
        if (oldest) {
            auto &wait = sourceOffer->wait;
            const bool pending = oldest->preparingHead(cycle) ||
                oldest->headSequence() >= before;
            const bool no_credit = !pending && !idq->freeEntries() &&
                oldest->needsCredit();
            if (pending || no_credit) {
                if (wait.contending()) wait.invalidated();
            } else if (wait.waiting()) {
                wait.mustIssue();
            }
            if (wait.contending()) {
                const unsigned free = idq->freeEntries();
                const auto records = oldest->deliver(
                    *idq, cycle, before, !receiverRefused, observe);
                admitted = free - idq->freeEntries();
                if (records || admitted) {
                    wait.granted();
                    sourceOffer.reset();
                }
                if (oldest->metadataDeliveryBlocked() ||
                    (receiverRefused && !idq->freeEntries()))
                    stoppedThisCycle = true;
            } else {
                ++stats.sourceWaitCycles;
                oldest->waitForHead(no_credit);
            }
        }
        if (ms_active && positive_delivery && owner)
            owner->recordMsActiveDelivery();
        const InstSeqNum delivered = std::max({mite->lastDelivered(),
            dsb->lastDelivered(), ms->lastDelivered()});
        while (!pendingFills.empty()) {
            auto &fill = pendingFills.front();
            const InstSeqNum through = fill.group ?
                std::max(fill.last, fill.group->end) : fill.last;
            if (through > delivered ||
                (fusionTail && (fusionTail->sequence == fill.last ||
                    (fill.group && fusionTail->allocationGroup == fill.group))))
                break;
            const bool dedicated = owner && fill.value.macroop &&
                sequenced(orderingForm(*owner, *fill.value.macroop));
            dsb->fill(std::move(fill.value), fill.epoch, cycle, dedicated);
            pendingFills.pop_front();
        }
        edge.refilled(admitted);
        output();
    }
    const unsigned sent = edge.sent();
    if (accepting && !sent && emptyDeliveryStreak < 512)
        ++emptyDeliveryStreak;
    if (!receiver.receiverValid) {
        ++stats.receiverUnknownCycles;
    } else if (rename_blocked || !receiver.receiverCapacity) {
        ++stats.backendBlockedCycles;
        const unsigned reasons = receiver.receiverBlocks |
            (rename_blocked ? unsigned(RenameSignal) : 0U);
        for (unsigned i = 0; i < 7; ++i)
            if (reasons & (1U << i)) ++stats.backendBlocks[i];
    } else {
        ++stats.backendAcceptingCycles;
        const unsigned capacity = std::min(receiver.receiverCapacity, outputWidth);
        const unsigned missing = capacity - std::min(sent, capacity);
        if (missing) {
            // An unfinished decode or the oldest unready source can expose
            // this miss. Ready queued records hiding the delay do not.
            if (decodingMiss && !idq->hasQueuedRecords() && !fusionTail &&
                mite->idle() && dsb->idle() && ms->idle())
                *decodingMiss = true;
            MiteService *head = oldestSource();
            const bool exposed_head = head && !idq->headReady(cycle) &&
                (!fusionTail || fusionTail->sequence > head->headSequence());
            if (exposed_head && head->preparingHead(cycle) &&
                head->headInfo().dsbMissExposed)
                *head->headInfo().dsbMissExposed = true;
        }
        stats.notDeliveredSlots += missing;
        if (capacity == outputWidth)
            stats.fullReceiverNotDeliveredSlots += missing;
        stats.notDeliveredOps += capacity - std::min(sent_records, capacity);
        if (!sent) {
            ++stats.zeroDeliveryCycles;
        }
        if (sent == outputWidth) ++stats.fullDeliveryCycles;
        if (capacity < outputWidth) ++stats.partialReceiverCycles;
        const unsigned sq_bin = std::min(receiver.freeSQEntries, outputWidth);
        ++stats.sqHeadroomAcceptingCycles[sq_bin];
        stats.sqHeadroomMissingSlots[sq_bin] += missing;
    }
    idq->finishEdge(edge);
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
            records.front()->sequence, cycle)), "Invalid zero-credit fusion follower");
    fatal_if(!fusion_only && !canAccept(source),
             "Frontend submitted while accepting is blocked");
    fuseAcrossBatches(records, cycle);
    if (source == FrontendSource::Microcode) {
        for (const auto &record : records) {
            if (!msInputOpen) {
                msIntervals.push_back({record->sequence, 0});
                msInputOpen = true;
            }
            if (record->instruction->isLastMicroop() ||
                record->pc->instAddr() != record->predictedPC->instAddr()) {
                msIntervals.back().last = record->sequence;
                msInputOpen = false;
            }
        }
    }
    for (auto &record : records) {
        describeDemand(*record);
    }
    for (auto &fill : fills)
        pendingFills.push_back({fill.first, fill.last, dsb->epoch(),
            fill.lastRecord->allocationGroup, std::move(fill.value)});
    auto *service = sourceService(source);
    if (service->idle()) discardSourceOffer();
    service->submit(std::move(records), instructions, cycle);
    if (owner) owner->refreshPipelineWake();
}

void FrontendCoordinator::accepted(InstSeqNum sequence)
{
    idq->accepted(sequence);
    checkDrain();
}
void FrontendCoordinator::cancelAfter(InstSeqNum through)
{
    discardSourceOffer();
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
    std::set<AllocationGroupPtr> groups;
    idq->collectTruncatedGroups(through, groups);
    for (auto *service : {mite, static_cast<MiteService *>(dsb),
                          static_cast<MiteService *>(ms)})
        service->collectTruncatedGroups(through, groups);
    pendingFills.erase(std::remove_if(pendingFills.begin(), pendingFills.end(),
        [through](const PendingFill &fill) {
            return fill.first > through || fill.last > through ||
                (fill.group && fill.group->end > through);
        }), pendingFills.end());
    mite->cancelAfter(through);
    dsb->cancelAfter(through);
    ms->cancelAfter(through);
    idq->cancelAfter(through);
    for (auto *service : {mite, static_cast<MiteService *>(dsb),
                          static_cast<MiteService *>(ms)})
        service->refreshGroups(groups);
    idq->refreshGroups(groups);
    if (owner) owner->refreshPipelineWake();
    checkDrain();
}
void FrontendCoordinator::reset()
{
    emptyDeliveryStreak = 0;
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
        addressSpace = space;
        decoderContext = decoder;
        invalidateTranslations();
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
        std::optional<fastsim::fst::TranslationFragment> facts)
{
    va &= ~Addr(lineSize - 1);
    pa &= ~Addr(lineSize - 1);
    fetchedPages.set(pageIndex(pa));
    leases.erase(std::remove_if(leases.begin(), leases.end(),
        [&](const CodeLease &lease) { return lease.virtualBlock == va; }), leases.end());
    leases.push_back({va, pa, std::move(facts)});
    // Predicted translations must not evict the current decode's lease
    // before its resident bytes can be turned into a DSB template.
    while (leases.size() > instructionBytes->residentCapacity())
        leases.pop_front();
    ++stats.translationValidations;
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
        std::vector<Addr> &out) const
{
    out.clear();
    for (Addr block = address & ~Addr(lineSize - 1);
         block <= ((address + std::max(bytes, 1u) - 1) & ~Addr(lineSize - 1));
         block += lineSize) {
        auto found = std::find_if(leases.begin(), leases.end(),
            [&](const CodeLease &lease) { return lease.virtualBlock == block; });
        if (found == leases.end()) return false;
        out.push_back(found->physicalBlock);
    }
    return true;
}

bool
FrontendCoordinator::physicalBlocks(Addr address, unsigned bytes,
        std::array<Addr, 2> &out, unsigned &count) const
{
    count = 0;
    for (Addr block = address & ~Addr(lineSize - 1);
         block <= ((address + std::max(bytes, 1u) - 1) & ~Addr(lineSize - 1));
         block += lineSize) {
        auto found = std::find_if(leases.begin(), leases.end(),
            [&](const CodeLease &lease) { return lease.virtualBlock == block; });
        if (found == leases.end()) { count = 0; return false; }
        panic_if(count == out.size(), "Instruction spans too many physical code blocks");
        out[count++] = found->physicalBlock;
    }
    return true;
}

DsbLookupResult
FrontendCoordinator::lookup(Addr address, uint64_t cycle)
{
    return dsb->lookup(identity(address), cycle,
        [this](Addr at, unsigned bytes, std::vector<Addr> &blocks, Addr &missing) {
            for (Addr block = at & ~Addr(lineSize - 1);
                 block <= ((at + std::max(bytes, 1u) - 1) & ~Addr(lineSize - 1));
                 block += lineSize) {
                auto found = std::find_if(leases.begin(), leases.end(),
                    [block](const CodeLease &lease) { return lease.virtualBlock == block; });
                if (found == leases.end()) { missing = block; return false; }
                blocks.push_back(found->physicalBlock);
            }
            return true;
        });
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
            const auto &blocks = fill.value.physicalBlocks;
            return std::find(blocks.begin(), blocks.end(), block) != blocks.end();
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
        for (auto &member : entry->members)
            matched |= member->markCodeWrite(tid, after, block);
    }
    return matched;
}

FrontendRecord *
InstructionDeliveryQueue::findRecord(InstSeqNum sequence)
{
    for (auto &entry : records) {
        for (auto &member : entry->members)
            if (member->sequence == sequence) return member.get();
    }
    return nullptr;
}

bool
MiteService::markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
{
    bool matched = false;
    for (auto &entry : pending)
        matched |= entry.record->markCodeWrite(tid, after, block);
    return matched;
}

FrontendRecord *
MiteService::findRecord(InstSeqNum sequence)
{
    for (auto &entry : pending)
        if (entry.record->sequence == sequence) return entry.record.get();
    return nullptr;
}

FrontendCoordinator::LateRetarget
FrontendCoordinator::retargetRecord(InstSeqNum sequence,
        const PCStateBase &target, uint64_t version, InstSeqNum &boundary,
        std::unique_ptr<PCStateBase> &restart)
{
    const auto find = [this](InstSeqNum seq) -> FrontendRecord * {
        auto *record = idq->findRecord(seq);
        if (record) return record;
        for (auto *service : {mite, static_cast<MiteService *>(dsb),
                              static_cast<MiteService *>(ms)}) {
            record = service->findRecord(seq);
            if (record) return record;
        }
        return nullptr;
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
            const auto &blocks = fill.value.physicalBlocks;
            return (fill.last > after || (fill.group && fill.group->end > after)) &&
                std::find(blocks.begin(), blocks.end(), block) != blocks.end();
        }), pendingFills.end());
    bool matched = idq->markCodeWrite(tid, after, block);
    matched |= mite->markCodeWrite(tid, after, block);
    matched |= dsb->markCodeWrite(tid, after, block);
    matched |= ms->markCodeWrite(tid, after, block);
    return matched;
}
void FrontendCoordinator::invalidateTranslations()
{
    ++translationEpochValue;
    fusionTail = nullptr;
    leases.clear();
    instructionBytes->invalidate();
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
FrontendCoordinator::fusionEligibleProducer(const StaticInst &inst)
{
    if (inst.intExecutionFamily() == IntExecutionFamily::ALU) return true;
    const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(&inst);
    return x86 && x86->isByteTestRegisterFusionCandidate();
}

bool
FrontendCoordinator::fusionEligibleBranchAddress(Addr branch_pc)
{
    // For adjacent instructions, the producer's last byte must share a
    // 64-byte block with the branch's first byte.
    return branch_pc % 64 != 0;
}

void
FrontendCoordinator::expireFusionTail(uint64_t cycle)
{
    if (fusionTail && cycle >= fusionTailExpiry) {
        fusionTail = nullptr;
    }
}

void
FrontendCoordinator::fuseAcrossBatches(std::vector<FrontendRecordPtr> &records,
                                      uint64_t cycle)
{
    if (records.empty()) return;
    expireFusionTail(cycle);
    auto &next = *records.front();
    if (fusionTail && fusionTail->source == next.source &&
        fusionTail->source != FrontendSource::Microcode &&
        fusionTail->thread == next.thread &&
        !fusionTail->prediction.taken &&
        next.sequence == fusionTail->sequence + owner->instSeqStride() &&
        fusionTail->pc->instAddr() + fusionTail->instruction->size() == next.pc->instAddr() &&
        fusionTail->predictedPC->instAddr() == next.pc->instAddr() &&
        fusionEligibleBranchAddress(next.pc->instAddr()) &&
        (!next.instruction->isMicroop() || next.instruction->isLastMicroop()) &&
        fusionTail->instruction->canMacroFuseWith(*next.instruction)) {
        auto group = fusionTail->allocationGroup;
        if (!group) {
            group = std::make_shared<AllocationGroup>(fusionTail->sequence,
                next.sequence, fusionTail->sequence, next.sequence,
                owner->instSeqStride());
        }
        group->branchProducer = fusionTail->sequence;
        group->branch = group->end = next.sequence;
        fusionTail->allocationGroup = next.allocationGroup = group;
        auto delivery = fusionTail->deliveryGroup;
        if (!delivery)
            delivery = std::make_shared<DeliveryGroup>(fusionTail->sequence,
                next.sequence, owner->instSeqStride());
        else
            delivery->end = next.sequence;
        fusionTail->deliveryGroup = next.deliveryGroup = delivery;
        for (auto &fill : pendingFills)
            if (fill.last == fusionTail->sequence) fill.group = group;
        sourceService(fusionTail->source)->refreshTailGroup(group);
    }
    fusionTail = nullptr;
    auto &last = *records.back();
    // Keep one flag-producing instruction as decode lookahead. This avoids
    // making a software preparation-batch boundary a hardware fusion limit.
    if (last.source != FrontendSource::Microcode && !last.prediction.taken &&
        !last.instruction->isControl() &&
        last.instruction->numDestRegs(CCRegClass) &&
        fusionEligibleProducer(*last.instruction) &&
        (!last.instruction->isMicroop() || last.instruction->isLastMicroop()) &&
        (!last.allocationGroup || !last.allocationGroup->branch)) {
        fusionTail = &last;
        // Allow submissions through the last following edge. Advance is
        // ordered before submission at each edge.
        fusionTailExpiry = cycle + 2;
    }
}

}
