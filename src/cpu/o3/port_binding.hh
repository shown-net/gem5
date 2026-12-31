// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PORT_BINDING_HH__
#define __CPU_O3_PORT_BINDING_HH__

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>

#include "base/logging.hh"

namespace gem5::o3
{

// One snapshot for a selection. Prefer leaving a narrowly constrained
// port free when a wider action can use an alternative. A hint never
// reserves a port, narrows the legal mask or consumes a rotation turn.
struct PortDemand
{
    // One route (multiply), two (shift), three (scaled address).
    static constexpr unsigned Count = 12;
    static constexpr unsigned Levels = 3;
    std::array<uint16_t, Levels> byWidth{};

    bool tracks(uint16_t mask) const
    {
        assert(mask < (1u << Count));
        return mask && unsigned(std::popcount(mask)) <= Levels;
    }

    void observe(uint16_t mask)
    {
        if (tracks(mask))
            byWidth[std::popcount(mask) - 1] |= mask;
    }

    uint16_t preferred(uint16_t eligible) const
    {
        for (const auto ports : byWidth) {
            const uint16_t alternatives = eligible & ~ports;
            if (alternatives)
                eligible = alternatives;
        }
        return eligible;
    }
};

// Only a resident with no alternate route influences future selections.
// Multi-route demand comes from the ready heads in this cycle.
class ResidentPorts
{
    std::array<unsigned, PortDemand::Count> counts{};

  public:
    PortDemand snapshot() const
    {
        PortDemand demand;
        for (unsigned i = 0; i < counts.size(); ++i)
            if (counts[i])
                demand.observe(1u << i);
        return demand;
    }

    uint16_t arrive(uint16_t mask)
    {
        if (!std::has_single_bit(mask))
            return 0;
        ++counts.at(std::countr_zero(mask));
        return mask;
    }

    void release(uint16_t mask)
    {
        if (!mask)
            return;
        auto &count = counts.at(std::countr_zero(mask));
        assert(std::has_single_bit(mask) && count);
        --count;
    }
};

// Only a successful grant advances the shared rotation. Queueing, failed
// path probes, replay and squash have no effect on port availability.
class IssuePorts
{
    static constexpr unsigned Count = PortDemand::Count;
    std::array<uint8_t, 1u << Count> next{};
    PortDemand demand;

  public:
    static uint16_t
    fusedPorts(uint16_t producer, uint16_t branch)
    {
        const uint16_t shared = producer & branch;
        panic_if(!shared, "No shared port for fused producer %#x, branch %#x",
                 producer, branch);
        return shared;
    }

    unsigned start(uint16_t candidates) const
    {
        assert(candidates && candidates < next.size());
        return next[candidates];
    }

    static unsigned first(uint16_t eligible, unsigned start)
    {
        assert(eligible && start < Count);
        const unsigned tail = eligible & (~0u << start);
        return std::countr_zero(tail ? tail : unsigned(eligible));
    }

    void setDemand(PortDemand snapshot) { demand = snapshot; }

    unsigned preferred(uint16_t eligible, unsigned start) const
    {
        return first(demand.preferred(eligible), start);
    }

    unsigned choose(uint16_t candidates, uint16_t eligible) const
    {
        assert(eligible && !(eligible & ~candidates));
        return preferred(eligible, start(candidates));
    }

    void grant(uint16_t candidates, unsigned port)
    {
        assert(port < Count && candidates < next.size() &&
               (candidates & (1u << port)));
        if (!std::has_single_bit(candidates))
            next[candidates] = (port + 1) % Count;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_PORT_BINDING_HH__
