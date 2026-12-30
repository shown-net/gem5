// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_L1_DATA_SERVICE_HH__
#define __MEM_RUBY_STRUCTURES_L1_DATA_SERVICE_HH__

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <deque>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/sml/phase.hh"
#include "base/types.hh"
#include "mem/l1_data_access.hh"
#include "mem/ruby/common/DataBlock.hh"
#include "mem/ruby/system/SequencerRequest.hh"
#include "mem/tso_ordered_store.hh"

namespace gem5::ruby
{

// A token bucket in private-controller cycles. Only an accepted response
// reserves bandwidth. A short burst consumes idle credit, while sustained
// traffic advances the next service time by one interval per line.
class OwnershipBandwidth
{
    uint64_t next = 0;
    uint64_t last = 0;
    uint64_t epoch = 0;

  public:
    Cycles
    reserve(uint64_t now, Cycles interval, unsigned burst, unsigned refill = 1,
            Cycles base = Cycles(0))
    {
        if (!interval)
            return Cycles(0);
        assert(refill && refill <= burst);
        const uint64_t allowance = uint64_t(interval) * (burst - 1);
        uint64_t queued = next > allowance ? next - allowance : 0;
        // Credits can return together. Charge one interval per line, then
        // align depletion to the next refill edge of this busy period.
        if (now >= next)
            epoch = now;
        if (refill > 1 && queued > epoch) {
            // Merging reduces work per line, but does not accelerate
            // the refill clock. Never return more than a full window.
            const uint64_t cadence = uint64_t(base ? base : interval) * refill;
            const uint64_t width = std::min(cadence, uint64_t(interval) * burst);
            queued += (width - (queued - epoch) % width) % width;
        }
        // Never move a later grant ahead of an older one if the type
        // changes between responses with different service intervals.
        last = std::max({last, now, queued});
        next = std::max(next, now) + uint64_t(interval);
        return Cycles(last - now);
    }
};

// A private L2 read needs a parity bank and a shared return beat.
// Overlap depends on concurrent reads in the other half of this bank.
// Accumulate fractions of a beat, reserving only whole controller edges.
// Probes never earn overlap or reserve a slot.
class PrivateReadSchedule
{
    uint64_t bankReady[2] = {};
    uint64_t overlap[2] = {};
    uint64_t lineReady = 0;
    uint64_t burstUsed = 0;

    uint64_t start(unsigned bank, uint64_t cycle) const
    {
        // An idle path can take one request per parity together.
        // At most one line can be waiting for the shared beat.
        const uint64_t ready = lineReady ? lineReady - 1 : 0;
        return std::max({bankReady[bank], ready, cycle});
    }

  public:
    // The L1 side can send both parities together but cannot keep
    // issuing down just one lane more than one beat ahead of its peer.
    // A stopped peer catches up with time, even if it never issues.
    bool canIssue(unsigned bank, uint64_t cycle) const
    {
        return bankReady[bank] <= std::max(cycle, bankReady[bank ^ 1]) + 1;
    }

    bool available(unsigned bank, uint64_t cycle, Cycles lookahead) const
    {
        return start(bank, cycle) - cycle <= uint64_t(lookahead);
    }

    Cycles reserve(unsigned bank, uint64_t cycle, Cycles interval,
                   unsigned burst, unsigned other, unsigned returning,
                   unsigned slots)
    {
        const auto grant = start(bank, cycle);
        const uint64_t unit = std::max(1u, slots);
        const uint64_t shared = std::min(other, slots);

        // Once the sibling starts its return it still shares the bus,
        // but it can no longer overlap a new bank access.
        assert(returning <= other);
        if (grant > bankReady[bank])
            overlap[bank] = 0;
        bankReady[bank] = grant + uint64_t(interval);
        if (interval > 1) {
            overlap[bank] += std::min(other - returning, slots);
            if (overlap[bank] >= 2 * unit) {
                overlap[bank] -= 2 * unit;
                --bankReady[bank];
            }
        }
        if (burst) {
            if (grant > lineReady)
                burstUsed = 0;
            lineReady = std::max(grant, lineReady) + 1;
            // Every line uses a beat. Only the part without overlap
            // advances the turnaround, even for back-to-back grants.
            burstUsed += unit - shared;
            if (burstUsed >= burst * unit) {
                ++lineReady;
                burstUsed -= burst * unit;
            }
        }
        return Cycles(grant - cycle);
    }
};

// Private L2 reads may release their miss credit before the data beats
// arrive. Until installation, the same TBE still supplies joined reads.
// Other responses go straight from Waiting to Ready.
struct FillInstallTable
{
    struct Waiting {};
    struct Returning {};
    struct Transfer {};
    struct Ready {};
    struct Installing {};
    struct Data {};
    struct Grant {};
    struct LastBeat {};

