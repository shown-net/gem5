/*
 * Oracle-only Ruby response facts carried on a Request. These fields never
 * enter the functional trace and do not affect cache behavior.
 */

#ifndef __MEM_TAOTRACE_RESPONSE_HH__
#define __MEM_TAOTRACE_RESPONSE_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/extensible.hh"
#include "mem/request.hh"
#include "mem/retired_load_miss.hh"
#include "mem/retired_prepare_service.hh"
#include "sim/cur_tick.hh"

namespace gem5
{

enum class TaoTraceNativeTerminalReason : uint32_t
{
    None = 0,
    PredicatedOff = 1u << 0,
    NoRequest = 1u << 1,
    StoreForward = 1u << 2,
    LocalAccess = 1u << 3,
    FailedStoreConditional = 1u << 4,
    ZeroSize = 1u << 5,
    PrefetchSkipped = 1u << 6,
    StoreOverwriteElided = 1u << 7,
    StoreBufferCombined = 1u << 8,
    DeviceBypassComplete = 1u << 9,
};

enum class TaoTraceNativeCacheOutcome : uint32_t
{
    Hit = 0,
    TagMiss = 1,
    PermissionUpgrade = 2,
    MergedMiss = 3,
    RemoteSupply = 4,
};

// Optional request-scoped observer for a core's demand-load occupancy.
// Accepted traffic remains outstanding until its own response, including
// speculative requests that have already been squashed architecturally.
class DemandMissObservation : public Extension<Request, DemandMissObservation>
{
  public:
    // The final argument is the earliest requester-visible tick for a
    // confirmed memory wait. Other populations are visible immediately.
    using Change = std::function<void(unsigned, int, Tick)>;

    std::unique_ptr<ExtensionBase> clone() const override
    {
        // Request copies representing the same transaction share exactly one
        // live observation; their first response closes it only once.
        return std::make_unique<DemandMissObservation>(*this);
    }

    void begin(Change change, bool cacheable)
    {
        if (state->active) throw std::logic_error("demand observation already active");
        state->callback = std::move(change);
        state->active = true;
        state->cacheableRequest = cacheable;
        state->missMask = 0;
        state->l1Unknown = cacheable;
        state->offcoreSent = MaxTick;
        state->callback(3, 1, 0);
        if (state->l1Unknown) state->callback(4, 1, 0);
    }

    void observe(unsigned level, bool is_miss)
    {
        if (!state->active || !state->cacheableRequest || level >= 3)
            return;
        if (level == 0 && state->l1Unknown) {
            state->l1Unknown = false;
            state->callback(4, -1, 0);
        }
        if (!is_miss || (state->missMask & (1u << level))) return;
        state->missMask |= 1u << level;
        state->callback(level, 1, 0);
    }

    void noteOffcoreSend(Tick sent) { state->offcoreSent = sent; }
    Tick offcoreSend() const { return state->offcoreSent; }

    // A demand can be waiting for a software prefetch without issuing its
    // own miss. Keep its two occupancies out of the leading lookup masks.
    void followMiss(Tick notice)
    {
        if (!state->active || !state->cacheableRequest)
            return;
        if (!state->follows) {
            state->follows = true;
            state->callback(6, 1, 0);
        }
        if (notice != MaxTick && state->parentNotice == MaxTick) {
            state->parentNotice = notice;
            state->callback(7, 1, notice);
        }
    }

    // A private owner can supply the line after a negative LLC lookup.
    // Start the socket-miss interval only when the home actually waits
    // for memory, including a later fallback from the peer path.
    void observeHomeMemory(Tick visible)
    {
        if (!state->active || !state->cacheableRequest || state->homeMemory)
            return;
        state->homeMemory = true;
        state->visible = visible;
        state->callback(5, 1, state->visible);
    }

    void finish()
    {
        if (!state->active) return;
        for (unsigned level = 0; level < 3; ++level)
            if (state->missMask & (1u << level))
                state->callback(level, -1, 0);
        if (state->l1Unknown) state->callback(4, -1, 0);
        if (state->homeMemory) state->callback(5, -1, state->visible);
        if (state->follows) state->callback(6, -1, 0);
        if (state->parentNotice != MaxTick)
            state->callback(7, -1, state->parentNotice);
        state->follows = false;
        state->parentNotice = MaxTick;
        state->callback(3, -1, 0);
        state->homeMemory = false;
        state->active = false;
        state->missMask = 0;
        state->callback = {};
    }

    bool isActive() const { return state->active; }

  private:
    struct State {
        Change callback;
        unsigned missMask = 0;
        bool active = false, cacheableRequest = false, l1Unknown = false;
        bool homeMemory = false;
        bool follows = false;
        Tick parentNotice = MaxTick;
        Tick offcoreSent = MaxTick, visible = MaxTick;
    };
    std::shared_ptr<State> state = std::make_shared<State>();
};

// Only a real outgoing prefetch starts the L2 interval. A follower can
// arrive before its send, before the home lookup, or after the notice.
class PrefetchMissObservation :
    public Extension<Request, PrefetchMissObservation>
{
    std::vector<std::weak_ptr<DemandMissObservation>> readers;
    Tick sent = MaxTick, notice = MaxTick;

  public:
    std::unique_ptr<ExtensionBase> clone() const override
    { return std::make_unique<PrefetchMissObservation>(*this); }

    void join(const std::shared_ptr<DemandMissObservation> &reader)
    {
        if (sent != MaxTick)
            reader->followMiss(notice);
        if (notice == MaxTick)
            readers.emplace_back(reader);
    }

    void send(Tick at)
    {
        sent = at;
        for (auto &weak : readers)
            if (auto reader = weak.lock())
                reader->followMiss(MaxTick);
    }

    Tick sendTick() const { return sent; }
    void homeMiss(Tick visible)
    {
        notice = visible;
        for (auto &weak : readers)
            if (auto reader = weak.lock())
                reader->followMiss(visible);
        readers.clear();
    }
};

// Why a late-prefetch parent witness was rejected. Bits are independent of
// the request diagnostic outcomes and never classify by themselves.
enum class TaoTraceParentReject : uint8_t
{
    None = 0,
    Uniqueness = 1u << 0, // conflicting identity/edge or follower storage overflow
    StaleInvalidated = 1u << 1,
};

// The origin of the data in this particular fill, not the last network
// sender and not an extra lookup attributed to a merged load.
enum class TaoTraceServiceSource : uint8_t
{
    Unknown = 0, L2 = 1, LLC = 2, Memory = 3, RemoteOwner = 4,
    L1I = 5, CleanPeer = 6, DirtyPeer = 7,
};

// Lookup state for a single physical access. A split load can expose
// several states at the same level. These bits describe the request, not
// the supplier of a fill shared with another request.
enum TaoTraceLookup : uint8_t
{
    LookupUnknown = 1, LookupHit = 2, LookupMiss = 4, LookupSkipped = 8,
    LookupUpgrade = 16, LookupMerged = 32, LookupForwarded = 64,
};

enum RetiredL3Supplier : uint8_t
{
    RetiredDirtyPeer = 1, RetiredLlc = 2, RetiredLocalMemory = 4,
    RetiredUnknownSupplier = 8, RetiredCheckedLlc = 16,
    RetiredCleanPeer = 32, RetiredSiblingL1I = 64, RetiredUnspecificPeer = 128,
};

// A hierarchy outcome for the fill transaction, kept distinct from the
// eventual data supplier. Zero is explicitly unknown when recorded.
enum class TaoTraceServiceOutcome : uint32_t
{
    Unknown = 0, Hit = 1, Miss = 2, NotAccessed = 3,
};

// One fact per completed physical fragment.  Preserve the tuple across split
// aggregation; independent masks would combine outcomes from different lines.
struct TaoTraceServiceFact
{
    uint8_t source = 0;
    uint8_t l2Outcome = 0;
    uint8_t l3Outcome = 0;
    bool follower = false;
    // This fragment's own lookups, independent of a shared fill's path.
    // See TaoTraceLookup.
    uint8_t ownL2Mask = 0;
    uint8_t ownL3Mask = 0;
    bool cleanOwnerHit = false;
};

struct TaoTraceServiceSummary
{
    uint64_t count = 0;
    // Source of each retiring fragment. A demand that promotes a live
    // L2 prefetch can use its parent's reply without a new home lookup.
    uint8_t dataL2Mask = 0;
    uint8_t dataL3Mask = 0;
    uint8_t followerSources = 0;
    uint8_t requestSuppliers = 0;
    uint8_t missingSuppliers = 0;
    bool peerFallback = false;

    void add(const TaoTraceServiceFact &fact)
    {
        ++count;
        if (fact.ownL2Mask == LookupMerged && !fact.follower &&
            fact.l2Outcome == unsigned(TaoTraceServiceOutcome::Miss)) {
            // Only the first L1 consumer is registered on this L2 TBE.
            // Resolve its source before reducing split fragments. Later
            // L1 followers retain their separate fill-buffer attribution.
            dataL2Mask |= LookupMiss;
            switch (TaoTraceServiceOutcome(fact.l3Outcome)) {
              case TaoTraceServiceOutcome::Hit: dataL3Mask |= LookupHit; break;
              case TaoTraceServiceOutcome::Miss: dataL3Mask |= LookupMiss; break;
              case TaoTraceServiceOutcome::NotAccessed:
                dataL3Mask |= LookupSkipped;
                break;
              default:
                dataL3Mask |= fact.source == unsigned(TaoTraceServiceSource::CleanPeer) ||
                    fact.source == unsigned(TaoTraceServiceSource::DirtyPeer) ?
                    LookupForwarded : LookupUnknown;
            }
        } else {
            dataL2Mask |= fact.ownL2Mask;
            dataL3Mask |= fact.ownL3Mask;
        }
        if (fact.follower) {
            followerSources |= 1u << fact.source;
            // Missing shared supplier metadata affects only the follower
            // diagnostic. This fragment made no independent request.
            if (!fact.source) requestSuppliers |= RetiredUnknownSupplier;
            return;
        }
        using Source = TaoTraceServiceSource;
        switch (Source(fact.source)) {
          case Source::L2:
            break;
          case Source::L1I:
            requestSuppliers |= RetiredSiblingL1I;
            break;
          case Source::RemoteOwner:
            requestSuppliers |= RetiredUnspecificPeer;
            missingSuppliers |= RetiredDirtyPeer;
            break;
          case Source::CleanPeer:
            requestSuppliers |= RetiredCleanPeer;
            break;
          case Source::DirtyPeer:
            requestSuppliers |= RetiredDirtyPeer;
            break;
          case Source::LLC:
            if (fact.l3Outcome == 1) {
                requestSuppliers |= fact.cleanOwnerHit ?
                    RetiredCheckedLlc : RetiredLlc;
            } else {
                requestSuppliers |= RetiredUnknownSupplier;
                missingSuppliers |= RetiredLlc | RetiredCheckedLlc;
            }
            break;
          case Source::Memory:
            if (fact.l3Outcome == 2) {
                requestSuppliers |= RetiredLocalMemory;
                peerFallback |= bool(fact.ownL3Mask & LookupForwarded);
            } else {
                requestSuppliers |= RetiredUnknownSupplier;
                missingSuppliers |= RetiredLocalMemory;
            }
            break;
          default:
            requestSuppliers |= RetiredUnknownSupplier;
            if (fact.ownL3Mask != LookupSkipped)
                missingSuppliers |= RetiredLlc | RetiredCheckedLlc |
                    RetiredDirtyPeer | RetiredLocalMemory;
        }
    }

