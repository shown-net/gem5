// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_EXECUTION_BATCH_HH__
#define __CPU_O3_EXECUTION_BATCH_HH__

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <utility>
#include <vector>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// Observe thresholds at the action, before any Marker probe. The
// same counter can be used for a thread, a whole core or an IDQ input.
struct ActionCycle
{
    uint64_t cycle = 0;
    unsigned units = 0;
    bool valid = false;

    bool beginsRun(uint64_t now) const
    {
        return !valid || now - cycle > 1;
    }

    unsigned add(uint64_t now, unsigned amount)
    {
        if (!valid || cycle != now) {
            cycle = now;
            units = 0;
            valid = true;
        }
        const unsigned before = units;
        units += amount;
        return before;
    }
};

// A qualified allocator stall lasts until the next level sample,
// including any parked cycles. A change in cause alone is not a new clear.
struct RecoverySignal
{
    bool high = false;
    bool allocator = false, allocatorBranch = false;

    void level(bool stalled, bool branch)
    {
        allocator = stalled;
        allocatorBranch = stalled && branch;
    }

    struct Count {
        uint64_t cycles;
        bool branch, rising;
    };

    Count sample(uint64_t elapsed, bool running)
    {
        assert(elapsed);
        const bool active = running && allocator;
        const bool rising = active && !high;
        high = active;
        return {active ? elapsed : 0, active && allocatorBranch, rising};
    }
};

// Local deadlines are observed only at their owner's phase. Extract each
// record before calling out: a callback can cancel a sibling or enqueue
// another step for this same edge. Equal deadlines serve older instructions
// first. Equal-age records retain producer order.
template<class Work>
class EndpointQueue
{
    struct Batch
    {
        Tick due;
        std::vector<Work> entries;
    };
    // A few distinct deadlines, often a single next-cycle batch.
    // Live batches occupy [0, active), earliest last. Empty batches
    // retain their vectors for the next deadline, never their work.
    std::vector<Batch> pending;
    std::size_t active = 0;

    auto liveEnd() { return pending.begin() + active; }

    auto
    locate(Tick due)
    {
        return std::lower_bound(pending.begin(), liveEnd(), due,
            [](const Batch &batch, Tick tick) { return batch.due > tick; });
    }

  public:
    Tick next() const { return active ? pending[active - 1].due : MaxTick; }

    void append(Tick due, Work entry)
    {
        append(due, std::move(entry),
            [](const Work &w) { return w.inst->seqNum; });
    }

    template<class Age>
    void append(Tick due, Work entry, Age age)
    {
        panic_if(due == MaxTick, "Unbounded execution deadline");
        auto batch = locate(due);
        if (batch == liveEnd() || batch->due != due) {
            if (active == pending.size()) {
                batch = pending.insert(batch, Batch{due, {}});
            } else {
                std::rotate(batch, liveEnd(), liveEnd() + 1);
                batch->due = due;
            }
            ++active;
        }
        auto &bucket = batch->entries;
        auto at = std::lower_bound(bucket.begin(), bucket.end(),
            age(entry), [&](const Work &work, auto other) {
                return age(work) > other;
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
        auto bucket = locate(due);
        panic_if(bucket == liveEnd() || bucket->due != due,
                 "Missing execution deadline");
        auto &entries = bucket->entries;
        const auto it = std::find_if(entries.begin(), entries.end(), matches);
        panic_if(it == entries.end(), "Missing execution record");
        entries.erase(it);
        if (entries.empty()) {
            std::rotate(bucket, bucket + 1, liveEnd());
            --active;
        }
    }

    // Squash a suffix across several deadlines. Compact only the live
    // prefix, in the original deadline order, without allocating a copy.
    template<class Predicate>
    void discardIf(Predicate matches)
    {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < active; ++i) {
            auto &batch = pending[i];
            std::erase_if(batch.entries, matches);
            if (batch.entries.empty())
                continue;
            if (kept != i)
                std::swap(pending[kept], batch);
            ++kept;
        }
        active = kept;
    }

    Work take()
    {
        assert(active);
        auto &entries = pending[active - 1].entries;
        auto entry = std::move(entries.back());
        entries.pop_back();
        if (entries.empty())
            --active;
        return entry;
    }

    unsigned drain(Tick now)
    {
        unsigned count = 0;
        while (active && next() <= now) {
            auto entry = take();
            entry.process();
            ++count;
        }
        return count;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_EXECUTION_BATCH_HH__
