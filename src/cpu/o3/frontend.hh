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
#include <span>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "base/statistics.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/frontend_credit.hh"
#include "cpu/o3/frontend_record.hh"
#include "mem/functional/fst_instruction_fetch.hh"
#include "mem/inst_fetch_misses.hh"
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
        std::shared_ptr<InstFetchMisses> misses;
    };
    std::vector<Block> blocks;
    unsigned nextBlock = 0;
    const Block *find(Addr address) const;
    DecodeBlockService byteService;
    struct Stats : statistics::Group
    {
        statistics::Scalar returnedBytes, serviceBlocks, invalidations;
        statistics::Scalar translationWaitCycles, responseWaitCycles, retryWaitCycles;
        Stats(statistics::Group *parent);
    } stats;
  public:
    const unsigned requestDepth;
    const unsigned sequentialDepth;
    const unsigned tagLookupOverlap;
    InstructionByteSpan availableSpan(Addr pc, unsigned buffered,
                                      unsigned limit) const
    {
        return instructionByteSpan(pc, buffered, limit, budget);
    }
    unsigned blockSize() const { return blocks.front().data.size(); }
    unsigned residentCapacity() const { return blocks.size(); }
    uint64_t nextReady(uint64_t cycle) const;
    InstructionBytes(const InstructionBytesParams &p);
    struct Wait
    {
        bool translation, response, retry;
    };
    void waiting(Wait sample, uint64_t cycles = 1);
    void complete(Addr virtual_address, Addr physical_address,
                  const uint8_t *bytes, unsigned count,
                  uint64_t cycle, bool can_reuse,
                  std::optional<fastsim::fst::TranslationFragment> facts = std::nullopt,
                  std::shared_ptr<InstFetchMisses> misses = {});
    uint8_t takeMisses(Addr address, Addr physical) const;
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
        const bool withinLine =
            service - first->virtualBase + budget < first->data.size();
        const auto result = byteService.take(
            service, cycle, first->readyCycle, withinLine);
        if (result == DecodeBlockService::Busy)
            return ChunkResult::NotReady;
        if (result == DecodeBlockService::Read)
            ++stats.serviceBlocks;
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
        std::vector<FrontendRecordPtr> members;
        unsigned first = 0;
        uint64_t ready;
        uint64_t firstItemId = 0;
        unsigned expectedUnits;
        unsigned arrivedUnits = 0;
        unsigned sentUnits = 0;
        uint64_t firstSentCycle = 0;
        bool crossedCycle = false;

        auto remaining() const
        { return std::span<const FrontendRecordPtr>(members).subspan(first); }
        FrontendRecord &head() const { return *members[first]; }
        bool fullyAdmitted() const { return arrivedUnits == expectedUnits; }
    };
  private:
    // Appending another group leaves references to older groups stable.
    std::deque<Delivery> records;
    // One place per functional member until Rename accepts it. The first
    // sentMembers have left the IDQ. The suffix is space promised to the
    // current delivery and its allocation followers, including future ones.
    struct Reservation
    {
        InstSeqNum sequence;
        AllocationGroupPtr allocationGroup;
    };
    std::deque<Reservation> reservations;
    unsigned sentMembers = 0;
    uint64_t nextItemId = 1;
    struct Stats : statistics::Group
    {
        statistics::Scalar sentOps, acceptedOps, cancelledOps;
        statistics::Value outstandingOps;
        statistics::Scalar bypassedOps;
        statistics::Scalar sentUnits;
        statistics::Scalar recycledUnits, fullRefillCycles;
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
    unsigned handoffCapacity() const;
    unsigned freeEntries() const { return credits.free(); }
    bool empty() const
    { return records.empty() && reservations.empty() && !occupied(); }
    Delivery &beginDelivery(std::vector<FrontendRecordPtr> members,
                            unsigned units, uint64_t ready);
    void enqueueUnit(Delivery &delivery);
    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block);
    FrontendRecord *findRecord(InstSeqNum sequence);
    void collectTruncatedGroups(InstSeqNum through,
        std::set<AllocationGroupPtr> &groups) const;
    void refreshGroups(const std::set<AllocationGroupPtr> &groups);
    bool headReady(uint64_t cycle) const;
    const FrontendRecord *previewSingle(unsigned index, uint64_t cycle) const;
    uint64_t nextReady(uint64_t cycle) const
    { return !records.empty() && records.front().ready > cycle ?
        records.front().ready : ~uint64_t(0); }
    unsigned headSlots() const
    { return records.front().sentUnits < records.front().arrivedUnits; }
    FrontendRecord *headRecord() const { return &records.front().head(); }
    bool reserveHead(unsigned stride);
    Sent send(uint64_t cycle, IdqCredits::Edge &edge);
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
        // Borrow the IDQ tail only until its last credit arrives. Sending
        // cannot remove the first record before that. On a squash the
        // coordinator cancels the source before truncating the IDQ.
        InstructionDeliveryQueue::Delivery *delivery;
        unsigned resident = 0;
        unsigned unadmitted = 0;
        bool takenDsb = false;
    };
    std::optional<ActiveDelivery> active;
    unsigned pendingSlots = 0, unadmittedSlots = 0;
    InstSeqNum deliveredThrough = 0;
    bool metadataBlocked = false;
    uint64_t dsbTakenCycle = ~uint64_t(0);
    uint64_t dsbRegionCycle = ~uint64_t(0);
    Addr dsbRegion = 0;
  protected:
    struct Stats : statistics::Group
    {
        statistics::Scalar acceptedInstructions, deliveredOps, deliveredSlots;
        statistics::Scalar activeCycles, cyclesGe6, backpressureCycles;
        statistics::Scalar cancelledOps;
        statistics::Distribution delivery;
        statistics::Vector sourceOps;
        Stats(statistics::Group *parent, unsigned budget, unsigned batch_limit);
    } stats;
    void checkDrain();
    void refill();
    bool hasUnadmitted() const;
  public:
    MiteService(const MiteServiceParams &p);
    const Cycles lcpCycles;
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
    const FrontendRecord &headInfo() const
    { return active ? active->delivery->head() : *pending.front().record; }
    unsigned maxOpsPerCycle() const { return outputBudget; }
    InstSeqNum headSequence() const
    {
        return idle() ? ~InstSeqNum(0) : headInfo().sequence;
    }
    bool needsCredit() const
    {
        return active ? !active->delivery->fullyAdmitted() :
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
    unsigned deliver(InstructionDeliveryQueue &idq, uint64_t cycle,
                     InstSeqNum before, bool accept_metadata,
                     FrontendCoordinator &frontend);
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
    StaticInstPtr root;
    // A 15-byte instruction can use at most two translated lines.
    std::array<Addr, 2> physical;
    uint64_t available = 0;
    unsigned bytes;
    uint8_t blockCount;
    // Only the decoded prefix participates in the control-position check.
    enum class Body : uint8_t { Empty, Linear, FinalControl, Invalid };
    Body body = Body::Empty;
    // A fill-time path boundary; not a claim about undisclosed hardware tags.
    bool endsEntry = false;
    // Static bytes carried into the PC on a hit. Translation and
    // branch prediction still belong to the current dynamic fetch.
    std::array<uint8_t, 15> encoding{};

    std::span<const Addr> blocks() const
    { return {physical.data(), blockCount}; }
    bool covers(Addr block) const
    {
        for (Addr line : blocks())
            if (line == block)
                return true;
        return false;
    }
    void observe(const StaticInst &op)
    {
        if (body == Body::Invalid || body == Body::FinalControl ||
            (op.isControl() && op.isMicroop() && !op.isLastMicroop()))
            body = Body::Invalid;
        else
            body = op.isControl() ? Body::FinalControl : Body::Linear;
    }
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
    enum class State { Miss, Bypass, NeedsValidation, Hit } state;
    const FrontendTemplate *value = nullptr;
    Addr missingBlock = 0;
};