    void merge(const TaoTraceServiceSummary &other)
    {
        count += other.count;
        dataL2Mask |= other.dataL2Mask;
        dataL3Mask |= other.dataL3Mask;
        followerSources |= other.followerSources;
        requestSuppliers |= other.requestSuppliers;
        missingSuppliers |= other.missingSuppliers;
        peerFallback |= other.peerFallback;
    }

    void invalidate()
    {
        if (!count) return;
        dataL2Mask = dataL3Mask = LookupUnknown;
        if (followerSources) followerSources = 1;
        requestSuppliers = RetiredUnknownSupplier;
        missingSuppliers = RetiredLlc | RetiredCheckedLlc | RetiredDirtyPeer |
            RetiredLocalMemory;
        peerFallback = false;
    }
};

struct TaoTraceNativeHierarchyFacts
{
    static constexpr unsigned Levels = 3;
    std::array<uint32_t, Levels> accesses{};
    std::array<uint32_t, Levels> hits{};
    std::array<uint32_t, Levels> tagMisses{};
    std::array<uint32_t, Levels> permissionUpgrades{};
    std::array<uint32_t, Levels> mergedMisses{};
    std::array<uint32_t, Levels> remoteSupplies{};
    // Oracle-only evidence: demand encountered an in-flight prefetch.
    std::array<uint32_t, Levels> latePrefetches{};
    // Diagnostic witness of the explicitly linked private-L2 prefetch's LLC
    // lookup, indexed by TaoTraceNativeCacheOutcome. Not demand classification.
    std::array<uint32_t, 5> l2PrefetchParentLlc{};
    // Immediate message sender and response type; not ultimate cache/DRAM tier.
    std::array<uint32_t, 3> l2PrefetchParentSender{};
    std::array<uint32_t, 3> l2PrefetchParentResponse{};
    // Parallel observer chain begun at the L1D (L0 controller) prefetcher:
    // its carried generation is forwarded by the private L2 (L1 controller)
    // and looked up at the LLC.  Same witness semantics as the L2 chain but
    // an independent population; never a retired PMU value.
    std::array<uint32_t, 5> l1PrefetchParentLlc{};
    std::array<uint32_t, 3> l1PrefetchParentSender{};
    std::array<uint32_t, 3> l1PrefetchParentResponse{};
    uint32_t uniqueFills = 0;
    uint32_t rubyMemoryFetches = 0;
    uint32_t memoryReadTransactions = 0;

    void
    observe(unsigned level, TaoTraceNativeCacheOutcome outcome)
    {
        if (level >= Levels) return;
        ++accesses[level];
        switch (outcome) {
          case TaoTraceNativeCacheOutcome::Hit: ++hits[level]; break;
          case TaoTraceNativeCacheOutcome::TagMiss: ++tagMisses[level]; break;
          case TaoTraceNativeCacheOutcome::PermissionUpgrade:
            ++permissionUpgrades[level];
            break;
          case TaoTraceNativeCacheOutcome::MergedMiss:
            ++mergedMisses[level];
            break;
          case TaoTraceNativeCacheOutcome::RemoteSupply:
            ++remoteSupplies[level];
            break;
        }
    }