    constexpr auto
    operator()() const
    {
        using namespace sml::dsl;
        return make_transition_table(
            *state<Waiting>    + event<Transfer> = state<Returning>,
             state<Waiting>    + event<Data>     = state<Ready>,
             state<Returning>  + event<Data>     = state<Ready>,
             state<Ready>      + event<Grant>    = state<Installing>,
             state<Installing> + event<LastBeat> = X
        );
    }
};

// Per-L1 data service. This resource owns fill credits and the distinct
// installation, load-return budgets and snapshots awaiting delivery. Ruby
// TBEs own coherence state and the Sequencer retains CPU packet identity.
class L1DataService
{
  public:
    struct PendingResponse
    {
        SequencerRequest request;
        DataBlock data;
    };

  private:
    enum class Credit { Read, Write, None };

    class Entry : private sml::PhaseMachine<FillInstallTable>
    {
      public:
        bool demandRead;
        Credit credit;
        bool softwarePrefetch = false;
        bool detachedLeader = false;
        bool detachedOnly = false;

        Entry(bool demand, bool write)
            : demandRead(demand),
              credit(write ? Credit::Write : Credit::Read)
        {}

        void transfer() { advance<Transfer>(); }
        bool returning() const { return is<Returning>(); }

        // Several callbacks can observe the same returning line.
        bool arrive() { return tryAdvance(Data{}); }
        bool hasData() const { return !is<Waiting>() && !returning(); }
        bool needsGrant() const { return is<Ready>(); }
        bool installed() const { return finished(); }

        void grant() { advance<Grant>(); }
        void complete() { advance<LastBeat>(); }
    };

    unsigned capacity = 0;
    unsigned writeCapacity = 0;
    unsigned readBankCapacity = 0;
    bool orderedReuse = false;
    struct ReadPosition
    {
        Addr line;
        uint64_t released;
    };
    std::deque<ReadPosition> fillOrder[2];
    unsigned fillReclaimCycles = 0;
    unsigned fillReuseCycles = 0;
    unsigned overlapSlots = 0;
    unsigned readsInLane[4] = {};
    unsigned returningInLane[4] = {};
    unsigned writes = 0;
    unsigned upgrades = 0;
    unsigned demandReads = 0;
    unsigned detachedLeaders = 0;
    unsigned detachedOnly = 0;
    unsigned readyEntries = 0;
    unsigned releasedReads = 0;
    static unsigned readLane(Addr line) { return (line >> 6) & 3; }

    void releasePrefix(std::deque<ReadPosition> &bank, uint64_t cycle)
    {
        while (!bank.empty() && bank.front().line == MaxAddr) {
            const auto freed = bank.front().released;
            if (fillReuseCycles &&
                (cycle < freed || cycle - freed < fillReuseCycles))
                break;
            bank.pop_front();
        }
    }