class DsbTemplates : public MiteService
{
    const unsigned numSets, associativity, opsPerEntry, maxRegionEntries;
    const unsigned continuousFillUnits;
    DsbFillBudget fillBudget;
    const unsigned itlbRefillRuns;
    unsigned recoveryRuns = 0;
    uint64_t codeEpoch = 0;
    enum class Packing { Open, Closed, Oversize };
    struct CacheEntry {
        std::vector<FrontendTemplate> members;
        unsigned units = 0;
        Packing packing = Packing::Open;
        bool deferred = false;
        bool sameRegion(const FrontendCodeIdentity &other) const
        {
            const auto &id = members.front().identity;
            return id.addressSpace == other.addressSpace &&
                   id.decoderContext == other.decoderContext &&
                   (id.address >> 6) == (other.address >> 6);
        }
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
        statistics::Scalar deferredLines, resumedEntries;
        CacheStats(statistics::Group *parent);
    } cacheStats;
    void erase(Entry entry);
    unsigned setIndex(Addr address) const;
  public:
    DsbTemplates(const DsbTemplatesParams &p);
    uint64_t epoch() const { return codeEpoch; }
    DsbLookupResult lookup(const FrontendCodeIdentity &identity, uint64_t cycle,
                           const FrontendCoordinator &frontend);
    // The stalled head repeats its validated lookup. Its entry is
    // already first in its set and the decoder cannot move past it.
    void accountHeldHit(uint64_t cycles)
    {
        cacheStats.lookups += cycles;
        cacheStats.hits += cycles;
    }
    const FrontendTemplate *candidate(const FrontendCodeIdentity &identity,
        uint64_t cycle) const;
    bool fill(FrontendTemplate value, uint64_t accepted_epoch, uint64_t cycle,
              bool dedicated, bool fused_branch, bool backpressure);
    void invalidate(Addr physical_block);
    void invalidateAll();
    void replaceTranslation();
};