    void
    merge(const TaoTraceNativeHierarchyFacts &other)
    {
        for (unsigned level = 0; level < Levels; ++level) {
            accesses[level] += other.accesses[level];
            hits[level] += other.hits[level];
            tagMisses[level] += other.tagMisses[level];
            permissionUpgrades[level] += other.permissionUpgrades[level];
            mergedMisses[level] += other.mergedMisses[level];
            remoteSupplies[level] += other.remoteSupplies[level];
            latePrefetches[level] += other.latePrefetches[level];
        }
        for (unsigned i = 0; i < l2PrefetchParentLlc.size(); ++i)
            l2PrefetchParentLlc[i] += other.l2PrefetchParentLlc[i];
        for (unsigned i = 0; i < l2PrefetchParentSender.size(); ++i) {
            l2PrefetchParentSender[i] += other.l2PrefetchParentSender[i];
            l2PrefetchParentResponse[i] += other.l2PrefetchParentResponse[i];
        }
        for (unsigned i = 0; i < l1PrefetchParentLlc.size(); ++i)
            l1PrefetchParentLlc[i] += other.l1PrefetchParentLlc[i];
        for (unsigned i = 0; i < l1PrefetchParentSender.size(); ++i) {
            l1PrefetchParentSender[i] += other.l1PrefetchParentSender[i];
            l1PrefetchParentResponse[i] += other.l1PrefetchParentResponse[i];
        }
        uniqueFills += other.uniqueFills;
        rubyMemoryFetches += other.rubyMemoryFetches;
        memoryReadTransactions += other.memoryReadTransactions;
    }
};

inline constexpr uint32_t
taoTraceNativeReasonMask(TaoTraceNativeTerminalReason reason)
{
    return static_cast<uint32_t>(reason);
}

// Device service is independent of Ruby. A fragment response cannot close the
// main request; an empty closed request is not evidence of any service.
template <class Facts>
inline bool taoTraceNativeLifecycleResolved(const Facts &facts)
{
    if (facts.bypassProtocolErrors || facts.responses != facts.admissions ||
        facts.bypassResponses != facts.bypassAccepted) return false;
    const bool has_service = facts.admissions || facts.bypassAccepted;
    return has_service ? facts.issuanceClosed : facts.terminalNoRuby;
}

template <class Facts>
inline void taoTraceNativeRefreshBypassTerminal(Facts &facts)
{
    const uint32_t reason = taoTraceNativeReasonMask(
        TaoTraceNativeTerminalReason::DeviceBypassComplete);
    facts.terminalReasonMask &= ~reason;
    if (facts.issuanceClosed && !facts.admissions && facts.bypassAccepted &&
        facts.bypassResponses == facts.bypassAccepted &&
        !facts.bypassProtocolErrors) facts.terminalReasonMask |= reason;
    facts.terminalNoRuby = facts.terminalReasonMask != 0 &&
        !(facts.admissions && facts.bypassAccepted);
}

class TaoTraceRubyResponseExtension
    : public Extension<Request, TaoTraceRubyResponseExtension>
{
  public:
    uint32_t bypassAccepted = 0;
    uint32_t bypassResponses = 0;
    uint32_t bypassProtocolErrors = 0;
    uint32_t admissions = 0;
    uint32_t aliasedAdmissions = 0;
    uint32_t hierarchyRequests = 0;
    uint32_t responses = 0;
    uint32_t externalHits = 0;
    uint32_t externalMisses = 0;
    uint32_t coalesced = 0;
    // Responses supplied by the Sequencer without a request-local L1 lookup
    // or an admission-time L1/fill observation.
    uint32_t sequencerShared = 0;
    // Empty means no service observation. Fields with value zero record an
    // observed but unknown supplier or hierarchy outcome.
    TaoTraceServiceSummary serviceFacts;
    uint64_t responderMachineMask = 0;
    uint32_t responderMachineUnknown = 0;
    bool hasAdmissionTick = false;
    uint64_t firstAdmissionTick = 0;
    uint64_t lastAdmissionTick = 0;
    bool hasResponseTick = false;
    uint64_t lastResponseTick = 0;
    bool issuanceClosed = false;
    bool terminalNoRuby = false;
    uint32_t terminalReasonMask = 0;
    // Demand received Data_Stale service (data not for storage). Independent
    // attribute: it does not invalidate the v2 lookup membership.
    uint32_t staleServiced = 0;
    retired_load::Aggregate retiredMiss;
    retired_load::Result retiredAlias;
    std::shared_ptr<retired_load::PrepareService> retiredPrepareService;
    bool retiredPrepareAdmissionValid = false;
    bool retiredPrepareAdmissionNeedsFill = false;
    bool retiredAliasObserved = false;
    unsigned retiredAliasUnclassifiedCategory = 255;
    bool retiredCompletionSeen = false;
    uint64_t retiredLastCompletion = 0;
    TaoTraceNativeHierarchyFacts hierarchy;
    // Bound only at the physical device-route acceptance; clones retain the
    // identity. Aggregate split ledgers merge only equal identities.
    bool bypassIdentityKnown = false;
    uint32_t bypassContext = 0;
    uint64_t bypassSequence = 0;

    bool resolved() const { return taoTraceNativeLifecycleResolved(*this); }
    bool hasL1MissTick = false;
    Tick firstL1MissTick = 0;
    // Only the current attempt can supply the returned fragment. Preserve
    // hierarchy's lifetime counters separately for request diagnostics.
    std::array<uint8_t, TaoTraceNativeHierarchyFacts::Levels> lookup{};
    Tick forwardTick = 0;
    Tick dataReadyTick = 0;
    uint32_t completedFragments = 0;
    // Final local L1 observation for this physical request. Bits are
    // unknown, hit, tag miss, fill merge, upgrade, remote supply.
    uint8_t l1FinalMask = 0;
    // A demand load joined an existing data fill before its data was ready.
    // This is independent of the eventual fill-service outcome.
    bool fillHitBeforeReady = false;
    uint32_t serviceExpected = 0;
    bool l1ObservationMissing = false;
    bool serviceFactIdentityAmbiguous = false;

    bool l1ObservationPending() const
    {
        return admissions > responses && !lookup[0];
    }

    void
    beginLookup()
    {
        lookup = {};
        forwardTick = dataReadyTick = 0;
        completedFragments = 0;
        l1FinalMask = 0;
        fillHitBeforeReady = false;
        serviceExpected = 0;
        serviceFacts = {};
    }

    void
    observeLookup(unsigned level, TaoTraceNativeCacheOutcome outcome)
    {
        hierarchy.observe(level, outcome);
        if (level >= lookup.size()) return;
        // More than one observation without an intervening retry has
        // no unique final identity.
        if (lookup[level]) {
            lookup[level] = LookupUnknown;
            return;
        }
        using Outcome = TaoTraceNativeCacheOutcome;
        switch (outcome) {
          case Outcome::Hit: lookup[level] = LookupHit; break;
          case Outcome::TagMiss: lookup[level] = LookupMiss; break;
          case Outcome::PermissionUpgrade: lookup[level] = LookupUpgrade; break;
          case Outcome::MergedMiss: lookup[level] = LookupMerged; break;
          case Outcome::RemoteSupply: lookup[level] = LookupForwarded; break;
        }
    }

    void
    admit(bool aliased)
    {
        const uint64_t tick = uint64_t(curTick());
        // Multiple concurrent admissions of one Request cannot be associated
        // with the single current-attempt snapshot without more identities.
        serviceFactIdentityAmbiguous = admissions > responses;
        l1ObservationMissing = serviceFactIdentityAmbiguous;
        beginLookup();
        ++admissions;
        taoTraceNativeRefreshBypassTerminal(*this);
        if (aliased) ++aliasedAdmissions;
        if (!hasAdmissionTick) {
            hasAdmissionTick = true;
            firstAdmissionTick = tick;
            lastAdmissionTick = tick;
        } else {
            firstAdmissionTick = std::min(firstAdmissionTick, tick);
            lastAdmissionTick = std::max(lastAdmissionTick, tick);
        }
    }

    void
    observe(bool external_hit, bool was_coalesced, int machine)
    {
        const uint64_t tick = uint64_t(curTick());
        if (l1ObservationMissing || !lookup[0] || lookup[0] == LookupUnknown) {
            l1FinalMask = 1u;
            l1ObservationMissing = true;
        } else {
            // Keep the L1 mask layout used by the retirement reducer.
            l1FinalMask = lookup[0] == LookupMerged ? 1u << 3 :
                lookup[0] == LookupForwarded ? 1u << 5 : lookup[0];
        }
        serviceExpected = (l1FinalMask & ((1u << 2) | (1u << 3))) ? 1 : 0;
        completedFragments = 1;
        ++responses;
        if (external_hit) {
            ++externalMisses;
        } else {
            ++externalHits;
        }
        if (was_coalesced) ++coalesced;
        if (machine >= 0 && machine < 64) {
            responderMachineMask |= uint64_t(1) << unsigned(machine);
        } else {
            ++responderMachineUnknown;
        }
        hasResponseTick = true;
        lastResponseTick = std::max(lastResponseTick, tick);
    }

    void
    merge(const TaoTraceRubyResponseExtension &other)
    {
        retiredMiss.add(other.retiredMiss);
        if (other.bypassIdentityKnown) {
            if (bypassIdentityKnown &&
                (bypassContext != other.bypassContext ||
                 bypassSequence != other.bypassSequence)) ++bypassProtocolErrors;
            bypassIdentityKnown = true;
            bypassContext = other.bypassContext;
            bypassSequence = other.bypassSequence;
        }
        bypassAccepted += other.bypassAccepted;
        bypassResponses += other.bypassResponses;
        bypassProtocolErrors += other.bypassProtocolErrors;
        admissions += other.admissions;
        aliasedAdmissions += other.aliasedAdmissions;
        hierarchyRequests += other.hierarchyRequests;
        responses += other.responses;
        externalHits += other.externalHits;
        externalMisses += other.externalMisses;
        coalesced += other.coalesced;
        sequencerShared += other.sequencerShared;
        l1ObservationMissing |= other.l1ObservationMissing ||
                                other.l1ObservationPending();
        serviceFactIdentityAmbiguous |= other.serviceFactIdentityAmbiguous;
        l1FinalMask |= other.l1FinalMask;
        fillHitBeforeReady |= other.fillHitBeforeReady;
        serviceExpected += other.serviceExpected;
        completedFragments += other.completedFragments;
        serviceFacts.merge(other.serviceFacts);
        responderMachineMask |= other.responderMachineMask;
        responderMachineUnknown += other.responderMachineUnknown;
        if (other.hasAdmissionTick) {
            if (!hasAdmissionTick) {
                hasAdmissionTick = true;
                firstAdmissionTick = other.firstAdmissionTick;
                lastAdmissionTick = other.lastAdmissionTick;
            } else {
                firstAdmissionTick = std::min(
                    firstAdmissionTick, other.firstAdmissionTick);
                lastAdmissionTick = std::max(
                    lastAdmissionTick, other.lastAdmissionTick);
            }
        }
        if (other.hasResponseTick) {
            hasResponseTick = true;
            lastResponseTick = std::max(
                lastResponseTick, other.lastResponseTick);
        }
        issuanceClosed = issuanceClosed || other.issuanceClosed;
        terminalNoRuby = terminalNoRuby || other.terminalNoRuby;
        terminalReasonMask |= other.terminalReasonMask;
        staleServiced += other.staleServiced;
        hierarchy.merge(other.hierarchy);
        taoTraceNativeRefreshBypassTerminal(*this);
    }

    std::unique_ptr<ExtensionBase>
    clone() const override
    {
        return std::make_unique<TaoTraceRubyResponseExtension>(*this);
    }
};

/**
 * Measurement-only join table for O3 request lifecycle facts.
 *
 * Ruby sees a Request before retirement, while TaoTrace decides at commit
 * whether the UOP belongs to the measured population.  Keeping this table
 * outside the functional trace lets the two observers join by
 * (ContextID, InstSeqNum) without changing timing or FST contents.  Tracking
 * is enabled only during the measurement interval and disabled per context
 * at its exact target boundary.  Existing identities remain live after that
 * boundary so committed stores can finish draining.
 */
class TaoTraceNativeAccessRegistry
{
  public:
    struct Snapshot
    {
        retired_load::Aggregate retiredMiss;
        uint64_t retiredIncompleteCompletions = 0, retiredFailedRequest = 0;
        uint64_t retiredFailedAddress = 0;
        unsigned retiredMissingLevels = 0;
        unsigned retiredFailedAliasCategory = 255;
        unsigned retiredFailedPrepareStatus = 255;
        unsigned retiredFailedPrepareInvalidation = 0;
        std::array<retired_load::Level,3> retiredFailedLevels{};
        struct Attempt {
            uint64_t id = 0;
            uint32_t completions = 0;
            bool coalesced = false, resident = false;
            TaoTraceNativeHierarchyFacts hierarchy;
            uint32_t parentCount[2] = {};
            int parentOutcome[2] = {-1, -1};
        };
        // Observer storage is bounded independently of workload/window size.
        std::vector<Attempt> attempts;
        bool attemptOverflow = false;
        Attempt *attempt(uint64_t id, bool create = false) {
            for (auto &a : attempts) if (id && a.id == id) return &a;
            if (!create) return nullptr;
            if (attempts.size() >= 16) { attemptOverflow = true; return nullptr; }
            attempts.emplace_back();
            attempts.back().id = id;
            return &attempts.back();
        }
        bool found = false;
        bool committed = false;
        bool squashed = false;
        uint32_t bypassAccepted = 0;
        uint32_t bypassResponses = 0;
        uint32_t bypassProtocolErrors = 0;
        uint32_t admissions = 0;
        uint32_t aliasedAdmissions = 0;
        uint32_t hierarchyRequests = 0;
        // Saturated uniqueness checks for the observer-only parent witness.
        // A context/sequence can contain several physical fragments/attempts.
        uint32_t hierarchyAttemptCount = 0;
        uint64_t hierarchyAttempt = 0;
        uint32_t hierarchyCompletionCount = 0;
        uint64_t hierarchyCompletionAttempt = 0;
        uint32_t l2ParentWitnessCount = 0;
        uint64_t l2ParentWitnessAttempt = 0;
        int l2ParentSenderId = -1;
        // Independent L1D-begun chain; its follower attempt is the demand
        // that merged into the outstanding L0 prefetch TBE.
        uint32_t l1ParentWitnessCount = 0;
        uint64_t l1ParentWitnessAttempt = 0;
        int l1ParentSenderId = -1;
        uint32_t responses = 0;
        uint32_t externalHits = 0;
        uint32_t externalMisses = 0;
        uint32_t coalesced = 0;
        uint32_t sequencerShared = 0;
        TaoTraceServiceSummary serviceFacts;
        bool l1ObservationMissing = false;
        bool serviceFactIdentityAmbiguous = false;
        uint8_t l1FinalMask = 0;
        uint32_t serviceExpected = 0;
        uint64_t responderMachineMask = 0;
        uint32_t responderMachineUnknown = 0;
        bool hasAdmissionTick = false;
        uint64_t firstAdmissionTick = 0;
        uint64_t lastAdmissionTick = 0;
        bool hasResponseTick = false;
        uint64_t lastResponseTick = 0;
        bool issuanceClosed = false;
        bool terminalNoRuby = false;
        uint32_t terminalReasonMask = 0;
        uint32_t staleServiced = 0;
        // Bitmask of TaoTraceParentReject values; chain 0 = L1D-begun (G0),
        // chain 1 = private-L2-begun (G1).  Any set bit forbids the
        // see-parent estimated membership for that chain.
        uint8_t l1ParentRejectMask = 0;
        uint8_t l2ParentRejectMask = 0;
        TaoTraceNativeHierarchyFacts hierarchy;

        bool
        resolved() const
        {
            return found && taoTraceNativeLifecycleResolved(*this);
        }

        // Squash abandons the unissued tail of a split request, so normal
        // main issuance closure may never occur. This is storage reclamation
        // only, never a terminal/scored lifecycle. Keep all accepted service
        // and its already-enqueued SLICC L1 callback alive until they drain.
        bool
        abandonedServiceDrained() const
        {
            return found && squashed && !bypassProtocolErrors &&
                responses == admissions && bypassResponses == bypassAccepted &&
                hierarchy.accesses[0] == hierarchyRequests;
        }
    };

