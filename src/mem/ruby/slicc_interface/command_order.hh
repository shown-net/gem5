// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_SLICC_INTERFACE_COMMAND_ORDER_HH__
#define __MEM_RUBY_SLICC_INTERFACE_COMMAND_ORDER_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <vector>

#include "base/types.hh"

namespace gem5::ruby
{

// The message and its data stay in the directory until the memory port
// accepts them. Each lane exposes only its oldest command. Reads and
// writes share a launch interval and remain live until the reply.
class CommandOrder
{
  public:
    enum Kind { Read, Write };

  private:
    struct Head
    {
        Tick arrived = MaxTick;
        Tick ready = MaxTick;
        Kind kind = Read;
    };
    std::vector<Head> heads;
    std::array<unsigned, 2> live{};
    unsigned cursor = 0;
    unsigned pending = 0;
    Tick freeAt = 0;

  public:
    explicit CommandOrder(unsigned lanes) : heads(lanes)
    {
        assert(lanes);
    }

    bool
    offer(unsigned lane, Kind kind, Tick when)
    {
        auto &head = heads.at(lane);
        if (head.arrived == MaxTick) {
            ++pending;
            head.arrived = when;
            head.kind = kind;
        }
        assert(head.kind == kind);
        if (head.ready != MaxTick)
            return false;
        head.ready = when;
        return true;
    }

    Tick
    next() const
    {
        if (!pending)
            return MaxTick;
        Tick due = MaxTick;
        for (const auto &head : heads)
            due = std::min(due, head.ready);
        return std::max(due, freeAt);
    }

    unsigned queued() const { return pending; }
    unsigned outstanding(Kind k) const { return live[k]; }
    bool empty() const { return !pending && !live[Read] && !live[Write]; }

    void
    complete(Kind kind)
    {
        assert(live[kind]);
        --live[kind];
    }

    // A refusal parks just this lane until recvReqRetry. It consumes
    // no issue slot. A successful transfer closes
    // the edge even when another arrival is observed in the same tick.
    template<class Send>
    bool
    arbitrate(Tick now, Tick next_edge, Tick next_slot, Send send)
    {
        assert(next_edge > now && next_slot >= next_edge);
        if (now < freeAt)
            return false;
        freeAt = next_edge;
        // Compare only eligible directory heads. A real retry preserves
        // the original arrival. Equal ages use the local grant cursor.
        for (;;) {
            unsigned lane = 0;
            Tick oldest = MaxTick;
            for (unsigned i = 0; i < heads.size(); ++i) {
                const unsigned candidate = (cursor + i) % heads.size();
                const auto &h = heads[candidate];
                if (h.ready <= now && h.arrived < oldest) {
                    lane = candidate;
                    oldest = h.arrived;
                }
            }
            if (oldest == MaxTick)
                break;
            auto &head = heads[lane];
            head.ready = MaxTick;
            if (!send(lane, head.kind, now - head.arrived))
                continue;
            ++live[head.kind];
            head = {};
            --pending;
            cursor = (lane + 1) % heads.size();
            freeAt = next_slot;
            return true;
        }
        return false;
    }
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_SLICC_INTERFACE_COMMAND_ORDER_HH__