    void releaseReadBank(Addr line, bool returning, bool cancel = false,
                         uint64_t cycle = 0)
    {
        if (readBankCapacity) {
            if (orderedReuse) {
                auto &bank = fillOrder[readBank(line)];
                auto pos = std::find_if(bank.begin(), bank.end(),
                    [line](const auto &p) { return p.line == line; });
                panic_if(pos == bank.end(), "Lost read fill at %#x", line);
                // A private L2 transfer has its own return path. Once its
                // bytes arrive it need not wait for an older off-core read.
                // Off-core read positions must also return a credit.
                if (cancel || returning)
                    bank.erase(pos);
                else
                    *pos = {MaxAddr, cycle};
                releasePrefix(bank, cycle);
            }
            auto &reads = readsInLane[readLane(line)];
            assert(reads);
            --reads;
            if (returning) {
                auto &transfers = returningInLane[readLane(line)];
                assert(transfers);
                --transfers;
            }
        }
    }
    void releaseCredit(Entry &entry)
    {
        assert(entry.credit != Credit::None);
        if (entry.credit == Credit::Write) {
            assert(writes);
            --writes;
        }
        if (entry.demandRead) {
            assert(demandReads);
            if (entry.detachedLeader) {
                assert(detachedLeaders);
                --detachedLeaders;
                entry.detachedLeader = false;
                if (entry.detachedOnly) {
                    assert(detachedOnly);
                    --detachedOnly;
                    entry.detachedOnly = false;
                }
            }
            --demandReads;
            entry.demandRead = false;
        }
        entry.credit = Credit::None;
    }
    std::unordered_map<Addr, Entry> entries;
    // Only one data transfer can be active. Writebacks can postpone the
    // next grant without moving this transfer's final beat.
    struct Installation
    {
        Addr line = 0;
        uint64_t start = 0;
        uint64_t last = 0;
    } installation;
    uint64_t nextInstallCycle = 0;
    PrivateReadSchedule privateReads;
    const unsigned installBytesPerCycle;
    unsigned returnWidth = 0;
    unsigned returnsUsed = 0;
    uint64_t returnCycle = uint64_t(-1);
    // DataBlock has deep-copy semantics, including its atomic log. Freeze
    // the line once and transfer ownership out of the FIFO before callbacks.
    std::deque<std::unique_ptr<PendingResponse>> pendingResponses;

    bool publishedStoreLineValid = false;
    uint64_t publishedStoreCycle = 0;
    Addr publishedStoreLine = 0;
    L1DataAccessBudget requestAccess;

  public:
    enum class InstallResult { Blocked, InProgress, Complete };
    enum class Release { Installed, Cancelled, L2Only };

    explicit L1DataService(unsigned install_bytes_per_cycle)
        : installBytesPerCycle(install_bytes_per_cycle)
    {}

    void setCapacity(unsigned value) { capacity = value; }
    void setWriteCapacity(unsigned value) { writeCapacity = value; }
    void setReadBankCapacity(unsigned value, unsigned slots = 0,
                             bool ordered = false, unsigned reclaim = 0,
                             unsigned reuse = 0)
    {
        fatal_if(reclaim && reuse > reclaim,
                 "Read fill reclaim precedes credit return");
        readBankCapacity = value;
        overlapSlots = slots;
        orderedReuse = ordered && value;
        fillReclaimCycles = reclaim;
        fillReuseCycles = reuse;
    }
    static unsigned readBank(Addr line) { return readLane(line) & 1; }
    // A slow older miss can delay a returned position, but not forever.
    // Reclaim on admission pressure only. Never free a live fill or
    // consult the source or predicted return time of a pending miss.
    void reclaimReadPositions(Addr line, uint64_t cycle)
    {
        if (!orderedReuse)
            return;
        auto &bank = fillOrder[readBank(line)];
        releasePrefix(bank, cycle);
        if (fillReclaimCycles && bank.size() >= readBankCapacity) {
            std::erase_if(bank, [this, cycle](const ReadPosition &p) {
                return p.line == MaxAddr && cycle >= p.released &&
                    cycle - p.released >= fillReclaimCycles;
            });
        }
    }
    bool readBankFull(unsigned bank) const
    {
        if (orderedReuse)
            return fillOrder[bank].size() >= readBankCapacity;
        return readBankCapacity &&
            readsInLane[bank] + readsInLane[bank + 2] >= readBankCapacity;
    }
    L1DataAccessResource *dataAccess() { return &requestAccess; }