    static void
    prepareContext(uint32_t context_id)
    {
        records_.erase(context_id);
        enabled_contexts_.erase(context_id);
        pretracking_contexts_.insert(context_id);
    }

    static void
    enableContext(uint32_t context_id)
    {
        // Keep the finite set of requests still in flight or resident in the
        // ROB at the warmup/measurement boundary. Premeasurement retirement
        // removes older identities, so retaining this map does not import the
        // warmup population into the measured window.
        pretracking_contexts_.erase(context_id);
        enabled_contexts_.insert(context_id);
    }

    static void
    disableContext(uint32_t context_id)
    {
        enabled_contexts_.erase(context_id);
        pretracking_contexts_.erase(context_id);
    }

    static void enableRetirementContext(uint32_t context_id)
    {
        retirement_contexts_.insert(context_id);
    }

    static bool retirementObservationActive()
    {
        return !retirement_contexts_.empty() || !enabled_contexts_.empty() ||
               !pretracking_contexts_.empty();
    }

    static void disableRetirementContext(uint32_t context_id)
    {
        retirement_contexts_.erase(context_id);
        if (!traceOwnsContext(context_id)) records_.erase(context_id);
    }

    // Marker counters read before the commit probes. TaoTrace may retain a
    // retired store until its response, so only the standalone marker owner
    // releases identities here.
    static void releaseRetired(uint32_t context_id, uint64_t seq_num,
                               bool pending_store = false)
    {
        if (traceOwnsContext(context_id)) return;
        const auto context = records_.find(context_id);
        if (context == records_.end()) {
            // Stores may enter Ruby only after retirement. Retain that exact
            // identity so their later response can release the marker record.
            if (pending_store) noteCommitted(context_id, seq_num);
            return;
        }
        const auto entry = context->second.find(seq_num);
        if (entry == context->second.end()) {
            if (pending_store) noteCommitted(context_id, seq_num);
            return;
        }
        if (entry->second.resolved()) erase(context_id, seq_num);
        else noteCommitted(context_id, seq_num);
    }

    static void
    noteBypassAccepted(const RequestPtr &req)
    {
        uint32_t context = 0;
        uint64_t sequence = 0;
        if (!identity(req, context, sequence)) return;
        auto extension = ensureExtension(req);
        const auto observed = snapshot(context, sequence);
        const bool invalid = extension->bypassAccepted != 0 ||
            extension->bypassResponses != 0 || extension->issuanceClosed ||
            observed.issuanceClosed;
        if (invalid) ++extension->bypassProtocolErrors;
        else {
            extension->bypassIdentityKnown = true;
            extension->bypassContext = context;
            extension->bypassSequence = sequence;
            ++extension->bypassAccepted;
        }
        taoTraceNativeRefreshBypassTerminal(*extension);
        if (!shouldAdmit(context, sequence)) return;
        auto &facts = records_[context][sequence];
        facts.found = true;
        if (invalid) ++facts.bypassProtocolErrors;
        else ++facts.bypassAccepted;
        taoTraceNativeRefreshBypassTerminal(facts);
    }

    static void
    noteBypassResponse(const RequestPtr &req)
    {
        uint32_t context = 0;
        uint64_t sequence = 0;
        if (!identity(req, context, sequence)) return;
        auto extension = ensureExtension(req);
        const bool invalid = !extension->bypassIdentityKnown ||
            extension->bypassContext != context ||
            extension->bypassSequence != sequence ||
            extension->bypassAccepted != 1 || extension->bypassResponses != 0;
        if (invalid) ++extension->bypassProtocolErrors;
        else {
            ++extension->bypassResponses;
            retired_load::Result result;
            result.service = retired_load::Service::Device;
            result = retired_load::convert(result);
            extension->retiredMiss.add(result);
            mutate(req, [result](Snapshot &facts) { facts.retiredMiss.add(result); });
        }
        taoTraceNativeRefreshBypassTerminal(*extension);
        if (!shouldTrack(context, sequence)) return;
        auto &facts = records_[context][sequence];
        facts.found = true;
        if (invalid) ++facts.bypassProtocolErrors;
        else ++facts.bypassResponses;
        taoTraceNativeRefreshBypassTerminal(facts);
        if (facts.abandonedServiceDrained() ||
            (facts.committed && retirement_contexts_.count(context) &&
             !traceOwnsContext(context) && facts.resolved())) {
            erase(context, sequence);
        }
    }

    static void
    noteAdmission(const RequestPtr &req, bool aliased)
    {
        auto extension = ensureExtension(req);
        if (extension) extension->admit(aliased);
        uint32_t context_id = 0;
        uint64_t seq_num = 0;
        if (!identity(req, context_id, seq_num) ||
            !shouldAdmit(context_id, seq_num)) {
            return;
        }
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        // A new admission after a completed service may be a replay or a
        // delayed split fragment. The instruction-scoped trace cannot tell.
        if (facts.admissions)
            facts.serviceFactIdentityAmbiguous = true;
        const uint64_t tick = uint64_t(curTick());
        ++facts.admissions;
        if (facts.admissions>1) facts.retiredMiss.estimated_mask |= 7;
        taoTraceNativeRefreshBypassTerminal(facts);
        if (aliased) ++facts.aliasedAdmissions;
        if (!facts.hasAdmissionTick) {
            facts.hasAdmissionTick = true;
            facts.firstAdmissionTick = tick;
            facts.lastAdmissionTick = tick;
        } else {
            facts.firstAdmissionTick = std::min(
                facts.firstAdmissionTick, tick);
            facts.lastAdmissionTick = std::max(
                facts.lastAdmissionTick, tick);
        }
    }

    static void
    noteResponse(const RequestPtr &req, bool external_hit,
                 bool was_coalesced, int machine)
    {
        auto extension = ensureExtension(req);
        if (extension) {
            extension->observe(external_hit, was_coalesced, machine);
            // Exclusive reads can complete via the store callback with
            // lookup facts but no ordinary read-fill supplier. Retain
            // their own lookups and keep the supplier gap independent.
            if (!extension->serviceFacts.count &&
                (extension->serviceExpected || extension->lookup[1] ||
                 extension->lookup[2])) {
                const bool follower = extension->lookup[0] == LookupMerged &&
                    !extension->lookup[1] && !extension->lookup[2];
                noteServiceSource(req, 0, 0, 0, follower);
            }
        }
        uint32_t context_id = 0;
        uint64_t seq_num = 0;
        if (!identity(req, context_id, seq_num) ||
            !shouldTrack(context_id, seq_num)) {
            return;
        }
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        if (extension && extension->l1ObservationMissing)
            facts.l1ObservationMissing = true;
        if (extension) {
            facts.l1FinalMask |= extension->l1FinalMask;
            facts.serviceExpected += extension->serviceExpected;
        }
        const uint64_t tick = uint64_t(curTick());
        ++facts.responses;
        if (external_hit) {
            ++facts.externalMisses;
        } else {
            ++facts.externalHits;
        }
        if (was_coalesced) ++facts.coalesced;
        if (machine >= 0 && machine < 64) {
            facts.responderMachineMask |= uint64_t(1) << unsigned(machine);
        } else {
            ++facts.responderMachineUnknown;
        }
        facts.hasResponseTick = true;
        facts.lastResponseTick = std::max(facts.lastResponseTick, tick);
        if (facts.abandonedServiceDrained() ||
            (facts.committed && retirement_contexts_.count(context_id) &&
             !traceOwnsContext(context_id) && facts.resolved())) {
            erase(context_id, seq_num);
        }
    }

    static void
    noteServiceSource(const RequestPtr &req, unsigned source,
                      unsigned l2_outcome, unsigned l3_outcome,
                      bool follower = false, bool clean_owner_hit = false)
    {
        // Invalid protocol metadata is conservative rather than being
        // interpreted as a new physical supplier or cache outcome.
        auto extension = ensureExtension(req);
        if (!extension) return;
        if (extension->serviceFacts.count) {
            // A second completion on the same Request cannot be attributed
            // safely to the earlier service without an attempt identity.
            // Retain one explicit unknown rather than preserving stale data
            // or manufacturing another completed fragment.  The registry is
            // instruction-scoped, so conservatively invalidate its collected
            // service facts too; its fragment identity is not available here.
            extension->serviceFacts.invalidate();
            mutate(req, [](Snapshot &facts) {
                facts.serviceFacts.invalidate();
            });
            return;
        }
        const bool ambiguous = extension->serviceFactIdentityAmbiguous;
        uint8_t own_l2 = extension->lookup[1];
        uint8_t own_l3 = extension->lookup[2];
        if (ambiguous) {
            own_l2 = own_l3 = LookupUnknown;
        } else if (follower) {
            own_l2 = own_l3 = LookupSkipped;
        } else {
            if (!own_l2) own_l2 = LookupUnknown;
            if (!own_l3) {
                const bool skipped = own_l2 == LookupHit ||
                    own_l2 == LookupMerged ||
                    l3_outcome == unsigned(TaoTraceServiceOutcome::NotAccessed);
                own_l3 = skipped ? LookupSkipped : LookupUnknown;
            }
            // A home TBE merge and a failed peer probe can both end
            // with an independent read receiving memory data. Preserve
            // how it entered the home along with that final miss.
            if ((own_l3 == LookupMerged || own_l3 == LookupForwarded) &&
                source == unsigned(TaoTraceServiceSource::Memory) &&
                l3_outcome == unsigned(TaoTraceServiceOutcome::Miss)) {
                own_l3 |= LookupMiss;
            }
        }
        extension->dataReadyTick = curTick();
        const bool valid_source = !ambiguous &&
            source <= unsigned(TaoTraceServiceSource::DirtyPeer);
        const TaoTraceServiceFact fact{
            uint8_t(valid_source ? source : 0),
            uint8_t(!ambiguous && l2_outcome <= 3 ? l2_outcome : 0),
            uint8_t(!ambiguous && l3_outcome <= 3 ? l3_outcome : 0), follower,
            own_l2, own_l3, clean_owner_hit};
        extension->serviceFacts.add(fact);
        mutate(req, [fact](Snapshot &facts) {
            facts.serviceFacts.add(fact);
        });
    }