/** One clock owner; source components own their accepting and serving state. */
class FrontendCoordinator : public SimObject
{
    CPU *owner = nullptr;
    struct CodeLease { Addr virtualBlock, physicalBlock;
        std::optional<fastsim::fst::TranslationFragment> translation;
        std::shared_ptr<InstFetchMisses> misses; };
    std::deque<CodeLease> leases;

    // Physical lines observed by Fetch can outlive a lease or a redirect.
    // Never delete a page on eviction. Aliases only cause an extra exact
    // search, including for a pending fill without a visible instruction.
    std::bitset<65536> fetchedPages;
    size_t pageIndex(Addr pa) const
    { return (pa >> 12) % fetchedPages.size(); }
    uint64_t addressSpace = ~uint64_t(0), decoderContext = ~uint64_t(0);
    unsigned lineSize = 0, outputWidth = 0;
    const Cycles miteRedirectCycles, dsbToMiteCycles;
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
    // Two send passes share a single opening budget and receiver decision.
    struct SendBatch
    {
        IdqCredits::Edge edge;
        bool refused;
        const bool accepting;
        unsigned records = 0;
    };
    void sendReady(uint64_t cycle, Fetch &fetch, SendBatch &batch);
    unsigned admitSource(uint64_t cycle, bool rename_blocked, bool refused);
    void installTemplates(uint64_t cycle);
    // Consecutive receiver-accepting cycles with no delivered IDQ units.
    // Capped at the largest exposed latency threshold.
    unsigned emptyDeliveryStreak = 0;
    unsigned bubbleStreak = 0;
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
    // Borrowed only while the source owns the record. A blocked source
    // can still accept a matching branch after the minimum wait.
    FrontendRecord *fusionTail = nullptr;
    uint64_t fusionHoldUntil = MaxTick;
    std::shared_ptr<bool> decodingMiss;
    struct MsInterval
    {
        InstSeqNum first, last;
        ThreadID thread;
        unsigned setup = 0;
        uint64_t firstPayload = 0;
    };
    std::vector<MsInterval> msIntervals;
    uint64_t nextSourceCycle = 0;
    InstSeqNum farReturnFence = 0;
    bool msBusy() const;
    bool msInputOpen = false;
    // Physical code invalidations revoke matching requests separately.
    uint64_t translationEpochValue = 0;
    void fuseAcrossBatches(std::vector<FrontendRecordPtr> &records,
                           uint64_t cycle);
    struct Stats : statistics::Group
    {
        statistics::Scalar sourceSelections, sourceWaitCycles;
        statistics::Scalar sourceTransitions, dsbToMiteDeliveries;
        statistics::Scalar switchWaitRenameBlocked;
        statistics::Scalar switchWaitIdqFull;
        statistics::Scalar redirects, translationValidations;
        statistics::Scalar translationReplacements;
        statistics::Scalar allocationSlots;
        statistics::Scalar backendAcceptingCycles, backendBlockedCycles;
        statistics::Scalar receiverUnknownCycles;
        statistics::Scalar partialReceiverCycles;
        statistics::Vector allocationWidths, backendBlocks;
        Stats(statistics::Group *parent);
    } stats;
    unsigned observeDeficit(unsigned capacity, unsigned sent, uint64_t cycles);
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
    bool backpressured(uint64_t now) const
    {
        return stoppedThisCycle && !idq->freeEntries() &&
               (!fusionTail || now >= fusionHoldUntil);
    }
    void accountWait(uint64_t cycles, const TimeStruct::RenameComm &receiver,
                     bool rename_blocked);
    bool canAccept(FrontendSource source) const;
    bool canAcceptFusionFollower(FrontendSource source,
        const StaticInstPtr &root, const PCStateBase &at, ThreadID tid,
        InstSeqNum next) const;
    MiteService *sourceService(FrontendSource source) const;
    void observeDelivery(const FrontendRecord &record, unsigned units,
                         bool complete, uint64_t cycle);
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
    bool awaitingFarReturn() const { return farReturnFence != 0; }
    void returned(InstSeqNum sequence)
    {
        if (sequence == farReturnFence)
            farReturnFence = 0;
    }
    void cancelAfter(InstSeqNum through);
    void reset();
    void finishLookahead() { fusionTail = nullptr; }
    void finishLookaheadThrough(InstSeqNum last)
    {
        if (fusionTail && fusionTail->sequence <= last)
            finishLookahead();
    }
    bool context(uint64_t address_space, uint64_t decoder_context);
    void redirect(InstSeqNum through, bool recovery = false);
    FrontendCodeIdentity identity(Addr address) const;
    bool mayContainCode(Addr pa) const
    { return fetchedPages[pageIndex(pa)]; }
    void translated(Addr virtual_address, Addr physical_address,
        std::optional<fastsim::fst::TranslationFragment> facts = std::nullopt,
        std::shared_ptr<InstFetchMisses> misses = {});
    uint8_t takeFetchMisses(const FrontendRecord &record) const;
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
