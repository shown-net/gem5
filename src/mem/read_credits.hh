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

    const unsigned capacity;
    unsigned requests = 0;
    std::deque<Tick> commands;
    std::vector<Packet> returns;
    Residence rpqTime, returnTime;

  public:
    explicit ReadCredits(unsigned slots) : capacity(slots) {}

    bool enabled() const { return capacity != 0; }
    bool full() const { return enabled() && returns.size() == capacity; }
    unsigned pending() const { return requests; }
    size_t reserved() const { return returns.size(); }
    size_t planned() const { return commands.size(); }
    Tick next() const { return commands.empty() ? MaxTick : commands.front(); }
    Tick rpqTicks(Tick now) const { return rpqTime.sample(now, requests); }
    Tick returnTicks(Tick now) const
    { return returnTime.sample(now, returns.size()); }

    void
    admit(Tick now)
    {
        assert(enabled());
        rpqTime.close(now, requests);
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
    reserve(Tick now, Packet pkt)
    {
        assert(enabled() && requests > planned());
        if (owns(pkt))
            return true;
        if (full())
            return false;
        returnTime.close(now, returns.size());
        returns.push_back(pkt);
        return true;
    }

    void
    plan(Tick when)
    {
        assert(requests > planned() && !returns.empty());
        assert(commands.empty() || when >= commands.back());
        commands.push_back(when);
    }

    unsigned
    issue(Tick now)
    {
        const auto before = requests;
        while (!commands.empty() && commands.front() <= now) {
            assert(requests);
            rpqTime.close(commands.front(), requests);
            --requests;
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
            returns[index] = returns.back();
            returns.pop_back();
            released = true;
        }
        return true;
    }
};

} // namespace gem5::memory

#endif // __MEM_READ_CREDITS_HH__