    static void
    noteSequencerShared(const RequestPtr &req)
    {
        auto extension = ensureExtension(req);
        if (extension)
            ++extension->sequencerShared;
        mutate(req, [](Snapshot &facts) {
            ++facts.sequencerShared;
        });
    }

    static void
    noteHierarchyRequest(const RequestPtr &req)
    {
        auto extension = ensureExtension(req);
        if (extension) ++extension->hierarchyRequests;
        mutate(req, [](Snapshot &facts) { ++facts.hierarchyRequests; });
    }

    static void
    noteHierarchyAttempt(const RequestPtr &req, uint64_t attempt,
                         uint64_t replaced = 0)
    {
        uint8_t previous_miss = 0;
        if (replaced && replaced != attempt) {
            auto old = retiredCurrent_.find(replaced);
            if (old != retiredCurrent_.end()) {
                ++retired_load::lifecycleDiagnostics().replaced;
                if (old->second.request.lock() == req && old->second.result)
                    previous_miss = old->second.result->sticky_miss |
                                    old->second.result->miss_mask;
                old->second.consumed = true;
                if (!old->second.retained) {
                    retiredCurrent_.erase(old);
                    --retired_load::lifecycleDiagnostics().live;
                }
            }
        }
        if (attempt && req && retirementObservationActive()) {
            if (!retiredCurrent_.count(attempt) && retiredCurrent_.size()>=65536)
                throw std::runtime_error("SPR current Request/TBE observer capacity exhausted");
            auto inserted = retiredCurrent_.try_emplace(attempt);
            auto &current = inserted.first->second;
            if (inserted.second) {
                auto &d=retired_load::lifecycleDiagnostics();
                ++d.created; ++d.live; d.peak=std::max(d.peak,d.live);
            }
            current.request = req;
            if (!current.result) current.result =
                std::make_shared<retired_load::Result>();
            if (replaced) {
                current.result->sticky_miss |= previous_miss;
                current.result->retried = true;
            }
        }
        mutate(req, [attempt](Snapshot &facts) {
            if (auto *a = facts.attempt(attempt, true)) {
                if (!attempt) facts.attemptOverflow = true;
                (void)a;
            }
            if (facts.hierarchyAttemptCount < 2) ++facts.hierarchyAttemptCount;
            if (facts.hierarchyAttemptCount == 1) facts.hierarchyAttempt = attempt;
        });
    }

    static void
    noteHierarchyCompletion(const RequestPtr &req, uint64_t attempt,
                            bool coalesced = false, bool resident = false)
    {
        if (req && retirementObservationActive()) {
            auto extension = ensureExtension(req);
            // Idempotent current Request completion, without a history set.
            const bool repeated=extension->retiredCompletionSeen &&
                extension->retiredLastCompletion==attempt;
            if (!repeated) {
                extension->retiredCompletionSeen=true;
                extension->retiredLastCompletion=attempt;
                retired_load::Result result;
                unsigned prepare_status=255;
                unsigned prepare_invalidation=0;
                auto entry = retiredCurrent_.find(attempt);
                if (entry != retiredCurrent_.end() && !entry->second.consumed) {
                    auto &current = entry->second;
                    result = *current.result;
                    if (current.lower) {
                        result.level[2] = current.lower->level[2];
                        result.multiple_consumers |= current.lower->multiple_consumers;
                    }
                    result.stale = extension->staleServiced != 0;
                    result = retired_load::convert(result);
                    current.consumed = true;
                    ++retired_load::lifecycleDiagnostics().completed;
                    if (!current.retained) {
                        retiredCurrent_.erase(entry);
                        --retired_load::lifecycleDiagnostics().live;
                    }
                } else if (!attempt && coalesced && extension->retiredPrepareService) {
                    const auto &service=*extension->retiredPrepareService;
                    prepare_status=(service.dataComplete ? 1u : 0u) |
                        (service.invalidated ? 2u : 0u) | (service.tbeLive ? 4u : 0u) |
                        (service.invalidatedBeforeData ? 8u : 0u) |
                        (service.invalidatedAfterData ? 16u : 0u) |
                        (service.replaced ? 32u : 0u);
                    prepare_invalidation=service.invalidationSources;
                    result = extension->retiredPrepareService->completedResult(
                        extension->retiredPrepareAdmissionValid,
                        extension->retiredPrepareAdmissionNeedsFill);
                    extension->retiredPrepareService.reset();
                } else if (!attempt && coalesced && extension->retiredAliasObserved) {
                    result = retired_load::convert(extension->retiredAlias);
                } else {
                    // A shared response alone proves neither a resident
                    // admission nor a nonresident FB merge. Require the
                    // controller's actual admission-state observation.
                    result = retired_load::convert(result);
                }
                result.stale |= extension->staleServiced != 0;
                // Full forwarding supersedes earlier discarded Ruby attempts,
                // which still close their observer service lifetime above.
                if (!(extension->terminalReasonMask & taoTraceNativeReasonMask(
                        TaoTraceNativeTerminalReason::StoreForward))) {
                    extension->retiredMiss.add(result);
                    const unsigned alias_category=extension->retiredAliasUnclassifiedCategory;
                    mutate(req, [result, attempt, req, alias_category, prepare_status, prepare_invalidation](Snapshot &facts) {
                        if (facts.terminalReasonMask & taoTraceNativeReasonMask(
                                TaoTraceNativeTerminalReason::StoreForward)) return;
                        facts.retiredMiss.add(result);
                        if (facts.admissions>1) {
                            facts.retiredMiss.estimated_mask |= 7;
                            facts.retiredMiss.path_mask |= 1u << 13;
                        }
                        if (!result.ready) {
                            ++facts.retiredIncompleteCompletions;
                            if (!facts.retiredMissingLevels) {
                                facts.retiredFailedRequest=attempt;
                                facts.retiredFailedAddress=req->hasPaddr() ? req->getPaddr() : 0;
                                facts.retiredMissingLevels=7 & ~result.known_mask;
                                facts.retiredFailedLevels=result.level;
                                facts.retiredFailedAliasCategory=alias_category;
                                facts.retiredFailedPrepareStatus=prepare_status;
                                facts.retiredFailedPrepareInvalidation=prepare_invalidation;
                            }
                        }
                    });
                }
            }
        }
        mutate(req, [attempt, coalesced, resident](Snapshot &facts) {
            auto *a = facts.attempt(attempt, coalesced && !attempt);
            if (a) {
                ++a->completions;
                a->coalesced = coalesced;
                a->resident = resident;
            } else facts.attemptOverflow = true;
            if (facts.hierarchyCompletionCount < 2) ++facts.hierarchyCompletionCount;
            if (facts.hierarchyCompletionCount == 1)
                facts.hierarchyCompletionAttempt = attempt;
        });
    }

    // Only live Request/TBE objects are indexed. No completed attempt history
    // is queried by the primary event path.
    static void retiredLookup(uint64_t id, unsigned level, unsigned outcome)
    {
        auto found = retiredCurrent_.find(id);
        if (found == retiredCurrent_.end() || outcome > 4) {
            if (id && found == retiredCurrent_.end()) ++retired_load::lifecycleDiagnostics().late_lookup;
            return;
        }
        constexpr retired_load::Level values[] = {
            retired_load::Level::Resident, retired_load::Level::Miss,
            retired_load::Level::Permission, retired_load::Level::PendingFill,
            retired_load::Level::Remote};
        retired_load::lookup(*found->second.result, level, values[outcome]);
    }

    static void retiredAliasAdmission(const RequestPtr &req, unsigned outcome)
    {
        if (!req || !retirementObservationActive() || outcome > 2) return;
        auto extension = ensureExtension(req);
        extension->retiredPrepareService.reset();
        extension->retiredPrepareAdmissionValid=false;
        extension->retiredPrepareAdmissionNeedsFill=false;
        extension->retiredAliasObserved = true;
        extension->retiredAlias.level[0] = outcome ?
            retired_load::Level::PendingFill : retired_load::Level::Resident;
        if (outcome) {
            extension->retiredAlias.service = outcome == 2 ?
                retired_load::Service::PrefetchFollower : retired_load::Service::DemandFollower;
            extension->retiredAlias.supply = retired_load::Supply::FillBuffer;
        }
    }

    static void retiredAliasUnclassified(const RequestPtr &req, unsigned category)
    {
        if (req && retirementObservationActive() && category < 8) {
            ++retired_load::lifecycleDiagnostics().unclassified_alias[category];
            ensureExtension(req)->retiredAliasUnclassifiedCategory=category;
        }
    }

    static void retiredAliasRmwAdmission(const RequestPtr &req, unsigned outcome)
    {
        retiredAliasAdmission(req,outcome);
        if (req && retirementObservationActive() && outcome==0)
            ensureExtension(req)->retiredAlias.level[0]=retired_load::Level::Permission;
    }

    static uint64_t retiredPrepareBegin(int core,uint64_t line,bool pendingFill)
    {
        if (!retirementObservationActive()) return 0;
        return retired_load::prepareServices().begin(core,line,pendingFill);
    }
    static void retiredPrepareFollow(const RequestPtr &req,int core,uint64_t line)
    {
        if (!req || !retirementObservationActive()) return;
        auto extension=ensureExtension(req);
        extension->retiredAliasObserved=false;
        extension->retiredAlias={};
        extension->retiredPrepareService = retired_load::prepareServices().follow(core,line);
        const auto &service=extension->retiredPrepareService;
        // SP_IE acknowledged an invalidation before this follower joined.
        // Only a later data write by this live generation can complete it.
        extension->retiredPrepareAdmissionNeedsFill=service && !service->pendingFill &&
            service->invalidated && !service->dataComplete && !service->replaced &&
            service->invalidationSources==(1u<<1);
        extension->retiredPrepareAdmissionValid=extension->retiredPrepareService &&
            (extension->retiredPrepareService->pendingFill ||
             !extension->retiredPrepareService->invalidated ||
             extension->retiredPrepareAdmissionNeedsFill);
    }
    static void retiredPrepareData(uint64_t generation)
    { if (generation) retired_load::prepareServices().data(generation); }
    static void retiredPrepareClose(uint64_t generation)
    { if (generation) retired_load::prepareServices().close(generation); }
    static void retiredPrepareInvalidate(int core,uint64_t line,unsigned reason=0)
    { retired_load::prepareServices().invalidate(core,line,reason); }
    static size_t retiredPrepareLive()
    { return retired_load::prepareServices().live(); }