    enum class ReadOrder { Shareable, Disjoint, Wait };
    static bool
    disjointBytes(Addr load, unsigned size, uint64_t sequence,
                  Addr write, const std::vector<bool> &enabled,
                  uint64_t last_producer)
    {
        // The write packet can span a line even for two small writes.
        // Every enabled byte must be older and outside the read.
        if (!last_producer || last_producer >= sequence || enabled.empty())
            return false;
        for (unsigned i = 0; i < size; ++i) {
            const Addr offset = load + i - write;
            if (offset < enabled.size() && enabled[offset])
                return false;
        }
        return true;
    }
    static ReadOrder
    readOrder(const LineRequests &line, const SequencerRequest &load)
    {
        const auto *packet = load.pkt;
        ReadOrder order = ReadOrder::Shareable;
        for (const auto &entry : line) {
            if (&entry == &load)
                return order;
            if (entry.order != SequencerRequest::Order::Barrier)
                continue;
            const auto &read = packet->req;
            const auto &write = entry.pkt->req;
            const auto candidate = read->getExtension<DisjointRead>();
            const auto store = write->getExtension<TSOOrderedStore>();
            if (!candidate || !store ||
                write->isSecure() != read->isSecure() ||
                !write->hasContextId() || !read->hasContextId() ||
                write->contextId() != read->contextId() ||
                write->getByteEnable().size() != entry.pkt->getSize() ||
                !disjointBytes(packet->getAddr(), packet->getSize(),
                               candidate->sequence, entry.pkt->getAddr(),
                               write->getByteEnable(), store->lastProducer))
                return ReadOrder::Wait;
            order = ReadOrder::Disjoint;
        }
        return ReadOrder::Wait;
    }

    // Freeze the whole grant before any delivery can admit another read.
    // An unobserved shareable load keeps its place for its own lookup.
    // Only the first remaining packet can consume a non-shareable grant.
    static size_t
    selectFillReads(LineRequests &line)
    {
        using Order = SequencerRequest::Order;
        size_t selected = 0;
        bool retained = false;
        for (auto &entry : line) {
            if (entry.order == Order::Supplied)
                continue;
            const bool barrier = entry.order == Order::Barrier;
            if (barrier && (retained || !entry.registered()))
                break;
            if (!entry.registered()) {
                retained = true;
                continue;
            }
            entry.order = Order::Supplied;
            ++selected;
            if (barrier)
                break;
        }
        return selected;
    }

    void setReturnWidths(unsigned response, unsigned shared)
    {
        returnWidth = response;
        requestAccess.setRequestReturnWidth(shared);
    }
    bool hasReturnLimit() const
    { return returnWidth || requestAccess.hasRequestReturnLimit(); }
    size_t pendingResponseCount() const { return pendingResponses.size(); }
    bool hasPendingResponses() const { return !pendingResponses.empty(); }
    bool hasOverdueResponse(Cycles now, Cycles threshold) const
    {
        for (const auto &response : pendingResponses)
            if (now - response->request.issue_time >= threshold)
                return true;
        return false;
    }
    void enqueueResponse(const SequencerRequest &request, const DataBlock &data)
    {
        pendingResponses.push_back(
            std::make_unique<PendingResponse>(request, data));
    }
    std::unique_ptr<PendingResponse> dequeueResponse(uint64_t cycle)
    {
        if (pendingResponses.empty() || !tryReturn(cycle))
            return nullptr;
        auto response = std::move(pendingResponses.front());
        pendingResponses.pop_front();
        return response;
    }
    int functionalWriteResponses(Packet *pkt)
    {
        int written = 0;
        for (const auto &snapshot : pendingResponses) {
            auto &response = *snapshot;
            const int bytes = response.data.getBlockSize();
            assert(bytes > 0 && (bytes & (bytes - 1)) == 0);
            const Addr line = response.request.pkt->getAddr() & ~(Addr(bytes) - 1);
            const bool overlaps = pkt->isSecure() == response.request.pkt->isSecure() &&
                pkt->getAddr() < line + bytes &&
                line < pkt->getAddr() + pkt->getSize();
            pkt->trySatisfyFunctional(nullptr, line,
                response.request.pkt->isSecure(), bytes,
                response.data.getDataMod(0));
            written += overlaps;
        }
        return written;
    }
    bool returnAvailable(uint64_t cycle) const
    {
        return (!returnWidth || returnCycle != cycle ||
                returnsUsed < returnWidth) &&
            requestAccess.fillReturnAvailable(cycle);
    }
    bool tryReturn(uint64_t cycle)
    {
        if (!returnAvailable(cycle)) return false;
        requestAccess.noteFillReturn(cycle);
        if (!returnWidth) return true;
        if (returnCycle != cycle) {
            returnCycle = cycle;
            returnsUsed = 0;
        }
        ++returnsUsed;
        return true;
    }
    bool canPublishStore(Addr line, uint64_t cycle) const
    {
        return !publishedStoreLineValid || publishedStoreCycle != cycle ||
            publishedStoreLine == line;
    }
    void notePublishedStore(Addr line, uint64_t cycle)
    {
        assert(canPublishStore(line, cycle));
        publishedStoreLineValid = true;
        publishedStoreCycle = cycle;
        publishedStoreLine = line;
    }
    bool canAllocate(bool write = false) const
    {
        // A returning L2 hit has released its miss credit, but the
        // private controller still needs a record until installation.
        return (capacity == 0 || occupiedCredits() < capacity) &&
            (!write || writeCapacity == 0 || writes < writeCapacity);
    }
    bool canAllocateRead(Addr line) const
    {
        return canAllocate() && !readBankFull(readBank(line));
    }
    bool contains(Addr line) const { return entries.count(line) != 0; }
    void markSoftwarePrefetch(Addr line) { entries.at(line).softwarePrefetch = true; }
    bool fromSoftwarePrefetch(Addr line) const
    {
        const auto it = entries.find(line);
        return it != entries.end() && it->second.softwarePrefetch;
    }
    // The protocol TBE owns the line identity of an upgrade. Charging
    // the credit here must never make a same-line load join a data fill.
    void reserveUpgrade()
    {
        assert(canAllocate(true));
        ++upgrades;
        ++writes;
    }

