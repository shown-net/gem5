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

    // The offcore line table owns request identity. The banks need
    // only a count of live reads and the deadlines of returned credits.
    struct ReadBank
    {
        unsigned live = 0;
        std::vector<uint64_t> returns;
    };
    unsigned readCapacity = 0;
    unsigned returnCycles = 0;
    std::array<ReadBank, 2> reads;
    ReadBank &bank(Addr line) { return reads[(line >> 6) & 1]; }

  public:
    void setReadWindow(unsigned capacity, unsigned delay)
    {
        fatal_if(!capacity || !delay,
                 "L2 read capacity and return delay must be positive");
        readCapacity = capacity;
        returnCycles = delay;
    }
    bool canIssueRead(Addr line, uint64_t now)
    {
        auto &b = bank(line);
        auto &returns = b.returns;
        if (!returns.empty() && returns.front() <= now)
            returns.erase(returns.begin(),
                std::upper_bound(returns.begin(), returns.end(), now));
        return b.live + returns.size() < readCapacity;
    }
    void issueRead(Addr line, uint64_t now)
    {
        panic_if(!canIssueRead(line, now), "Offcore read bank overflow");
        ++bank(line).live;
    }
    void completeRead(Addr line, uint64_t now)
    {
        auto &b = bank(line);
        panic_if(!b.live, "Missing offcore read at %#x", line);
        --b.live;
        b.returns.push_back(now + returnCycles);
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
