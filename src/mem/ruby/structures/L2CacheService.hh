// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_L2_CACHE_SERVICE_HH__
#define __MEM_RUBY_STRUCTURES_L2_CACHE_SERVICE_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <vector>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5
{
namespace ruby
{

/**
 * Resources belonging to one private L2 controller.
 *
 * A fill credit is owned by a distinct line transaction and lives until the
 * protocol releases it.  It is neither an L1 fill buffer nor a Ruby TBE.
 * The latter remains authoritative for the coherence state of a line.
 */
class L2CacheService
{
  private:
    unsigned fillCapacity = 0;
    unsigned fillOccupancy = 0;

    // Demand data requests to the shared cache consume one position in
    // their line-parity bank. A contiguous returned prefix is reusable
    // immediately. Other returned positions may wait for reclamation.
    struct ReadPosition
    {
        Addr line;
        uint64_t returned;
    };
    unsigned readCapacity = 0;
    unsigned reclaimCycles = 0;
    std::array<std::vector<ReadPosition>, 2> reads;

  public:
    void setReadWindow(unsigned capacity, unsigned delay)
    {
        fatal_if(!capacity || !delay,
                 "L2 read capacity and reclaim delay must be positive");
        readCapacity = capacity;
        reclaimCycles = delay;
    }
    bool canIssueRead(Addr line, uint64_t now)
    {
        auto &bank = reads[(line >> 6) & 1];
        if (bank.size() < readCapacity)
            return true;
        // A delayed return of credits bounds head-of-line blocking by
        // older, slower reads. Check it on retries, never before delivery.
        auto expired = [this, now](const ReadPosition &p) {
            return p.line == MaxAddr && now - p.returned >= reclaimCycles;
        };
        bank.erase(std::remove_if(bank.begin(), bank.end(), expired),
                   bank.end());
        return bank.size() < readCapacity;
    }
    void issueRead(Addr line, uint64_t now)
    {
        panic_if(!canIssueRead(line, now), "Offcore read window overflow");
        reads[(line >> 6) & 1].push_back({line, 0});
    }
    void completeRead(Addr line, uint64_t now)
    {
        auto &bank = reads[(line >> 6) & 1];
        auto it = std::find_if(bank.begin(), bank.end(),
            [line](const ReadPosition &p) { return p.line == line; });
        panic_if(it == bank.end(), "Missing offcore read at %#x", line);
        // All tracked addresses are line aligned. A completed position
        // can coexist with a new request to the same line.
        *it = {MaxAddr, now};
        if (it == bank.begin()) {
            while (it != bank.end() && it->line == MaxAddr)
                ++it;
            bank.erase(bank.begin(), it);
        }
    }

    void setFillCapacity(unsigned capacity) { fillCapacity = capacity; }
    bool canAllocateFill() const
    { return fillCapacity == 0 || fillOccupancy < fillCapacity; }
    unsigned allocateFill()
    {
        assert(canAllocateFill());
        return ++fillOccupancy;
    }
    unsigned releaseFill()
    {
        assert(fillOccupancy > 0);
        return --fillOccupancy;
    }
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_STRUCTURES_L2_CACHE_SERVICE_HH__