    static void retiredMarkPrepareLeader(uint64_t id,uint64_t generation)
    {
        auto leader=retiredCurrent_.find(id);
        if (leader==retiredCurrent_.end()) return;
        const auto service=retired_load::prepareServices().tbe(generation);
        if (service && service->pendingFill) return;
        auto &result=*leader->second.result;
        result.preparePermissionGuard=true;
        result.level[0]=service && !service->invalidated ?
            retired_load::Level::Permission : retired_load::Level::Undecided;
    }

    // Borrow only the current live leader of this Sequencer line callback.
    // A shared pointer keeps its observed lookup alive across leader retirement.
    static std::shared_ptr<retired_load::Result> retiredBorrowService(uint64_t id)
    {
        const auto it=retiredCurrent_.find(id);
        return it!=retiredCurrent_.end() && !it->second.consumed ? it->second.result : nullptr;
    }
    static void retiredRebindPrepareFollower(const RequestPtr &req,
        const std::shared_ptr<retired_load::Result> &leader,bool dataWitness)
    {
        if (!req || !leader) return;
        auto extension=req->getExtension<TaoTraceRubyResponseExtension>();
        if (!extension || !extension->retiredPrepareService ||
            extension->retiredPrepareService->completedResult(
                extension->retiredPrepareAdmissionValid,
                extension->retiredPrepareAdmissionNeedsFill).ready) return;
        using namespace retired_load;
        Result rebound;
        const auto level=leader->level[0];
        const bool dataMiss=level==Level::Miss || level==Level::PendingFill;
        if (dataMiss && dataWitness) {
            rebound.level[0]=Level::PendingFill;
            rebound.service=Service::DemandFollower;
        } else if (!dataMiss && (level==Level::Resident || level==Level::Permission)) {
            // Current line's observed resident/permission service, not the
            // abandoned prepare generation or the leader's lower-level bits.
            rebound.level[0]=Level::Permission;
        } else return;
        extension->retiredPrepareService.reset();
        extension->retiredPrepareAdmissionValid=false;
        extension->retiredPrepareAdmissionNeedsFill=false;
        extension->retiredAlias=rebound;
        extension->retiredAliasObserved=true;
    }

    static void retiredRetain(uint64_t id)
    {
        auto found = retiredCurrent_.find(id);
        if (found != retiredCurrent_.end() && !found->second.retained) {
            found->second.retained = true;
            ++retired_load::lifecycleDiagnostics().retained;
        }
    }

    static void retiredRelease(uint64_t id)
    {
        auto found = retiredCurrent_.find(id);
        if (found == retiredCurrent_.end()) return;
        if (found->second.retained) ++retired_load::lifecycleDiagnostics().released;
        found->second.retained = false;
        if (found->second.consumed) {
            retiredCurrent_.erase(found);
            --retired_load::lifecycleDiagnostics().live;
        }
    }

    static void retiredFollow(uint64_t id, uint64_t parent)
    {
        auto child = retiredCurrent_.find(id), service = retiredCurrent_.find(parent);
        if (child == retiredCurrent_.end() || service == retiredCurrent_.end()) return;
        child->second.lower = service->second.result;
        if (service->second.result.use_count()>2)
            service->second.result->multiple_consumers=true;
        child->second.result->service = retired_load::Service::DemandFollower;
    }

    static void retiredPrefetchBegin(uint64_t generation)
    {
        if (generation && !retiredPrefetch_.count(generation) && retiredPrefetch_.size()>=65536)
            throw std::runtime_error("SPR current prefetch TBE observer capacity exhausted");
        if (generation) retiredPrefetch_[generation] =
            std::make_shared<retired_load::Result>();
    }
    static void retiredPrefetchLookup(uint64_t generation, unsigned outcome)
    {
        auto found = retiredPrefetch_.find(generation);
        if (found == retiredPrefetch_.end() || outcome > 4) return;
        constexpr retired_load::Level values[] = {
            retired_load::Level::Resident, retired_load::Level::Miss,
            retired_load::Level::Permission, retired_load::Level::PendingFill,
            retired_load::Level::Remote};
        retired_load::lookup(*found->second, 2, values[outcome]);
    }
    static void retiredPrefetchFollow(uint64_t id, uint64_t generation)
    {
        auto child = retiredCurrent_.find(id);
        auto parent = retiredPrefetch_.find(generation);
        if (child == retiredCurrent_.end() || parent == retiredPrefetch_.end()) return;
        child->second.lower = parent->second;
        if (parent->second.use_count()>2) parent->second->multiple_consumers=true;
        child->second.result->service = retired_load::Service::PrefetchFollower;
    }
    static void retiredPrefetchFinish(uint64_t generation)
    {
        retiredPrefetch_.erase(generation);
    }

    static void
    noteHierarchy(uint32_t context_id, uint64_t seq_num, unsigned level,
                  TaoTraceNativeCacheOutcome outcome)
    {
        mutate(context_id, seq_num, [level, outcome](Snapshot &facts) {
            facts.hierarchy.observe(level, outcome);
        });
    }

    static void
    noteFillHitBeforeReady(const RequestPtr &req)
    {
        auto extension = ensureExtension(req);
        if (extension && !extension->serviceFactIdentityAmbiguous)
            extension->fillHitBeforeReady = true;
    }

    // Used when the Sequencer directly observes a request-local cache/FB
    // outcome. Do not transfer the initiating request's lower-level facts.
    static void
    noteHierarchy(const RequestPtr &req, unsigned level,
                  TaoTraceNativeCacheOutcome outcome)
    {
        if (req) {
            if (const auto demand = req->getExtension<DemandMissObservation>())
                demand->observe(level, outcome == TaoTraceNativeCacheOutcome::TagMiss ||
                    outcome == TaoTraceNativeCacheOutcome::MergedMiss ||
                    outcome == TaoTraceNativeCacheOutcome::RemoteSupply);
        }
        auto extension = ensureExtension(req);
        if (extension) {
            extension->observeLookup(level, outcome);
            if (level == 0 && outcome == TaoTraceNativeCacheOutcome::TagMiss &&
                !extension->hasL1MissTick) {
                extension->hasL1MissTick = true;
                extension->firstL1MissTick = curTick();
            }
        }
        mutate(req, [level, outcome](Snapshot &facts) {
            facts.hierarchy.observe(level, outcome);
        });
    }

    static void
    noteAttemptHierarchy(uint32_t context_id, uint64_t seq_num,
                         uint64_t attempt, unsigned level,
                         TaoTraceNativeCacheOutcome outcome)
    {
        mutate(context_id, seq_num, [attempt, level, outcome](Snapshot &facts) {
            if (auto *a = facts.attempt(attempt))
                a->hierarchy.observe(level, outcome);
            else facts.attemptOverflow = true;
        });
    }

    static void
    noteLatePrefetch(uint32_t context_id, uint64_t seq_num, unsigned level)
    {
        if (level >= TaoTraceNativeHierarchyFacts::Levels) return;
        mutate(context_id, seq_num, [level](Snapshot &facts) {
            ++facts.hierarchy.latePrefetches[level];
        });
    }

    // Data_Stale service: the demand completed but the delivered data was
    // not cached (line invalidated in flight).  Lifecycle stays resolved; the
    // membership engine is required to fail it closed.
    static void
    noteStaleServiced(const RequestPtr &req)
    {
        auto extension = ensureExtension(req);
        if (extension) ++extension->staleServiced;
        mutate(req, [](Snapshot &facts) { ++facts.staleServiced; });
    }

    // Oracle generation rejection for an attached demand follower.  chain:
    // 0 = L1D-begun (G0), 1 = private-L2-begun (G1).  The parent outcome may
    // never be inherited once any reject bit is set.
    static void
    notePrefetchParentRejected(uint32_t context_id, uint64_t seq_num,
                               unsigned chain, uint8_t mask)
    {
        if (!mask) return;
        mutate(context_id, seq_num, [chain, mask](Snapshot &facts) {
            if (chain == 0) facts.l1ParentRejectMask |= mask;
            else if (chain == 1) facts.l2ParentRejectMask |= mask;
        });
    }

    static void
    noteL2PrefetchParentLlc(uint32_t context_id, uint64_t seq_num,
                            uint64_t attempt, unsigned outcome,
                            int sender_kind, int sender_id, int response_kind)
    {
        if (!attempt || outcome >= 5) return;
        if (sender_kind < 1 || sender_kind > 2 || sender_id < 0) {
            sender_kind = 0;
            sender_id = -1;
        }
        if (response_kind < 1 || response_kind > 2) response_kind = 0;
        mutate(context_id, seq_num, [attempt, outcome, sender_kind, sender_id, response_kind](Snapshot &facts) {
            if (auto *a = facts.attempt(attempt)) {
                ++a->parentCount[1];
                a->parentOutcome[1] = sender_kind && response_kind ? int(outcome) : -1;
            } else facts.attemptOverflow = true;
            if (facts.l2ParentWitnessCount < 2) ++facts.l2ParentWitnessCount;
            if (facts.l2ParentWitnessCount == 1) {
                facts.l2ParentWitnessAttempt = attempt;
                facts.l2ParentSenderId = sender_id;
            }
            ++facts.hierarchy.l2PrefetchParentLlc[outcome];
            ++facts.hierarchy.l2PrefetchParentSender[unsigned(sender_kind)];
            ++facts.hierarchy.l2PrefetchParentResponse[unsigned(response_kind)];
        });
    }

    static void
    noteL1PrefetchParentLlc(uint32_t context_id, uint64_t seq_num,
                            uint64_t attempt, unsigned outcome,
                            int sender_kind, int sender_id, int response_kind)
    {
        if (!attempt || outcome >= 5) return;
        if (sender_kind < 1 || sender_kind > 2 || sender_id < 0) {
            sender_kind = 0;
            sender_id = -1;
        }
        if (response_kind < 1 || response_kind > 2) response_kind = 0;
        mutate(context_id, seq_num, [attempt, outcome, sender_kind, sender_id,
                                      response_kind](Snapshot &facts) {
            if (auto *a = facts.attempt(attempt)) {
                ++a->parentCount[0];
                a->parentOutcome[0] = sender_kind && response_kind ? int(outcome) : -1;
            } else facts.attemptOverflow = true;
            if (facts.l1ParentWitnessCount < 2) ++facts.l1ParentWitnessCount;
            if (facts.l1ParentWitnessCount == 1) {
                facts.l1ParentWitnessAttempt = attempt;
                facts.l1ParentSenderId = sender_id;
            }
            ++facts.hierarchy.l1PrefetchParentLlc[outcome];
            ++facts.hierarchy.l1PrefetchParentSender[unsigned(sender_kind)];
            ++facts.hierarchy.l1PrefetchParentResponse[unsigned(response_kind)];
        });
    }

