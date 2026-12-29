// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_RUBY_STRUCTURES_READ_MISS_WINDOW_HH__
#define __MEM_RUBY_STRUCTURES_READ_MISS_WINDOW_HH__

#include <algorithm>
#include <cstdint>

namespace gem5::ruby
{

// Integrate in requester cycles. A sample at a dump or reset closes only
// the prefix of a live transaction. A response can precede the estimated
// return of a notice, in which case it confirms a miss with zero residency.
class ReadMissWindow
{
  private:
    uint64_t through = 0;
    bool notified = false;

  public:
    struct Delta { uint64_t home, known; bool first; };

    // MESIF has no separate negative tag response to the requester.
    // Mirror the measured outward travel and account only for the time
    // the requester could observe. No protocol event is rescheduled.
    static uint64_t
    notice(uint64_t sent, uint64_t home, uint64_t extra)
    {
        return home + (home - std::min(home, sent)) + extra;
    }

    Delta
    sample(uint64_t home, uint64_t notice, uint64_t now, bool complete,
           uint64_t demand = 0)
    {
        // A late demand never inherits the prefetch-only prefix.
        home = std::max(home, demand);
        notice = std::max(notice, demand);
        const auto elapsed = [this, now](uint64_t start) {
            return now - std::min(now, std::max(through, start));
        };
        const bool first = !notified && (complete || now >= notice);
        const Delta delta{elapsed(home), elapsed(notice), first};
        notified |= first;
        through = now;
        return delta;
    }
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_STRUCTURES_READ_MISS_WINDOW_HH__
