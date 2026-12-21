// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_L1_DATA_SERVICE_HH__
#define __MEM_RUBY_STRUCTURES_L1_DATA_SERVICE_HH__

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <deque>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/sml/machine.hh"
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

  public:
    Cycles
    reserve(uint64_t now, Cycles interval, unsigned burst)
    {
        if (!interval)
            return Cycles(0);
        assert(burst);
        const uint64_t allowance = uint64_t(interval) * (burst - 1);
        const uint64_t queued = next > allowance ? next - allowance : 0;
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

    auto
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
    struct FillParticipant
    {
        PacketPtr packet;
        bool follower;
        bool hasServiceSource;
    };

  private:
    enum class Credit { Read, Write, None };

    class Entry : private sml::Machine<FillInstallTable>
    {
      private:
        uint64_t lastBeat = 0;

      public:
        bool demandRead;
        Credit credit;
        bool softwarePrefetch = false;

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

        void
        grant(uint64_t last)
        {
            advance<Grant>();
            lastBeat = last;
        }

        bool
        complete(uint64_t now)
        {
            if (is<Installing>() && now >= lastBeat)
                advance<LastBeat>();
            return finished();
        }
    };

    unsigned capacity = 0;
    unsigned writeCapacity = 0;
    unsigned readBankCapacity = 0;
    unsigned overlapSlots = 0;
    unsigned readsInLane[4] = {};
    unsigned returningInLane[4] = {};
    unsigned writes = 0;
    unsigned upgrades = 0;
    unsigned demandReads = 0;
    unsigned readyEntries = 0;
    unsigned releasedReads = 0;
    static unsigned readLane(Addr line) { return (line >> 6) & 3; }

    void releaseReadBank(Addr line, bool returning)
    {
        if (readBankCapacity) {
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
            --demandReads;
            entry.demandRead = false;
        }
        entry.credit = Credit::None;
    }
    std::unordered_map<Addr, Entry> entries;
    uint64_t nextInstallCycle = 0;
    PrivateReadSchedule privateReads;
    const unsigned installBytesPerCycle;
    unsigned returnWidth = 0;
    unsigned returnsUsed = 0;
    uint64_t returnCycle = uint64_t(-1);
    std::deque<PendingResponse> pendingResponses;
    struct FillRegistration
    {
        bool follower;
        bool hasServiceSource;
    };
    struct OrderedLineRequest
    {
        PacketPtr packet;
        bool shareable;
    };
    // Packet ownership stays with the Sequencer. The L1 service retains its
    // own per-line order and barriers, including operations that do not join
    // an FB. Only a stable L1 hit can cross an eligible ordered write.
    std::unordered_map<Addr, std::list<OrderedLineRequest>> lineRequests;
    std::unordered_map<PacketPtr, FillRegistration> fillParticipants;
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
    void setReadBankCapacity(unsigned value, unsigned slots = 0)
    {
        readBankCapacity = value;
        overlapSlots = slots;
    }
    static unsigned readBank(Addr line) { return readLane(line) & 1; }
    bool readBankFull(unsigned bank) const
    {
        return readBankCapacity &&
            readsInLane[bank] + readsInLane[bank + 2] >= readBankCapacity;
    }
    L1DataAccessResource *dataAccess() { return &requestAccess; }
    void admitLineRequest(Addr line, PacketPtr packet, bool shareable)
    {
        assert(packet);
        lineRequests[line].push_back({packet, shareable});
    }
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
    ReadOrder readOrder(Addr line, PacketPtr packet) const
    {
        const auto found = lineRequests.find(line);
        if (found == lineRequests.end())
            return ReadOrder::Wait;
        ReadOrder order = ReadOrder::Shareable;
        for (const auto &entry : found->second) {
            if (entry.packet == packet)
                return order;
            if (entry.shareable)
                continue;
            const auto &read = packet->req;
            const auto &write = entry.packet->req;
            const auto candidate = read->getExtension<DisjointRead>();
            const auto store = write->getExtension<TSOOrderedStore>();
            if (!candidate || !store ||
                write->isSecure() != read->isSecure() ||
                !write->hasContextId() || !read->hasContextId() ||
                write->contextId() != read->contextId() ||
                write->getByteEnable().size() != entry.packet->getSize() ||
                !disjointBytes(packet->getAddr(), packet->getSize(),
                               candidate->sequence, entry.packet->getAddr(),
                               write->getByteEnable(), store->lastProducer))
                return ReadOrder::Wait;
            order = ReadOrder::Disjoint;
        }
        return ReadOrder::Wait;
    }
    void finishLineRequest(Addr line, PacketPtr packet)
    {
        const auto found = lineRequests.find(line);
        if (found == lineRequests.end())
            return;
        auto &ordered = found->second;
        for (auto it = ordered.begin(); it != ordered.end(); ++it) {
            if (it->packet == packet) {
                ordered.erase(it);
                if (ordered.empty()) lineRequests.erase(found);
                return;
            }
        }
    }
    bool registerFillRead(PacketPtr packet, bool follower,
                          bool has_service_source)
    {
        assert(packet);
        auto [it, inserted] = fillParticipants.emplace(
            packet, FillRegistration{follower, has_service_source});
        if (!inserted)
            it->second = {follower, has_service_source};
        return inserted;
    }
    bool hasFillRead(PacketPtr packet) const
    { return packet && fillParticipants.count(packet) != 0; }
    bool cancelFillRead(PacketPtr packet)
    {
        return packet && fillParticipants.erase(packet) != 0;
    }
    std::vector<FillParticipant> selectFillReads(Addr line)
    {
        std::vector<FillParticipant> selected;
        const auto found = lineRequests.find(line);
        if (found == lineRequests.end())
            return selected;
        auto &ordered = found->second;
        bool retained_older = false;
        for (auto entry = ordered.begin(); entry != ordered.end();) {
            const bool can_share = entry->shareable;
            // A non-shareable request may be supplied only when it will be
            // at the head after the preceding selected reads are removed.
            if (!can_share && retained_older)
                break;
            const auto it = fillParticipants.find(entry->packet);
            if (it == fillParticipants.end()) {
                if (!can_share)
                    break;
                retained_older = true;
                ++entry;
                continue;
            }
            selected.push_back({entry->packet, it->second.follower,
                                it->second.hasServiceSource});
            fillParticipants.erase(it);
            entry = ordered.erase(entry);
            if (!can_share)
                break;
        }
        if (ordered.empty()) lineRequests.erase(found);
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
            if (now - response.request.issue_time >= threshold)
                return true;
        return false;
    }
    void enqueueResponse(const SequencerRequest &request, const DataBlock &data)
    { pendingResponses.push_back({request, data}); }
    std::optional<PendingResponse> dequeueResponse(uint64_t cycle)
    {
        if (pendingResponses.empty() || !tryReturn(cycle))
            return std::nullopt;
        PendingResponse response = std::move(pendingResponses.front());
        pendingResponses.pop_front();
        return response;
    }
    int functionalWriteResponses(Packet *pkt)
    {
        int written = 0;
        for (auto &response : pendingResponses) {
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
    bool tryReturn(uint64_t cycle)
    {
        if (!returnWidth) return requestAccess.tryFillReturn(cycle);
        if (returnCycle != cycle) {
            returnCycle = cycle;
            returnsUsed = 0;
        }
        if (returnsUsed >= returnWidth || !requestAccess.tryFillReturn(cycle))
            return false;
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
            entry.grant(nextInstallCycle - 1);
        }
        return entry.complete(cycle) ? InstallResult::Complete :
                                       InstallResult::InProgress;
    }

    void allocate(Addr line, bool demand_read, bool write_initiated)
    {
        assert(write_initiated ? canAllocate(true) : canAllocateRead(line));
        const auto inserted =
            entries.try_emplace(line, demand_read, write_initiated).second;
        panic_if(!inserted, "Duplicate L1 data fill at %#x", line);
        if (readBankCapacity && !write_initiated)
            ++readsInLane[readLane(line)];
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
    release(Addr line, Release reason)
    {
        auto it = entries.find(line);
        if (it == entries.end()) {
            panic_if(reason == Release::L2Only, "Missing L2 prepare fill");
            return false;
        }
        auto &entry = it->second;
        panic_if(reason == Release::Installed && !entry.installed(),
                 "Releasing L1 fill before final beat");
        panic_if(reason == Release::L2Only && entry.hasData(),
                 "L2 prepare bypassed L1 after data arrived");
        if (entry.credit == Credit::Read || entry.returning())
            releaseReadBank(line, entry.returning());
        if (entry.credit == Credit::None) {
            assert(releasedReads);
            --releasedReads;
        } else {
            releaseCredit(entry);
        }
        if (entry.hasData()) {
            assert(readyEntries);
            --readyEntries;
        }
        entries.erase(it);
        return true;
    }
};

} // namespace gem5::ruby
#endif