    void releaseUpgrade()
    {
        assert(upgrades && writes);
        --upgrades;
        --writes;
    }

    size_t size() const { return entries.size() + upgrades; }
    size_t occupiedCredits() const { return size() - releasedReads; }
    unsigned demandReadCount() const { return demandReads; }
    unsigned detachedLeaderCount() const { return detachedLeaders; }
    unsigned detachedOnlyCount() const { return detachedOnly; }

    // Observe the registered leader only. A detached follower does not
    // take over a pre-existing fill. A real reader can join at most once
    // for purposes of the detached-only interval.
    void markDetachedLeader(Addr line)
    {
        auto &entry = entries.at(line);
        assert(entry.demandRead && entry.credit == Credit::Read);
        assert(!entry.detachedLeader);
        entry.detachedLeader = entry.detachedOnly = true;
        ++detachedLeaders;
        ++detachedOnly;
    }

    bool registerConsumer(Addr line)
    {
        auto it = entries.find(line);
        if (it == entries.end() || !it->second.detachedOnly)
            return false;
        assert(detachedOnly);
        --detachedOnly;
        it->second.detachedOnly = false;
        return true;
    }

    unsigned readyCount() const { return readyEntries; }
    bool ready(Addr line) const
    {
        auto it = entries.find(line);
        return it != entries.end() && it->second.hasData();
    }

    bool writebackAvailable(uint64_t cycle) const
    {
        return cycle >= nextInstallCycle;
    }

    // Count the occupied cycles before the final beat. Account this
    // interval before a cancellation or another grant can replace it.
    uint64_t installServiceCycles(uint64_t from, uint64_t to) const
    {
        const auto first = std::max(from, installation.start);
        const auto end = std::min(to, installation.last);
        return end > first ? end - first : 0;
    }

    // Reserve service on a bank only when its first free cycle lies
    // inside the admission window. Rejected lookups leave it untouched.
    bool canIssuePrivateRead(Addr line, uint64_t cycle) const
    {
        return privateReads.canIssue(readBank(line), cycle);
    }

    bool privateReadAvailable(Addr line, uint64_t cycle,
                              Cycles window = Cycles(0)) const
    {
        return privateReads.available(readBank(line), cycle, window);
    }

    Cycles reservePrivateRead(Addr line, uint64_t cycle, Cycles interval,
                              unsigned burst = 0)
    {
        // Flipping PA[7] selects the sibling under the same PA[6].
        const unsigned sibling = readLane(line) ^ 2;
        return privateReads.reserve(readBank(line), cycle, interval, burst,
            readsInLane[sibling], returningInLane[sibling], overlapSlots);
    }

