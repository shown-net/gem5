// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PORT_BINDING_HH__
#define __CPU_O3_PORT_BINDING_HH__

#include <array>
#include <bit>
#include <cassert>
#include <cstdint>

#include "base/logging.hh"

namespace gem5::o3
{

// Only a successful grant advances the shared rotation. Queueing, failed
// path probes, replay and squash have no effect on port availability.
class IssuePorts
{
    static constexpr unsigned Count = 12;
    std::array<uint8_t, 1u << Count> next{};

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

    unsigned choose(uint16_t candidates, uint16_t eligible) const
    {
        assert(eligible && !(eligible & ~candidates));
        return first(eligible, start(candidates));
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