    static void
    noteUniqueFill(uint32_t context_id, uint64_t seq_num)
    {
        mutate(context_id, seq_num, [](Snapshot &facts) {
            ++facts.hierarchy.uniqueFills;
        });
    }

    static void
    noteRubyMemoryFetch(uint32_t context_id, uint64_t seq_num)
    {
        mutate(context_id, seq_num, [](Snapshot &facts) {
            ++facts.hierarchy.rubyMemoryFetches;
        });
    }

    static void
    noteMemoryReadTransaction(uint32_t context_id, uint64_t seq_num)
    {
        mutate(context_id, seq_num, [](Snapshot &facts) {
            ++facts.hierarchy.memoryReadTransactions;
        });
    }

    static void
    noteIssuanceClosed(const RequestPtr &req)
    {
        auto extension = ensureExtension(req);
        if (extension) {
            extension->issuanceClosed = true;
            taoTraceNativeRefreshBypassTerminal(*extension);
        }
        mutate(req, [](Snapshot &facts) {
            facts.issuanceClosed = true;
            taoTraceNativeRefreshBypassTerminal(facts);
        });
    }

    static void
    noteTerminal(const RequestPtr &req, TaoTraceNativeTerminalReason reason)
    {
        auto extension = ensureExtension(req);
        if (reason == TaoTraceNativeTerminalReason::StoreForward) {
            retired_load::Result result;
            result.service = retired_load::Service::Forwarded;
            result = retired_load::convert(result);
            if (extension) {
                extension->retiredMiss={};
                extension->retiredMiss.add(result);
            }
            mutate(req, [result](Snapshot &facts) {
                facts.retiredMiss={};
                facts.retiredMiss.add(result);
            });
        }
        if (extension) {
            extension->terminalNoRuby = true;
            extension->terminalReasonMask |= taoTraceNativeReasonMask(reason);
            taoTraceNativeRefreshBypassTerminal(*extension);
        }
        mutate(req, [reason](Snapshot &facts) {
            facts.terminalNoRuby = true;
            facts.terminalReasonMask |= taoTraceNativeReasonMask(reason);
            taoTraceNativeRefreshBypassTerminal(facts);
        });
    }

    static void
    noteCommitted(uint32_t context_id, uint64_t seq_num)
    {
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        facts.committed = true;
    }

    static void
    noteSquashed(uint32_t context_id, uint64_t seq_num)
    {
        auto context = records_.find(context_id);
        if (context == records_.end()) return;
        auto entry = context->second.find(seq_num);
        if (entry == context->second.end()) return;
        entry->second.squashed = true;
        if (entry->second.abandonedServiceDrained()) erase(context_id, seq_num);
    }

    static void
    noteObservedComplete(uint32_t context_id, uint64_t seq_num,
                         uint32_t hierarchy_requests, uint32_t responses,
                         uint32_t external_hits,
                         uint32_t external_misses, uint32_t coalesced,
                         uint64_t responder_machine_mask,
                         uint32_t responder_machine_unknown,
                         bool has_admission_tick,
                         uint64_t first_admission_tick,
                         uint64_t last_admission_tick,
                         bool has_response_tick,
                         uint64_t last_response_tick,
                         const TaoTraceNativeHierarchyFacts &hierarchy,
                         uint32_t stale_serviced = 0)
    {
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        // Stale markers come from the per-Request extension path; the
        // functional attr import carries none, so never erase an observed one.
        facts.staleServiced = std::max(facts.staleServiced, stale_serviced);
        // This path covers requests already in flight at the warmup/measure
        // boundary. Their Request extension proves that every physical
        // fragment completed even though registry tracking was not yet on.
        // Normal measured requests were already observed exactly once by the
        // registry.  Do not replace their instruction-wide hierarchy with the
        // extension carried by the last packet of a split access.  Import the
        // extension only for a request already in flight at measurement start.
        // Its admission can precede enableContext() while its response follows
        // it, so the registry may contain a response but no admission. Replace
        // (rather than merge) that partial snapshot with the Request
        // extension's complete lifecycle; merging would double-count the
        // post-boundary response.
        if (facts.admissions == 0) {
            facts.admissions = responses;
            facts.hierarchyRequests = hierarchy_requests;
            facts.responses = responses;
            facts.externalHits = external_hits;
            facts.externalMisses = external_misses;
            facts.coalesced = coalesced;
            facts.responderMachineMask = responder_machine_mask;
            facts.responderMachineUnknown = responder_machine_unknown;
            facts.hasAdmissionTick = has_admission_tick;
            facts.firstAdmissionTick = first_admission_tick;
            facts.lastAdmissionTick = last_admission_tick;
            facts.hasResponseTick = has_response_tick;
            facts.lastResponseTick = last_response_tick;
            facts.hierarchy = hierarchy;
        }
        facts.issuanceClosed = true;
    }

    static void
    noteObservedLifecycle(
        uint32_t context_id, uint64_t seq_num,
        const TaoTraceRubyResponseExtension &extension)
    {
        // A load may finish in Ruby (or through store forwarding/local
        // access) before the process-wide measurement marker, remain in a
        // different core's ROB, and retire just after the marker.  The
        // Request extension is the authoritative finite lifecycle ledger for
        // that exact boundary case. Import only a complete, identity-matched
        // extension to replace a missing/partial prefix. A resolved registry
        // is already authoritative and must not be counted twice.
        if (!extension.resolved() ||
            (extension.bypassAccepted &&
             (!extension.bypassIdentityKnown ||
              extension.bypassContext != context_id ||
              extension.bypassSequence != seq_num)) ||
            !shouldTrack(context_id, seq_num)) return;
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        // A measured prefix can already contain responses. Replace its
        // lifecycle, never add it again; keep independent SLICC observations.
        if (facts.resolved() || facts.bypassProtocolErrors ||
            facts.admissions > extension.admissions ||
            facts.responses > extension.responses ||
            facts.bypassAccepted > extension.bypassAccepted ||
            facts.bypassResponses > extension.bypassResponses) return;
        facts.bypassAccepted = extension.bypassAccepted;
        facts.bypassResponses = extension.bypassResponses;
        facts.bypassProtocolErrors = extension.bypassProtocolErrors;
        facts.admissions = extension.admissions;
        facts.aliasedAdmissions = extension.aliasedAdmissions;
        facts.hierarchyRequests = extension.hierarchyRequests;
        facts.responses = extension.responses;
        facts.externalHits = extension.externalHits;
        facts.externalMisses = extension.externalMisses;
        facts.coalesced = extension.coalesced;
        facts.sequencerShared = extension.sequencerShared;
        facts.serviceFacts = extension.serviceFacts;
        facts.serviceFactIdentityAmbiguous = extension.serviceFactIdentityAmbiguous;
        facts.l1ObservationMissing = extension.l1ObservationMissing ||
                                     extension.l1ObservationPending();
        facts.l1FinalMask = extension.l1FinalMask;
        facts.serviceExpected = extension.serviceExpected;
        facts.responderMachineMask = extension.responderMachineMask;
        facts.responderMachineUnknown = extension.responderMachineUnknown;
        facts.hasAdmissionTick = extension.hasAdmissionTick;
        facts.firstAdmissionTick = extension.firstAdmissionTick;
        facts.lastAdmissionTick = extension.lastAdmissionTick;
        facts.hasResponseTick = extension.hasResponseTick;
        facts.lastResponseTick = extension.lastResponseTick;
        facts.issuanceClosed = extension.issuanceClosed;
        facts.terminalNoRuby = extension.terminalNoRuby;
        facts.terminalReasonMask = extension.terminalReasonMask;
        facts.staleServiced = std::max(facts.staleServiced,
                                       extension.staleServiced);
        if (!facts.retiredMiss.seen) facts.retiredMiss = extension.retiredMiss;
        if (facts.hierarchy.accesses == std::array<uint32_t, 3>{} &&
            !facts.hierarchy.uniqueFills && !facts.hierarchy.rubyMemoryFetches &&
            !facts.hierarchy.memoryReadTransactions)
            facts.hierarchy = extension.hierarchy;
    }

    static void
    noteTerminal(uint32_t context_id, uint64_t seq_num,
                 TaoTraceNativeTerminalReason reason)
    {
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        facts.terminalNoRuby = true;
        facts.terminalReasonMask |= taoTraceNativeReasonMask(reason);
        taoTraceNativeRefreshBypassTerminal(facts);
    }

    static Snapshot
    snapshot(uint32_t context_id, uint64_t seq_num)
    {
        const auto context = records_.find(context_id);
        if (context == records_.end()) return {};
        const auto entry = context->second.find(seq_num);
        return entry == context->second.end() ? Snapshot{} : entry->second;
    }

    static void
    erase(uint32_t context_id, uint64_t seq_num)
    {
        auto context = records_.find(context_id);
        if (context == records_.end()) return;
        context->second.erase(seq_num);
        if (context->second.empty() &&
            enabled_contexts_.count(context_id) == 0) {
            records_.erase(context);
        }
    }

  private:
    struct RetiredCurrent {
        std::weak_ptr<Request> request;
        std::shared_ptr<retired_load::Result> result, lower;
        bool retained = false, consumed = false;
    };
    inline static std::unordered_map<uint64_t, RetiredCurrent> retiredCurrent_;
    inline static std::unordered_map<uint64_t,
        std::shared_ptr<retired_load::Result>> retiredPrefetch_;
    using ContextRecords = std::unordered_map<uint64_t, Snapshot>;
    inline static std::unordered_map<uint32_t, ContextRecords> records_;
    inline static std::unordered_set<uint32_t> enabled_contexts_;
    inline static std::unordered_set<uint32_t> pretracking_contexts_;
    inline static std::unordered_set<uint32_t> retirement_contexts_;

