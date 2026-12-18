// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_EXECUTION_BATCH_HH__
#define __CPU_O3_EXECUTION_BATCH_HH__

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// Local deadlines are observed only at their owner's phase. Extract each
// record before calling out: a callback can cancel a sibling or enqueue
// another step for this same edge. Equal deadlines serve older instructions
// first. Equal-age records retain producer order.
template<class Work>
class EndpointQueue
{
    std::map<Tick, std::vector<Work>> pending;

  public:
    Tick next() const { return pending.empty() ? MaxTick : pending.begin()->first; }

    void append(Tick due, Work entry)
    {
        panic_if(due == MaxTick, "Unbounded execution deadline");
        auto &bucket = pending[due];
        auto at = std::lower_bound(bucket.begin(), bucket.end(),
            entry.inst->seqNum, [](const Work &work, auto age) {
                return work.inst->seqNum > age;
            });
        bucket.insert(at, std::move(entry));
    }

    template<class Inst>
    void withdraw(Tick due, const Inst &inst)
    {
        withdrawIf(due, [&](const Work &entry) { return entry.inst == inst; });
    }

    template<class Predicate>
    void withdrawIf(Tick due, Predicate matches)
    {
        auto bucket = pending.find(due);
        panic_if(bucket == pending.end(), "Missing execution deadline");
        auto &entries = bucket->second;
        const auto it = std::find_if(entries.begin(), entries.end(), matches);
        panic_if(it == entries.end(), "Missing execution record");
        entries.erase(it);
        if (entries.empty())
            pending.erase(bucket);
    }

    unsigned drain(Tick now)
    {
        unsigned count = 0;
        while (!pending.empty() && pending.begin()->first <= now) {
            auto &entries = pending.begin()->second;
            auto entry = std::move(entries.back());
            entries.pop_back();
            if (entries.empty())
                pending.erase(pending.begin());
            entry.process();
            ++count;
        }
        return count;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_EXECUTION_BATCH_HH__
