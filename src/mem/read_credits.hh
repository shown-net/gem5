// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_READ_CREDITS_HH__
#define __MEM_READ_CREDITS_HH__

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <deque>
#include <vector>

#include "base/types.hh"

namespace gem5::memory
{

// A reservation covers one response packet, including all its fragments.
// RPQ entries, in contrast, are per DRAM burst. Moving a burst from the
// scheduler to the data queue changes neither its admission credit nor the
// downstream obligation. Only a CAS edge or an accepted response does.
template<class Packet>
class ReadCredits
{
    struct Residence
    {
        Tick last = 0;
        Tick area = 0;

        Tick
        sample(Tick now, size_t live) const
        {
            assert(now >= last);
            return area + (now - last) * live;
        }

        void
        close(Tick now, size_t live)
        {
            area = sample(now, live);
            last = now;
        }
    };

    // The iMC's RDB activity covers both pseudo-channels. The reservation
    // limits and ownership lists remain local to their respective queues.
    struct Activity
    {
        size_t live = 0;
        Residence entries, active;

        void
        close(Tick cycle)
        {
            entries.close(cycle, live);
            active.close(cycle, live != 0);
        }
    } activity;
    Activity *channel;
    const unsigned capacity;
    unsigned requests = 0;
    struct Command
    {
        Tick edge;
        bool allocate, underfill;
    };
    std::deque<Command> commands;
    unsigned plannedRequests = 0;
    uint64_t allocations = 0;
    std::vector<Packet> returns;
    Residence rpqTime, returnTime, rpqClocks;
    const Tick clockPeriod;

  public:
    explicit ReadCredits(unsigned slots, Tick period = 1,
                         ReadCredits *first = nullptr)
        : channel(first ? &first->activity : &activity), capacity(slots),
          clockPeriod(period)
    {
        assert(period && (!first || first->clockPeriod == period));
    }

    bool enabled() const { return capacity != 0; }
    bool full() const { return enabled() && returns.size() == capacity; }
    unsigned pending() const { return requests; }
    size_t reserved() const { return returns.size(); }
    size_t planned() const { return plannedRequests; }
    uint64_t inserts() const { return allocations; }
    Tick next() const { return commands.empty() ? MaxTick : commands.front().edge; }
    Tick rpqTicks(Tick now) const { return rpqTime.sample(now, requests); }
    Tick rpqCycles(Tick now) const
    { return rpqClocks.sample(now / clockPeriod, requests); }
    Tick returnTicks(Tick now) const
    { return returnTime.sample(now, returns.size()); }
    Tick occupancy(Tick now) const
    { return channel->entries.sample(now / clockPeriod, channel->live); }
    Tick nonempty(Tick now) const
    { return channel->active.sample(now / clockPeriod, channel->live != 0); }

    void
    admit(Tick now)
    {
        assert(enabled());
        rpqTime.close(now, requests);
        rpqClocks.close(now / clockPeriod, requests);
        ++requests;
    }

    bool
    owns(Packet pkt) const
    {
        return std::find(returns.begin(), returns.end(), pkt) != returns.end();
    }

    // Another burst of a split request can make progress even when it
    // owns the last slot. Never reserve space for write-queue bypasses.
    bool
    reserve(Tick now, Packet pkt, bool underfill = false)
    {
        assert(enabled() && (underfill || requests > planned()));
        if (owns(pkt))
            return true;
        if (full())
            return false;
        returnTime.close(now, returns.size());
        returns.push_back(pkt);
        return true;
    }

    void
    plan(Tick when, bool first = true, bool underfill = false)
    {
        assert((underfill || requests > planned()) && !returns.empty());
        assert(commands.empty() || when >= commands.back().edge);
        commands.push_back({when, first, underfill});
        plannedRequests += !underfill;
    }

    unsigned
    issue(Tick now)
    {
        const auto before = requests;
        while (next() <= now && !commands.empty()) {
            const auto &cmd = commands.front();
            // Downstream capacity was reserved at scheduling. Actual RDB
            // residency starts when the first read CAS reaches the bus.
            if (cmd.allocate) {
                channel->close(cmd.edge / clockPeriod);
                ++channel->live;
                ++allocations;
            }
            if (!cmd.underfill) {
                assert(requests && plannedRequests);
                rpqTime.close(cmd.edge, requests);
                rpqClocks.close(cmd.edge / clockPeriod, requests);
                --requests;
                --plannedRequests;
            }
            commands.pop_front();
        }
        return before - requests;
    }

    // The receiver can dispose of the packet inside send(). Look up its
    // slot before the call and never inspect the packet after handover.
    template<class Send>
    bool
    sendResponse(Tick now, Packet pkt, Send send, bool &released)
    {
        const auto it = std::find(returns.begin(), returns.end(), pkt);
        const size_t index = it - returns.begin();
        const bool held = it != returns.end();
        released = false;
        if (!send())
            return false;
        if (held) {
            returnTime.close(now, returns.size());
            channel->close(now / clockPeriod);
            assert(channel->live);
            --channel->live;
            returns[index] = returns.back();
            returns.pop_back();
            released = true;
        }
        return true;
    }
};

} // namespace gem5::memory

#endif // __MEM_READ_CREDITS_HH__