    static bool traceOwnsContext(uint32_t context_id)
    {
        return enabled_contexts_.count(context_id) ||
            pretracking_contexts_.count(context_id);
    }

    static bool
    identity(const RequestPtr &req, uint32_t &context_id, uint64_t &seq_num)
    {
        if (!req || !req->hasContextId() || !req->hasInstSeqNum()) {
            return false;
        }
        context_id = uint32_t(req->contextId());
        seq_num = uint64_t(req->getReqInstSeqNum());
        return true;
    }

    static bool
    shouldAdmit(uint32_t context_id, uint64_t seq_num)
    {
        return enabled_contexts_.count(context_id) != 0 ||
            pretracking_contexts_.count(context_id) != 0 ||
            shouldTrack(context_id, seq_num);
    }

    static bool
    shouldTrack(uint32_t context_id, uint64_t seq_num)
    {
        if (enabled_contexts_.count(context_id) != 0 ||
            retirement_contexts_.count(context_id) != 0) return true;
        const auto context = records_.find(context_id);
        return context != records_.end() &&
            context->second.count(seq_num) != 0;
    }

    static std::shared_ptr<TaoTraceRubyResponseExtension>
    ensureExtension(const RequestPtr &req)
    {
        if (!req) return {};
        auto extension =
            req->getExtension<TaoTraceRubyResponseExtension>();
        if (!extension) {
            extension = std::make_shared<TaoTraceRubyResponseExtension>();
            req->setExtension(extension);
        }
        return extension;
    }

    template <class Callback>
    static void
    mutate(const RequestPtr &req, Callback callback)
    {
        uint32_t context_id = 0;
        uint64_t seq_num = 0;
        if (!identity(req, context_id, seq_num) ||
            !shouldTrack(context_id, seq_num)) {
            return;
        }
        mutate(context_id, seq_num, callback);
    }

    template <class Callback>
    static void
    mutate(uint32_t context_id, uint64_t seq_num, Callback callback)
    {
        if (!shouldTrack(context_id, seq_num)) return;
        auto &facts = records_[context_id][seq_num];
        facts.found = true;
        callback(facts);
        if (facts.abandonedServiceDrained()) {
            erase(context_id, seq_num);
        }
    }
};

/**
 * Exact CPL-window instruction-fetch ledger.
 *
 * Unlike gem5's reset/dump statistics, this registry is enabled and frozen by
 * each TaoTrace instance at its first CPL event and functional target.
 * Fetch supplies lifecycle events, so the accounting observes real O3 ITLB
 * and I-cache requests (including wrong-path requests) without changing the
 * functional trace or the timing state machine.
 */
class TaoTraceFrontendRegistry
{
  public:
    static constexpr unsigned StatusCount = 13;

    enum class Terminal : unsigned
    {
        TranslationSquash,
        TranslationFault,
        NoGoodAddress,
        RetryDiscard,
        Response,
        SquashedResponse,
        DsbValidation,
        Count
    };

    struct Snapshot
    {
        bool found = false;
        uint64_t inflightAtStart = 0;
        uint64_t requestsStarted = 0;
        uint64_t userModeRequestsStarted = 0;
        uint64_t kernelModeRequestsStarted = 0;
        uint64_t invalidSameBlockRefetches = 0;
        uint64_t invalidNewBlockRequests = 0;
        uint64_t validBlockChanges = 0;
        uint64_t translationsCompleted = 0;
        uint64_t sendAttempts = 0;
        uint64_t requestsSent = 0;
        uint64_t sendRejects = 0;
        std::array<uint64_t, static_cast<unsigned>(Terminal::Count)>
            terminals{};
        uint64_t inflightAtEnd = 0;
        uint64_t squashEvents = 0;
        uint64_t squashEventsWithOutstanding = 0;
        std::array<uint64_t, StatusCount> statusCycles{};
        uint64_t requestToResponseTicks = 0;
        uint64_t requestToResponseSamples = 0;

        uint64_t
        terminalCount() const
        {
            uint64_t total = 0;
            for (uint64_t value : terminals) total += value;
            return total;
        }

        uint64_t
        statusCycleCount() const
        {
            uint64_t total = 0;
            for (uint64_t value : statusCycles) total += value;
            return total;
        }

        bool
        requestPopulationConserved() const
        {
            return inflightAtStart + requestsStarted ==
                terminalCount() + inflightAtEnd;
        }

        bool
        requestModeConserved() const
        {
            return requestsStarted ==
                userModeRequestsStarted + kernelModeRequestsStarted;
        }

        bool
        requestReasonConserved() const
        {
            return requestsStarted == invalidSameBlockRefetches +
                invalidNewBlockRequests + validBlockChanges;
        }

        bool
        sendAccountingConserved() const
        {
            return sendAttempts == requestsSent + sendRejects;
        }
    };

    static void
    prepareContext(uint32_t context_id)
    {
        auto &context = contexts_[context_id];
        context = ContextState{};
        context.pretracking = true;
    }

    static void
    enableContext(uint32_t context_id)
    {
        auto &context = contexts_[context_id];
        context.snapshot = Snapshot{};
        context.snapshot.found = true;
        context.pretracking = false;
        context.enabled = true;
        for (auto &entry : context.requests) {
            entry.second.counted = true;
            entry.second.startedInWindow = false;
            ++context.snapshot.inflightAtStart;
        }
    }

    static void
    disableContext(uint32_t context_id)
    {
        auto found = contexts_.find(context_id);
        if (found == contexts_.end()) return;
        auto &context = found->second;
        if (!context.enabled) return;
        context.snapshot.inflightAtEnd = 0;
        for (auto &entry : context.requests) {
            if (entry.second.counted) {
                ++context.snapshot.inflightAtEnd;
                entry.second.counted = false;
            }
        }
        context.enabled = false;
        context.pretracking = false;
    }

    static void
    noteRequestStart(const RequestPtr &req, bool in_user_mode,
                     bool buffer_valid, bool same_buffer_block,
                     uint64_t tick)
    {
        uint32_t context_id = 0;
        if (!identity(req, context_id)) return;
        auto found = contexts_.find(context_id);
        if (found == contexts_.end() ||
            (!found->second.pretracking && !found->second.enabled)) {
            return;
        }
        auto &context = found->second;
        RequestState request;
        request.startTick = tick;
        request.counted = context.enabled;
        request.startedInWindow = context.enabled;
        context.requests[req.get()] = request;
        if (!context.enabled) return;

        auto &snapshot = context.snapshot;
        ++snapshot.requestsStarted;
        if (in_user_mode) ++snapshot.userModeRequestsStarted;
        else ++snapshot.kernelModeRequestsStarted;
        if (!buffer_valid && same_buffer_block) {
            ++snapshot.invalidSameBlockRefetches;
        } else if (!buffer_valid) {
            ++snapshot.invalidNewBlockRequests;
        } else {
            ++snapshot.validBlockChanges;
        }
    }

    static void
    noteTranslationComplete(const RequestPtr &req)
    {
        mutateCounted(req, [](Snapshot &snapshot, RequestState &request) {
            if (request.translationCompleted) return;
            request.translationCompleted = true;
            ++snapshot.translationsCompleted;
        });
    }

    static void
    noteSendAttempt(const RequestPtr &req, bool accepted)
    {
        mutateCounted(req, [accepted](Snapshot &snapshot, RequestState &) {
            ++snapshot.sendAttempts;
            if (accepted) ++snapshot.requestsSent;
            else ++snapshot.sendRejects;
        });
    }

    static void
    noteSquash(uint32_t context_id, bool had_outstanding)
    {
        auto found = contexts_.find(context_id);
        if (found == contexts_.end() || !found->second.enabled) return;
        ++found->second.snapshot.squashEvents;
        if (had_outstanding) {
            ++found->second.snapshot.squashEventsWithOutstanding;
        }
    }

    static void
    noteStatusCycle(uint32_t context_id, unsigned status)
    {
        auto found = contexts_.find(context_id);
        if (found == contexts_.end() || !found->second.enabled ||
            status >= StatusCount) {
            return;
        }
        ++found->second.snapshot.statusCycles[status];
    }

    static void
    noteTerminal(const RequestPtr &req, Terminal terminal, uint64_t tick)
    {
        uint32_t context_id = 0;
        if (!identity(req, context_id)) return;
        auto context_it = contexts_.find(context_id);
        if (context_it == contexts_.end()) return;
        auto &context = context_it->second;
        auto request_it = context.requests.find(req.get());
        if (request_it == context.requests.end()) return;
        const RequestState request = request_it->second;
        if (context.enabled && request.counted) {
            ++context.snapshot.terminals[static_cast<unsigned>(terminal)];
            if (request.startedInWindow &&
                (terminal == Terminal::Response ||
                 terminal == Terminal::SquashedResponse) &&
                tick >= request.startTick) {
                context.snapshot.requestToResponseTicks +=
                    tick - request.startTick;
                ++context.snapshot.requestToResponseSamples;
            }
        }
        context.requests.erase(request_it);
    }

    static Snapshot
    snapshot(uint32_t context_id)
    {
        const auto found = contexts_.find(context_id);
        return found == contexts_.end() ? Snapshot{} : found->second.snapshot;
    }

  private:
    struct RequestState
    {
        uint64_t startTick = 0;
        bool counted = false;
        bool startedInWindow = false;
        bool translationCompleted = false;
    };

    struct ContextState
    {
        bool pretracking = false;
        bool enabled = false;
        Snapshot snapshot;
        std::unordered_map<const Request *, RequestState> requests;
    };

    inline static std::unordered_map<uint32_t, ContextState> contexts_;

    static bool
    identity(const RequestPtr &req, uint32_t &context_id)
    {
        if (!req || !req->hasContextId()) return false;
        context_id = uint32_t(req->contextId());
        return true;
    }

    template <class Callback>
    static void
    mutateCounted(const RequestPtr &req, Callback callback)
    {
        uint32_t context_id = 0;
        if (!identity(req, context_id)) return;
        auto context_it = contexts_.find(context_id);
        if (context_it == contexts_.end() || !context_it->second.enabled) {
            return;
        }
        auto &context = context_it->second;
        auto request_it = context.requests.find(req.get());
        if (request_it == context.requests.end() ||
            !request_it->second.counted) {
            return;
        }
        callback(context.snapshot, request_it->second);
    }
};

} // namespace gem5

#endif // __MEM_TAOTRACE_RESPONSE_HH__
