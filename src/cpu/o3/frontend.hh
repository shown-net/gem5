// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_FRONTEND_HH__
#define __CPU_O3_FRONTEND_HH__

#include <array>
#include <bitset>
#include <deque>
#include <cstring>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "base/statistics.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/frontend_credit.hh"
#include "cpu/o3/frontend_record.hh"
#include "mem/functional/fst_instruction_fetch.hh"
#include "params/DsbTemplates.hh"
#include "params/FrontendCoordinator.hh"
#include "params/InstructionBytes.hh"
#include "params/InstructionDeliveryQueue.hh"
#include "params/MiteService.hh"
#include "params/MicrocodeService.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

namespace gem5::o3
{
class CPU;
class Fetch;
class FrontendCoordinator;
class InstructionBytes : public SimObject
{
    const unsigned budget;
    struct Block
    {
        std::vector<uint8_t> data;
        bool valid = false, reusable = false;
        Addr virtualBase = 0, physicalBase = 0;
        uint64_t readyCycle = 0;
        std::optional<fastsim::fst::TranslationFragment> translation;
    };
    std::vector<Block> blocks;
    unsigned nextBlock = 0;
    const Block *find(Addr address) const;
    uint64_t serviceCycle = ~uint64_t(0);
    Addr serviceBlock = 0;
    struct Stats : statistics::Group
    {
        statistics::Scalar returnedBytes, serviceBlocks, invalidations;
        statistics::Scalar translationWaitCycles, responseWaitCycles, retryWaitCycles;
        Stats(statistics::Group *parent);
    } stats;
  public:
    const unsigned requestDepth;
    InstructionByteSpan availableSpan(Addr pc, unsigned buffered,
                                      unsigned limit) const
    {
        return instructionByteSpan(pc, buffered, limit, budget);
    }
    unsigned blockSize() const { return blocks.front().data.size(); }
    unsigned residentCapacity() const { return blocks.size(); }
    uint64_t nextReady(uint64_t cycle) const;
    InstructionBytes(const InstructionBytesParams &p);
    void waiting(bool translation, bool response, bool retry);
    void complete(Addr virtual_address, Addr physical_address,
                  const uint8_t *bytes, unsigned count,
                  uint64_t cycle, bool can_reuse,
                  std::optional<fastsim::fst::TranslationFragment> facts = std::nullopt);
    fastsim::fst::TranslationFragment instructionTranslation(Addr address, unsigned count) const;
    enum class ChunkResult { Missing, Invalidated, NotReady, Served };
    template<class PendingWrite>
    ChunkResult
    copyChunk(Addr address, unsigned count, uint64_t cycle,
            PendingWrite &&pendingWrite, void *output,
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
    bool contains(Addr address) const;
    bool matchesPhysicalBlock(Addr block, unsigned size) const;
    Addr physical(Addr address) const;
    void invalidate();
    void removePage(Addr page, unsigned shift);
};

class InstructionDeliveryQueue : public SimObject
{
    IdqCredits credits;
  public:
    // A source issues an ordered run of credits for one group of records.
    // The group's members can leave once all of its credits have been sent.
    struct Delivery
    {
        std::deque<FrontendRecordPtr> members;
        DeliveryGroupPtr group;
        uint64_t ready;
        uint64_t firstItemId = 0;
        unsigned expectedUnits;
        unsigned arrivedUnits = 0;
        unsigned sentUnits = 0;
        uint64_t firstSentCycle = 0;
        bool crossedCycle = false;
    };
    using DeliveryPtr = std::shared_ptr<Delivery>;
  private:
    std::deque<DeliveryPtr> records;
    struct InFlight
    {
        AllocationGroupPtr allocationGroup;
        DeliveryGroupPtr deliveryGroup;
    };
    std::map<InstSeqNum, InFlight> inFlight;
    uint64_t nextItemId = 1;
    struct Stats : statistics::Group
    {
        statistics::Scalar enqueuedOps, sentOps, acceptedOps, cancelledOps;
        statistics::Value outstandingOps;
        statistics::Scalar bypassedOps;
        statistics::Scalar sentUnits;
        statistics::Scalar recycledUnits, fullRefillCycles;
        statistics::Scalar deferredBypassCycles;
        statistics::Scalar multiCycleDeliveries, partialDeliveryCancels;
        statistics::Distribution occupancy;
        Stats(statistics::Group *parent, unsigned capacity);
    } stats;
    void checkDrain();
  public:
    struct Sent
    {
        FrontendRecordPtr record;
    };
    InstructionDeliveryQueue(const InstructionDeliveryQueueParams &p);
    IdqCredits::Edge beginEdge(unsigned width) { return {credits, width}; }
    unsigned occupied() const { return credits.occupied(); }
    bool hasQueuedRecords() const { return !records.empty(); }
    unsigned capacityValue() const { return credits.size(); }
    unsigned freeEntries() const { return credits.free(); }
    bool empty() const
    { return records.empty() && inFlight.empty() && !occupied(); }
    DeliveryPtr beginDelivery(std::vector<FrontendRecordPtr> members,
                              unsigned units, uint64_t ready);
    void enqueueUnit(const DeliveryPtr &delivery);
    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block);
    FrontendRecord *findRecord(InstSeqNum sequence);
    void collectTruncatedGroups(InstSeqNum through,
        std::set<AllocationGroupPtr> &groups) const;
    void refreshGroups(const std::set<AllocationGroupPtr> &groups);
    bool headReady(uint64_t cycle) const;
    uint64_t nextReady(uint64_t cycle) const
    { return !records.empty() && records.front()->ready > cycle ? records.front()->ready : ~uint64_t(0); }
    unsigned headSlots() const
    { return records.front()->sentUnits < records.front()->arrivedUnits; }
    FrontendRecord *headRecord() const
    { return records.front()->members.front().get(); }
    DecodeDelivery peekDelivery() const;
    Sent send(uint64_t cycle, const DecodeDelivery &packet,
              IdqCredits::Edge &edge);
    void accepted(InstSeqNum sequence);
    void acceptedItem(uint64_t item, IdqCredits::Edge &edge);
    void cancelAfter(InstSeqNum through);
    void reset();
    void finishEdge(const IdqCredits::Edge &edge);
    void accountWait(uint64_t cycles)
    { stats.occupancy.sample(occupied(), cycles); }
    DrainState drain() override;
};

/** Bounded source stream with per-record service time and grouped IDQ delivery. */
class MiteService : public SimObject
{
    const unsigned instructionBudget, outputBudget, batchLimit;
    const Cycles latency;
    struct ReadyRecord
    {
        FrontendRecordPtr record;
        uint64_t ready;
        unsigned resident = 0;
        unsigned unadmitted = 0;
    };
    std::deque<ReadyRecord> pending;
    struct ActiveDelivery
    {
        InstructionDeliveryQueue::DeliveryPtr delivery;
        std::vector<FrontendDeliveryInfo> members;
        unsigned resident = 0;
        unsigned unadmitted = 0;
        unsigned sent = 0;
        unsigned total = 0;
        bool takenDsb = false;
        Addr codeRegion = 0;
    };
    std::optional<ActiveDelivery> active;
    unsigned pendingSlots = 0, unadmittedSlots = 0;
    InstSeqNum deliveredThrough = 0;
    bool metadataBlocked = false;
    uint64_t dsbTakenCycle = ~uint64_t(0);
    uint64_t dsbRegionCycle = ~uint64_t(0);
    Addr dsbRegion = 0;
    bool collectSourceWidths = true;
    bool collectSourceSlotWidths = true;
  protected:
    struct Stats : statistics::Group
    {
        statistics::Scalar acceptedInstructions, deliveredOps, deliveredSlots;
        statistics::Scalar activeCycles, cyclesGe6, backpressureCycles;
        statistics::Scalar cancelledOps;
        statistics::Distribution delivery;
        statistics::Vector sourceOps, sourceCycles, sourceCyclesGe6;
        statistics::Vector2d sourceWidths;
        statistics::Vector sourceSlots, sourceSlotCycles, sourceSlotCyclesGe6;
        statistics::Vector2d sourceSlotWidths;
        Stats(statistics::Group *parent, unsigned budget, unsigned batch_limit);
    } stats;
    void checkDrain();
    void refill();
    bool hasUnadmitted() const;
  public:
    MiteService(const MiteServiceParams &p);
    const Cycles lcpCycles;
    void setWidthDiagnostics(bool operations, bool slots)
    {
        collectSourceWidths = operations;
        collectSourceSlotWidths = slots;
    }
    bool idle() const { return !active && pending.empty(); }
    bool metadataDeliveryBlocked() const { return metadataBlocked; }
    bool preparingHead(uint64_t cycle) const
    { return active ? active->delivery->ready > cycle :
             !pending.empty() && pending.front().ready > cycle; }
    uint64_t nextReady(uint64_t cycle) const
    { return dsbTakenCycle == cycle ? cycle + 1 : preparingHead(cycle) ?
        (active ? active->delivery->ready : pending.front().ready) :
        ~uint64_t(0); }
    unsigned freeBatchSlots() const { return batchLimit - pendingSlots; }
    InstSeqNum lastDelivered() const { return deliveredThrough; }
    unsigned maxInstructions() const { return instructionBudget; }
    unsigned extractionWidth() const { return outputBudget; }
    FrontendDeliveryInfo headInfo() const
    { return active ? active->members.front() :
        FrontendDeliveryInfo(*pending.front().record); }
    unsigned maxOpsPerCycle() const { return outputBudget; }
    InstSeqNum headSequence() const
    {
        if (active) return active->members.front().sequence;
        return pending.empty() ? ~InstSeqNum(0) :
            pending.front().record->sequence;
    }
    bool needsCredit() const
    {
        return active ? active->sent < active->total :
            pending.front().record->demand.frontendUnits != 0;
    }
    void waitForHead(bool no_credit);
    bool accepting() const { return freeBatchSlots() && !hasUnadmitted(); }
    bool pendingFusionTail(const FrontendRecord *record) const
    {
        return !active && !hasUnadmitted() && !pending.empty() &&
            pending.back().record.get() == record &&
            record->demand.frontendUnits == 1;
    }
    void collectTruncatedGroups(InstSeqNum through,
        std::set<AllocationGroupPtr> &groups) const;
    void refreshGroups(const std::set<AllocationGroupPtr> &groups);
    void refreshTailGroup(const AllocationGroupPtr &group);
    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block);
    FrontendRecord *findRecord(InstSeqNum sequence);
    void submit(std::vector<FrontendRecordPtr> records,
                unsigned instructions, uint64_t cycle, uint64_t earliest);
    template<class Observer>
    unsigned deliver(InstructionDeliveryQueue &idq, uint64_t cycle,
                     InstSeqNum before, bool accept_metadata,
                     Observer &&observe);
    void cancelAfter(InstSeqNum through);
    void reset();
    DrainState drain() override;
};

