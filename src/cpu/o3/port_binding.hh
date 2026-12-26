// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PORT_BINDING_HH__
#define __CPU_O3_PORT_BINDING_HH__

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <random>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// One record per scheduler port. A reservation owns its single bit until
// normal release or squash. All positions on an edge see the same counts.
class PortBacklog
{
    std::array<unsigned, 12> pending{};
    std::array<unsigned, 12> residents{};
    std::array<unsigned, 12> opening{};
    Tick assignedAt = MaxTick;
    std::minstd_rand stream;
    const unsigned slack;

    void
    open(Tick now)
    {
        assignedAt = now;
        for (unsigned port = 0; port < opening.size(); ++port)
            opening[port] = pending[port] - residents[port];
    }

    unsigned
    choose(uint16_t choices)
    {
        // Sample ranks in the mask using this core's own fixed stream.
        if (!std::has_single_bit(choices)) {
            auto rank = uint64_t(stream() - stream.min()) *
                std::popcount(choices) / (stream.max() - stream.min() + 1);
            while (rank) {
                choices &= choices - 1;
                --rank;
            }
        }
        return std::countr_zero(choices);
    }

  public:
    explicit PortBacklog(unsigned extra) : slack(extra) {}

    uint16_t
    reserve(Tick now, uint16_t candidates, bool resident = false)
    {
        if (!candidates)
            return 0;
        assert(candidates < (1u << pending.size()));
        if (assignedAt != now)
            open(now);
        unsigned port = std::countr_zero(candidates);
        if (!std::has_single_bit(candidates)) {
            auto minimum = opening[port];
            for (auto mask = candidates; mask; mask &= mask - 1)
                minimum = std::min(minimum, opening[std::countr_zero(mask)]);
            uint16_t choices = 0;
            for (auto mask = candidates; mask; mask &= mask - 1) {
                const auto p = std::countr_zero(mask);
                if (opening[p] - minimum <= slack)
                    choices |= 1u << p;
            }
            port = choose(choices);
        }
        ++pending[port];
        if (resident)
            setCandidate(1u << port, true);
        return 1u << port;
    }

    // Count membership of a bound operation in the ordinary ready heap.
    // A one-pass load prediction is a separate offer, never a resident.
    // A suspended instruction may stay in the heap without a binding.
    void
    setCandidate(uint16_t assigned, bool entering)
    {
        assert(std::has_single_bit(assigned));
        const auto port = std::countr_zero(assigned);
        auto &count = residents[port];
        panic_if(entering ? count >= pending[port] : !count,
                 "Unbalanced ready membership on port %d", port);
        if (entering)
            ++count;
        else
            --count;
    }

    void
    release(uint16_t assigned, bool resident = false)
    {
        assert(std::has_single_bit(assigned));
        const auto port = std::countr_zero(assigned);
        if (resident)
            setCandidate(assigned, false);
        auto &count = pending[port];
        panic_if(count <= residents[port], "Unbalanced IQ port membership");
        --count;
    }

    bool empty() const
    {
        return std::none_of(pending.begin(), pending.end(),
                            [](auto count) { return count; });
    }
};

} // namespace gem5::o3
#endif // __CPU_O3_PORT_BINDING_HH__
