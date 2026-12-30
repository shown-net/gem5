// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_EDGE_TIMING_HH__
#define __CPU_O3_EDGE_TIMING_HH__

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "base/bitfield.hh"
#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// Reset service width only on an actual edge change. Multiple arrivals
// (or a second cutoff) on one cycle share what remains of that edge.
struct EdgeBudget
{
    unsigned width = 0;
    unsigned used = 0;
    Cycles cycle{0};

    unsigned
    take(Cycles now, size_t requested)
    {
        if (now != cycle) {
            cycle = now;
            used = 0;
        }
        const auto cost = std::min<size_t>(width - used, requested);
        used += cost;
        return cost;
    }

    bool available(Cycles now) const { return width && (cycle != now || used < width); }
    bool grant(Cycles now) { return take(now, 1) != 0; }
};

// A forward target outside the current 32-byte search window can
// steer a second region. Count the branch byte in the first window.
inline bool
canPairTarget(Addr branch, Addr target)
{
    return target > branch && target - branch > 32 &&
           (branch >> 6) != (target >> 6);
}

// A candidate restriction on the *next* BAC lookup. The branch's own
// visibility and the already consumed FTQ entry are not changed. Test
// aligned region identity, not just displacement or opcode length.
inline uint64_t
nextTargetLookup(uint64_t now, uint64_t earliest, Addr branch, Addr target,
                 unsigned region, Cycles interval)
{
    if (!region || (branch ^ target) >= region)
        return earliest;
    return std::max(earliest, now + uint64_t(interval));
}

// All deadlines are absolute ticks. Recompute a cycle-based front-end
// deadline at the owning clock when an edge or clock changes.
struct PipelineDeadlines
{
    // A snapshot can cut an open wait more than once. Charge only
    // complete edges strictly before the next callback or observation.
    static uint64_t
    skippedBefore(uint64_t &last, uint64_t before)
    {
        if (before <= last || before - last == 1)
            return 0;
        const auto elapsed = before - last - 1;
        last = before - 1;
        return elapsed;
    }

    Tick frontend = MaxTick;
    Tick allocation = MaxTick;
    Tick dispatch = MaxTick;
    Tick selection = MaxTick;
    Tick completion = MaxTick;
    Tick execution = MaxTick;
    Tick retirement = MaxTick;
    Tick delivery = MaxTick;

    // A response, interrupt or drain can pull a parked core forward,
    // but cannot reopen selection. A clock change also invalidates an
    // earlier reservation that no longer lies on an edge.
    static Tick
    wake(Tick reserved, Tick edge, Tick period, bool closed,
         bool changed_clock = false)
    {
        const Tick open = closed ? edge + period : edge;
        return changed_clock ? open : std::min(reserved, open);
    }

    Tick
    next(Tick first_edge) const
    {
        return std::max(first_edge,
            std::min({frontend, allocation, dispatch, selection, completion,
                      execution, retirement, delivery}));
    }
};

// A bound action can have multiple inputs and independently visible
// outputs. Sample the path for each referenced input exactly once on
// the successful read. All edges and the execution floor use one clock.
template<class Destinations, class Edges, class Sample>
void
operandDeadlines(Destinations &outputs, Tick grant, unsigned execution_cycles,
                 Tick period, const Edges &edges, Sample sample)
{
    panic_if(outputs.empty() || outputs.size() > 64,
             "Invalid operand-edge output count");
    for (auto &output : outputs)
        output.deadline = grant + execution_cycles * period;
    std::array<Tick, 64> inputs;
    uint64_t sampled = 0;
    for (const auto &edge : edges) {
        Tick latest = 0;
        for (auto mask = edge.inputs; mask; mask &= mask - 1) {
            const auto src = findLsbSet(mask);
            const uint64_t bit = uint64_t(1) << src;
            if (!(sampled & bit)) {
                inputs[src] = sample(src);
                panic_if(inputs[src] > grant,
                         "Unavailable operand in granted edge action");
                sampled |= bit;
            }
            latest = std::max(latest, inputs[src]);
        }
        const Tick due = latest + edge.latency * period;
        for (auto mask = edge.outputs; mask; mask &= mask - 1) {
            const auto index = findLsbSet(mask);
            panic_if(index >= outputs.size(), "Unbound output in operand edge");
            auto &time = outputs[index].deadline;
            time = std::max(time, due);
        }
    }
}

} // namespace gem5::o3

#endif // __CPU_O3_EDGE_TIMING_HH__