class MicrocodeService : public MiteService
{
  public:
    explicit MicrocodeService(const MicrocodeServiceParams &p) : MiteService(p) {}
};

struct FrontendCodeIdentity
{
    Addr address;
    uint64_t addressSpace;
    uint64_t decoderContext;
    bool operator==(const FrontendCodeIdentity &other) const
    {
        return std::tie(address, addressSpace, decoderContext) ==
            std::tie(other.address, other.addressSpace, other.decoderContext);
    }

    // A context switch clears this index. Hash a single PC and retain
    // the full address-space and decoder comparison on every hit.
    struct ByAddress
    {
        size_t operator()(const FrontendCodeIdentity &key) const noexcept
        {
            return std::hash<Addr>{}(key.address);
        }
    };
};

/** A reusable semantic expansion. It contains no dynamic prediction. */
struct FrontendTemplate
{
    FrontendCodeIdentity identity;
    StaticInstPtr macroop;
    std::vector<StaticInstPtr> operations;
    unsigned bytes;
    std::vector<Addr> physicalBlocks;
    uint64_t available;
    unsigned encodedSlots() const;
    // A fill-time path boundary; not a claim about undisclosed hardware tags.
    bool endsEntry = false;
    // Static bytes carried into the PC on a hit. Translation and
    // branch prediction still belong to the current dynamic fetch.
    std::array<uint8_t, 15> encoding{};
};

