// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_HOME_TRANSACTIONS_HH__
#define __MEM_RUBY_STRUCTURES_HOME_TRANSACTIONS_HH__

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>
#include <map>
#include <unordered_map>
#include <vector>

#include "base/types.hh"

namespace gem5::ruby
{

// Use recent slice-local hits to distinguish an expanding resident set
// from a stream revisiting a small protected subset. Keep sampling in
// either mode so the resident set can change.
class VictimAdmission
{
    uint32_t hits = 0;
    uint32_t repeatHits = 0;
    unsigned phase = 0;

  public:
    void access(bool hit, bool reused)
    {
        hits = (hits << 1) | hit;
        repeatHits = (repeatHits << 1) | (hit && reused);
    }
    bool replace(bool protected_way, unsigned percentage) const
    {
        if (phase + percentage >= 100)
            return true;
        if (protected_way)
            return false;
        const auto total = std::popcount(hits);
        return total > 2 * std::popcount(repeatHits) ||
               total > std::numeric_limits<decltype(hits)>::digits / 2;
    }
    void returned(unsigned percentage)
    {
        phase = (phase + percentage) % 100;
    }
};

/** Integrate admitted home requests up to each stable transition or
 * observation boundary. Admission and completion use the Ruby clock.
 * Merged reads have distinct arrival times but share a release edge.
 * The directory can remain busy after an exclusive grant drops its TBE.
 */
class HomeTransactions
{
  public:
    enum class Op : uint8_t {
        Data, Code, Ownership, PrefetchW, PageWalk,
        Flush, PartialStream, FullStream, ModifiedWB, CleanWB, CodeWB, Other
    };
    enum class Phase : uint8_t { Lookup, Peer, Memory, Grant, Writeback };

    struct Request
    {
        Op op;
        bool miss;
        uint64_t sampled;
        Phase phase = Phase::Lookup;
        uint64_t lookupUntil = 0;

        // A downstream message may be enqueued now for delivery only
        // after the tag/data pipeline. Split its elapsed interval even
        // if the observation endpoint crosses the scheduled launch.
        uint64_t lookupCycles(uint64_t elapsed) const
        {
            if (phase == Phase::Lookup) return elapsed;
            return lookupUntil > sampled ?
                std::min(lookupUntil - sampled, elapsed) : 0;
        }
    };

  private:
    std::unordered_map<Addr, std::vector<Request>> active;
    // A delayed or stale PUTX may overlap a new owner and other PUTXs.
    // A private controller cannot reuse this line until its WB_ACK.
    std::map<std::pair<Addr, int>, Request> victims;

    template<typename Visitor>
    static void
    account(Request &request, uint64_t now, Visitor visit)
    {
        assert(now >= request.sampled);
        visit(request, now - request.sampled);
        request.sampled = now;
    }

  public:
    bool admit(Addr line, Op op, bool miss, uint64_t now)
    {
        auto &requests = active[line];
        const bool merged = !requests.empty();
        requests.push_back({op, miss, now,
            merged ? requests.front().phase : Phase::Lookup,
            merged ? requests.front().lookupUntil : 0});
        return merged;
    }

    bool admitVictim(Addr line, int sender, bool miss, Op op,
                     uint64_t now)
    {
        return victims.emplace(std::pair{line, sender}, Request{
            op, miss, now, Phase::Writeback}).second;
    }

    template<typename Visitor>
    bool releaseVictim(Addr line, int sender, uint64_t now, Visitor visit)
    {
        auto it = victims.find({line, sender});
        if (it == victims.end()) return false;
        account(it->second, now, visit);
        victims.erase(it);
        return true;
    }

    template<typename Visitor>
    void advance(Addr line, Phase phase, uint64_t now, Visitor visit,
                 uint64_t lookup = 0)
    {
        auto it = active.find(line);
        if (it == active.end()) return;
        for (auto &request : it->second) {
            account(request, now, visit);
            request.phase = phase;
            request.lookupUntil = now + lookup;
        }
    }

    template<typename Visitor>
    void complete(Addr line, uint64_t now, Visitor visit)
    {
        auto it = active.find(line);
        if (it == active.end()) return;
        for (auto &request : it->second)
            account(request, now, visit);
        active.erase(it);
    }

    template<typename Visitor>
    void sample(uint64_t now, Visitor visit)
    {
        for (auto &[line, requests] : active)
            for (auto &request : requests)
                account(request, now, visit);
        for (auto &[key, request] : victims)
            account(request, now, visit);
    }
};

} // namespace gem5::ruby

#endif
