// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_POSTED_WRITES_HH__
#define __MEM_POSTED_WRITES_HH__

#include <algorithm>
#include <cassert>
#include <vector>

#include "base/types.hh"

namespace gem5::memory
{

// A write can be posted well before CAS. The scheduler can select a
// younger entry first and can book commands beyond a marker boundary.
class PostedWrites
{
    const Tick period;
    uint64_t allocations = 0, scheduled = 0;
    uint64_t startClocks = 0, endClocks = 0;
    std::vector<Tick> future;

  public:
    explicit PostedWrites(Tick clock) : period(clock) { assert(clock); }

    void
    admit(Tick now)
    {
        ++allocations;
        startClocks += now / period;
    }

    void
    plan(Tick now, Tick at)
    {
        assert(at >= now && scheduled < allocations);
        ++scheduled;
        endClocks += at / period;
        std::erase_if(future, [now](Tick tick) { return tick <= now; });
        if (at > now)
            future.push_back(at);
    }

    uint64_t inserts() const { return allocations; }
    uint64_t
    issued(Tick now) const
    {
        return scheduled - std::count_if(future.begin(), future.end(),
            [now](Tick tick) { return tick > now; });
    }

    uint64_t
    occupancy(Tick now) const
    {
        // Sum min(end, now) - start for every allocation. Unscheduled
        // entries end at now for this sample only. No per-edge events.
        const uint64_t clock = now / period;
        uint64_t area = endClocks + (allocations - scheduled) * clock;
        for (const Tick tick : future)
            if (tick > now)
                area -= tick / period - clock;
        return area - startClocks;
    }
};

} // namespace gem5::memory
#endif