// Transient fill identity; the installed template remains purely static.
struct FrontendFillCandidate
{
    FrontendTemplate value;
    InstSeqNum first, last;
    FrontendRecord *lastRecord;
};

struct DsbLookupResult
{
    enum class State { Miss, NeedsValidation, Hit } state;
    const FrontendTemplate *value = nullptr;
    Addr missingBlock = 0;
};

class DsbTemplates : public MiteService
{
    const unsigned numSets, associativity, opsPerEntry, maxRegionOps;
    const unsigned itlbRefillRuns;
    unsigned recoveryRuns = 0;
    uint64_t codeEpoch = 0;
    enum class Packing { Open, Closed, Oversize };
    struct CacheEntry {
        std::vector<FrontendTemplate> members;
        unsigned units = 0;
        Packing packing = Packing::Open;
    };
    using Set = std::list<CacheEntry>;
    // Replacement and path packing depend only on the order within a set.
    std::vector<Set> sets;
    using Entry = Set::iterator;
    struct Location { Entry entry; size_t member; };
    std::unordered_map<FrontendCodeIdentity, Location,
                       FrontendCodeIdentity::ByAddress> index;
    std::map<Addr, std::set<CacheEntry *>> physicalIndex;
    struct CacheStats : statistics::Group
    {
        statistics::Scalar lookups, hits, fills, evictions;
        statistics::Scalar invalidatedTemplates, staleFills, oversizeTemplates;
        statistics::Scalar recoveringFills, mergedFills;
        CacheStats(statistics::Group *parent);
    } cacheStats;
    void erase(Entry entry);
    unsigned setIndex(Addr address) const;
  public:
    DsbTemplates(const DsbTemplatesParams &p);
    uint64_t epoch() const { return codeEpoch; }
    DsbLookupResult lookup(const FrontendCodeIdentity &identity, uint64_t cycle,
                           const FrontendCoordinator &frontend);
    const FrontendTemplate *candidate(const FrontendCodeIdentity &identity,
        uint64_t cycle) const;
    bool fill(FrontendTemplate value, uint64_t accepted_epoch, uint64_t cycle,
              bool dedicated);
    void invalidate(Addr physical_block);
    void invalidateAll();
    void replaceTranslation();
};