    // The protocol copies a private victim to L2 immediately. Its bus
    // reservation only delays fills that have not yet begun installation.
    void reserveWriteback(uint64_t cycle, Cycles cost)
    {
        nextInstallCycle = std::max(nextInstallCycle, cycle) + uint64_t(cost);
    }

    InstallResult
    advanceInstall(Addr line, uint64_t cycle, unsigned bytes)
    {
        // Permission-only responses use neither a fill nor a bus beat.
        auto it = entries.find(line);
        if (it == entries.end())
            return InstallResult::Complete;
        auto &entry = it->second;
        panic_if(!entry.hasData(), "Installing L1 fill before data arrived");
        if (entry.needsGrant()) {
            if (cycle < nextInstallCycle)
                return InstallResult::Blocked;
            const unsigned beats = (bytes + installBytesPerCycle - 1) /
                                   installBytesPerCycle;
            assert(beats);
            nextInstallCycle = cycle + beats;
            installation = {line, cycle, nextInstallCycle - 1};
            entry.grant();
        }
        // If another line owns the port, this grant already expired.
        // The controller may not have revisited the old line in time.
        if (installation.line == line && cycle < installation.last)
            return InstallResult::InProgress;
        if (!entry.installed())
            entry.complete();
        return InstallResult::Complete;
    }

    void allocate(Addr line, bool demand_read, bool write_initiated)
    {
        assert(write_initiated ? canAllocate(true) : canAllocateRead(line));
        const auto inserted =
            entries.try_emplace(line, demand_read, write_initiated).second;
        panic_if(!inserted, "Duplicate L1 data fill at %#x", line);
        if (readBankCapacity && !write_initiated)
            ++readsInLane[readLane(line)];
        if (orderedReuse && !write_initiated)
            fillOrder[readBank(line)].push_back({line, 0});
        if (demand_read) ++demandReads;
        if (write_initiated) ++writes;
    }

    void startReturn(Addr line)
    {
        auto &entry = entries.at(line);
        panic_if(entry.credit != Credit::Read,
                 "Invalid L2 return at %#x", line);
        entry.transfer();
        if (readBankCapacity)
            ++returningInLane[readLane(line)];
        // The outstanding read ends here. Its bank still carries the
        // returning line until Data, or until a cancellation reclaims it.
        releaseCredit(entry);
        ++releasedReads;
    }

    bool returning(Addr line) const { return entries.at(line).returning(); }

    void markReady(Addr line)
    {
        auto it = entries.find(line);
        if (it != entries.end() && it->second.arrive()) {
            if (it->second.credit == Credit::None)
                releaseReadBank(line, true);
            ++readyEntries;
        }
    }

    bool pending(Addr line) const
    {
        auto it = entries.find(line);
        return it != entries.end() && !it->second.hasData();
    }

    bool needsDemandRead(Addr line) const
    {
        auto it = entries.find(line);
        return it != entries.end() && !it->second.demandRead &&
            it->second.credit != Credit::None;
    }

    void observeDemandRead(Addr line)
    {
        auto it = entries.find(line);
        assert(needsDemandRead(line));
        it->second.demandRead = true;
        ++demandReads;
    }

    bool
    release(Addr line, Release reason, uint64_t cycle = 0)
    {
        auto it = entries.find(line);
        if (it == entries.end()) {
            panic_if(reason == Release::L2Only, "Missing L2-only fill");
            return false;
        }
        auto &entry = it->second;
        panic_if(reason == Release::Installed && !entry.installed(),
                 "Releasing L1 fill before final beat");
        panic_if(reason == Release::L2Only && entry.hasData(),
                 "L2-only fill bypassed L1 after data arrived");
        if (entry.credit == Credit::Read || entry.returning())
            releaseReadBank(line, entry.returning(),
                            reason == Release::Cancelled, cycle);
        if (entry.credit == Credit::None) {
            assert(releasedReads);
            --releasedReads;
        } else {
            releaseCredit(entry);
        }
        if (entry.hasData()) {
            assert(readyEntries);
            --readyEntries;
            if (installation.line == line)
                installation = {};
        }
        entries.erase(it);
        return true;
    }
};

} // namespace gem5::ruby
#endif
