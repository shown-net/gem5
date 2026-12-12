// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_EXECUTION_BATCH_HH__
#define __CPU_O3_EXECUTION_BATCH_HH__

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

#include "base/logging.hh"
#include "sim/eventq.hh"

namespace gem5::o3
{

// Only a consecutive same-key LIFO run on one synchronous event queue
// may share a callback. Work owns its dynamic instruction and process()
// performs the original validity checks and side effects.
template<class Work, class Counters>
class ExecutionBatch : public Event
{
    EventQueue &events;
    Counters &stats;
    ExecutionBatch *&latest;
    // Single-endpoint runs are common. Only allocate a vector buffer
    // when a second consecutive endpoint actually shares this callback.
    std::optional<Work> oldest;
    std::vector<Work> newer;
    bool dispatching = false;

    ExecutionBatch(EventQueue &eq, Counters &counts,
                   ExecutionBatch *&slot, Priority p, Work &&first)
        : Event(p, AutoDelete), events(eq), stats(counts), latest(slot),
          oldest(std::move(first))
    {}

    void
    detach()
    {
        if (latest == this)
            latest = nullptr;
    }

    void
    releaseImpl() override
    {
        // Descheduling a continuation while still in process() leaves
        // deletion to the event queue's outer release().
        if (!dispatching)
            Event::releaseImpl();
    }

  public:
    static ExecutionBatch *
    append(EventQueue &eq, Counters &stats, ExecutionBatch *&slot,
           Tick due, Priority p, Work entry)
    {
        if (!slot || slot->when() != due || slot->priority() != p ||
            !slot->firstInBin()) {
            slot = new ExecutionBatch(eq, stats, slot, p, std::move(entry));
            eq.schedule(slot, due);
        } else {
            slot->newer.emplace_back(std::move(entry));
        }
        return slot;
    }

    void
    withdraw(const decltype(Work::inst) &inst)
    {
        if (oldest && oldest->inst == inst) {
            if (newer.empty()) {
                oldest.reset();
            } else {
                oldest.emplace(std::move(newer.front()));
                newer.erase(newer.begin());
            }
        } else {
            auto it = std::find_if(newer.begin(), newer.end(),
                [&](const Work &entry) { return entry.inst == inst; });
            panic_if(it == newer.end(), "Missing execution deadline");
            newer.erase(it);
        }
        if (!oldest && !dispatching) {
            detach();
            events.deschedule(this);
        }
    }

    void
    process() override
    {
        detach();
        ++stats.executionCallbacks;
        dispatching = true;
        // Reserve the exact position of the unprocessed suffix. If a
        // callback pushes a newer same-key or higher-priority event it
        // must run before we resume. Do not resort by instruction age.
        if (!newer.empty())
            events.schedule(this, curTick());
        while (oldest) {
            auto entry = std::move(newer.empty() ? *oldest : newer.back());
            if (newer.empty()) {
                oldest.reset();
                if (scheduled())
                    events.deschedule(this);
            } else {
                newer.pop_back();
            }
            ++stats.executionEndpoints;
            entry.process();
            if (oldest && events.getHead() != this) {
                ++stats.executionPreemptions;
                break;
            }
        }
        if (!oldest && scheduled())
            events.deschedule(this);
        dispatching = false;
    }
};

// The same producer can alternate between several deadlines (e.g. read
// right now, publish next edge). A single last-event pointer loses all
// opportunities to combine such alternating records. The event queue
// remains authoritative: a collision merely starts another batch. Each
// batch detaches only its own pointer, including after a cancellation.
template<class Work, class Counters>
class EndpointQueue
{
    using Batch = ExecutionBatch<Work, Counters>;
    std::array<Batch *, 8> buckets{};

  public:
    Batch *
    append(EventQueue &events, Counters &stats, Tick period, Tick when,
           Event::Priority priority, Work work)
    {
        assert(period);
        auto &slot = buckets[(when / period) % buckets.size()];
        return Batch::append(events, stats, slot, when, priority,
                             std::move(work));
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_EXECUTION_BATCH_HH__