/** One clock owner; source components own their accepting and serving state. */
class FrontendCoordinator : public SimObject
{
    CPU *owner = nullptr;
    struct CodeLease { Addr virtualBlock, physicalBlock;
        std::optional<fastsim::fst::TranslationFragment> translation; };
    std::deque<CodeLease> leases;

    // Physical lines observed by Fetch can outlive a lease or a redirect.
    // Never delete a page on eviction. Aliases only cause an extra exact
    // search, including for a pending fill without a visible instruction.
    std::bitset<65536> fetchedPages;
    size_t pageIndex(Addr pa) const
    { return (pa >> 12) % fetchedPages.size(); }
    uint64_t addressSpace = ~uint64_t(0), decoderContext = ~uint64_t(0);
    unsigned lineSize = 0, outputWidth = 0;
    const Cycles miteRedirectCycles;
    uint64_t miteReady = 0;
    FrontendSource selected = FrontendSource::Mite;
    bool haveSource = false, stoppedThisCycle = false;
    // A source keeps its place across preparation, fusion and credit waits.
    // Only a changed head can change the relative order of the three queues.
    struct SourceOffer
    {
        MiteService *service = nullptr;
        InstSeqNum before = ~InstSeqNum(0);
    };
    std::optional<SourceOffer> sourceOffer;
    MiteService *oldestSource();
    void discardSourceOffer();
    // Consecutive receiver-accepting cycles with no delivered IDQ units.
    // Capped at the largest exposed latency threshold.
    unsigned emptyDeliveryStreak = 0;
    // Diagnostic source history excludes functional records with zero units.
    FrontendSource positiveDeliverySource = FrontendSource::Mite;
    bool havePositiveDeliverySource = false;
    uint64_t lastDsbDelivery = 0;
    struct PendingFill {
        InstSeqNum first, last;
        uint64_t epoch;
        AllocationGroupPtr group;
        FrontendTemplate value;
    };
    std::deque<PendingFill> pendingFills;
    FrontendRecord *fusionTail = nullptr;
    uint64_t fusionTailExpiry = MaxTick;
    std::shared_ptr<bool> decodingMiss;
    struct MsInterval { InstSeqNum first, last; };
    std::vector<MsInterval> msIntervals;
    bool msInputOpen = false;
    // Physical code invalidations revoke matching requests separately.
    uint64_t translationEpochValue = 0;
    void expireFusionTail(uint64_t cycle);
    void fuseAcrossBatches(std::vector<FrontendRecordPtr> &records,
                           uint64_t cycle);
    struct Stats : statistics::Group
    {
        statistics::Scalar sourceSelections, sourceWaitCycles;
        statistics::Scalar sourceTransitions, dsbToMiteDeliveries;
        statistics::Scalar switchWaitCycles, switchWaitRenameBlocked;
        statistics::Scalar switchWaitIdqFull;
        statistics::Scalar outputs, redirects, translationValidations;
        statistics::Scalar translationReplacements;
        statistics::Scalar allocationOps, allocationSlots, allocationCycles;
        statistics::Scalar notDeliveredSlots, fullReceiverNotDeliveredSlots;
        statistics::Scalar gatedMissingSlots, gatedZero, gatedOk;
        statistics::Scalar fullReceiverZero, fullReceiverOk;
        statistics::Scalar receiverSlots, sentSlots, sentAboveCredit;
        statistics::Scalar backendAcceptingCycles, backendBlockedCycles;
        statistics::Scalar notDeliveredOps, zeroDeliveryCycles;
        statistics::Scalar fullDeliveryCycles, receiverUnknownCycles;
        statistics::Scalar partialReceiverCycles;
        statistics::Vector allocationWidths, backendBlocks;
        statistics::Vector sqHeadroomAcceptingCycles, sqHeadroomMissingSlots;
        Stats(statistics::Group *parent);
    } stats;
    void countDeficit(unsigned capacity, unsigned sent, uint64_t cycles);
    void checkDrain();
  public:
    void attachCPU(CPU *cpu) { owner = cpu; }
    uint64_t nextReady(uint64_t cycle) const;
    InstructionBytes *const instructionBytes;
    MiteService *const mite;
    DsbTemplates *const dsb;
    MicrocodeService *const ms;
    InstructionDeliveryQueue *const idq;
    enum AllocationBlock : unsigned {
        RenameSignal = 1, Recovery = 2, Serialize = 4,
        FullROB = 8, FullIQ = 16, FullLSQ = 32, FullPRF = 64
    };
    FrontendCoordinator(const FrontendCoordinatorParams &p);
    static bool fusionEligibleBranchAddress(Addr branch_pc);
    void configure(unsigned threads, unsigned width, unsigned line_size);
    bool backpressured() const
    { return stoppedThisCycle && !idq->freeEntries() && !fusionTail; }
    void accountWait(uint64_t cycles, const TimeStruct::RenameComm &receiver);
    bool canAccept(FrontendSource source) const;
    bool canAcceptFusionFollower(FrontendSource source,
        const StaticInstPtr &root, const PCStateBase &at, ThreadID tid,
        InstSeqNum next, uint64_t cycle) const;
    MiteService *sourceService(FrontendSource source) const;
    void allocation(unsigned accepted, unsigned slots);
    void decodingDsbMiss(std::shared_ptr<bool> exposed)
    { decodingMiss = std::move(exposed); }
    void decodedDsbMiss(const std::shared_ptr<bool> &exposed)
    { if (decodingMiss == exposed) decodingMiss.reset(); }
    bool empty() const;
    bool readySupply(uint64_t cycle) const
    {
        if (idq->headReady(cycle)) return true;
        for (auto *service : {mite, static_cast<MiteService *>(dsb),
                              static_cast<MiteService *>(ms)})
            if (!service->idle() && !service->preparingHead(cycle)) return true;
        return false;
    }
    void advance(uint64_t cycle, bool rename_blocked,
        const TimeStruct::RenameComm &receiver,
        Fetch &fetch,
        bool hold = false);
    void submit(FrontendSource source, std::vector<FrontendRecordPtr> records,
        unsigned instructions, std::vector<FrontendFillCandidate> fills,
        uint64_t cycle, bool fusion_only = false);
    void accepted(InstSeqNum sequence);
    void cancelAfter(InstSeqNum through);
    void reset();
    void finishLookahead() { fusionTail = nullptr; }
    bool context(uint64_t address_space, uint64_t decoder_context);
    void redirect(InstSeqNum through, bool recovery = false);
    FrontendCodeIdentity identity(Addr address) const;
    bool mayContainCode(Addr pa) const
    { return fetchedPages[pageIndex(pa)]; }
    void translated(Addr virtual_address, Addr physical_address,
        std::optional<fastsim::fst::TranslationFragment> facts = std::nullopt);
    std::shared_ptr<const fastsim::fst::InstructionFetchFacts> instructionTranslation(Addr address, unsigned bytes) const;
    bool physicalBlocks(Addr address, unsigned bytes,
                        std::array<Addr, 2> &out, unsigned &count,
                        Addr *missing = nullptr) const;
    DsbLookupResult lookup(Addr address, uint64_t cycle);
    void invalidateCode(Addr physical_block);
    enum class LateRetarget { Missing, Applied, Replay, AwaitBackend };
    LateRetarget retargetRecord(InstSeqNum sequence, const PCStateBase &target,
        uint64_t version, InstSeqNum &boundary, std::unique_ptr<PCStateBase> &restart);
    std::vector<Addr> virtualCodeBlocks(Addr physical_block) const;
    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block);
    void invalidateTranslations(bool keep_decoded = false);
    void replaceTranslation(Addr page, unsigned shift);
    uint64_t translationEpoch() const { return translationEpochValue; }
    DrainState drain() override;
};
}
#endif
