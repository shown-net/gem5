// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_DEMAND_VISIBILITY_HH__
#define __MEM_DEMAND_VISIBILITY_HH__

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace gem5
{

// Keep absolute ticks as stable packet keys. Between a packet opening
// or closing and the next accounting boundary, only the earliest
// indication can change the union. A dormant core needs no extra event.
class DemandVisibility
{
  private:
    std::vector<uint64_t> starts;

  public:
    void
    add(uint64_t tick)
    {
        starts.insert(std::lower_bound(starts.begin(), starts.end(), tick),
                      tick);
    }

    void
    remove(uint64_t tick)
    {
        const auto pos = std::lower_bound(starts.begin(), starts.end(), tick);
        if (pos == starts.end() || *pos != tick)
            throw std::logic_error("Unmatched L3 miss indication");
        starts.erase(pos);
    }

    unsigned
    count(uint64_t tick) const
    {
        return std::upper_bound(starts.begin(), starts.end(), tick) -
               starts.begin();
    }

    uint64_t
    overlap(uint64_t start, uint64_t end, uint64_t period) const
    {
        if (starts.empty() || start >= end)
            return 0;
        // A notification between two clock edges applies at the latter.
        const auto first = starts.front() / period +
                           (starts.front() % period != 0);
        return end - std::min(end, std::max(start, first));
    }
};

} // namespace gem5

#endif // __MEM_DEMAND_VISIBILITY_HH__
