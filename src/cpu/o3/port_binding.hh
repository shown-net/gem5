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
#include "base/types.hh"
#include "cpu/instruction_action.hh"

namespace gem5::o3
{

// Decide ownership before choosing a lane. A narrow ALU producer uses
// the native unit route, but owns the same branch grant as a wide ALU.
struct PortRequest
{
    ExecutionService service;
    bool routed = false;
    bool branchFamily = false;
    bool fusedLeader = false;
    bool fusedFollower = false;

    bool
    eligible() const
    {
        return !fusedFollower && (routed ||
            (fusedLeader && service == ExecutionService::IntegerAlu) ||
            service == ExecutionService::Branch ||
            service == ExecutionService::VectorInsert ||
            service == ExecutionService::VectorExtract);
    }

    bool
    branch() const
    {
        return fusedLeader || branchFamily ||
            service == ExecutionService::Branch;
    }

    static uint16_t
    fusedPorts(uint16_t producer, uint16_t branch)
    {
        const uint16_t shared = producer & branch;
        panic_if(!shared, "No shared port for fused producer %#x, branch %#x",
                 producer, branch);
        return shared;
    }
};

// A selected mask alone cannot distinguish a single legal lane or a
// branch from an ordinary operation bound to the same lane.
struct PortBinding
{
    uint16_t mask = 0;
    bool exclusive = false;
    bool branch = false;
};

// One record per scheduler port. A reservation owns its single bit until
// normal release or squash. All positions on an edge see the same counts.
class PortBacklog
{
    std::array<unsigned, 12> pending{};
    std::array<unsigned, 12> readyNonBranches{};
    std::array<unsigned, 12> opening{};
    Tick assignedAt = MaxTick;
    std::array<uint8_t, 1u << 12> next{};
    uint8_t branchCursor = 6;
    Tick lastBranch = MaxTick;
    std::array<unsigned, 12> exclusive{};
    uint16_t constrained = 0;
    const unsigned slack;
    const unsigned uncontestedSlack;

    void
    open(Tick now)
    {
        assignedAt = now;
        constrained = 0;
        for (unsigned port = 0; port < opening.size(); ++port) {
            // Ready work with a single legal lane still pins that lane.
            // Use the larger bound because an exclusive operation may
            // itself be waiting for operands.
            opening[port] = std::max(pending[port] - readyNonBranches[port],
                                     exclusive[port]);
            if (exclusive[port])
                constrained |= 1u << port;
        }
    }

    unsigned
    choose(uint16_t candidates, uint16_t choices, Tick now, Tick branchPeriod)
    {
        // Alternate assignments in each route independently. In particular
        // a chain of single-port operations must not restart the rotation.
        // An isolated branch favours port 6. Adjacent branch groups
        // keep both lanes in rotation independently of other routes.
        auto &start = branchPeriod ? branchCursor : next[candidates];
        if (branchPeriod) {
            if (lastBranch == MaxTick || now - lastBranch > branchPeriod)
                start = 6;
            lastBranch = now;
        }
        const uint16_t above = choices & (~0u << start);
        const unsigned port = std::countr_zero(above ? above : choices);
        start = port + 1;
        return port;
    }

  public:
    PortBacklog(unsigned extra, unsigned uniform)
        : slack(extra), uncontestedSlack(uniform)
    {}

    PortBinding
    reserve(Tick now, uint16_t candidates, bool resident = false,
            Tick branchPeriod = 0)
    {
        if (!candidates)
            return {};
        assert(candidates < (1u << pending.size()));
        if (assignedAt != now)
            open(now);
        unsigned port = std::countr_zero(candidates);
        uint16_t choices = candidates;
        const bool fixed = std::has_single_bit(candidates);
        if (fixed) {
            ++exclusive[port];
        } else {
            const unsigned tolerance = (candidates & constrained) ?
                slack : uncontestedSlack;
            auto minimum = opening[port];
            for (auto mask = candidates; mask; mask &= mask - 1)
                minimum = std::min(minimum, opening[std::countr_zero(mask)]);
            choices = 0;
            for (auto mask = candidates; mask; mask &= mask - 1) {
                const auto p = std::countr_zero(mask);
                if (opening[p] - minimum <= tolerance)
                    choices |= 1u << p;
            }
            port = choose(candidates, choices, now, branchPeriod);
        }
        ++pending[port];
        const PortBinding binding{
            uint16_t(1u << port), fixed, branchPeriod != 0};
        if (resident)
            setCandidate(binding, true);
        return binding;
    }

    // A bound branch still needs its chosen lane after entering the
    // ready heap. Keep it in pending pressure until its IQ claim ends.
    // A one-pass load prediction is a separate offer, never a resident.
    // A suspended instruction may stay in the heap without a binding.
    void
    setCandidate(const PortBinding &binding, bool entering)
    {
        assert(std::has_single_bit(binding.mask));
        if (binding.branch)
            return;
        const auto port = std::countr_zero(binding.mask);
        auto &count = readyNonBranches[port];
        panic_if(entering ? count >= pending[port] : !count,
                 "Unbalanced ready membership on port %d", port);
        if (entering)
            ++count;
        else
            --count;
    }

    void
    release(PortBinding &binding, bool resident = false)
    {
        const auto assigned = binding.mask;
        assert(std::has_single_bit(assigned));
        const auto port = std::countr_zero(assigned);
        if (resident)
            setCandidate(binding, false);
        auto &count = pending[port];
        panic_if(count <= readyNonBranches[port],
                 "Unbalanced IQ port membership");
        --count;
        if (binding.exclusive) {
            panic_if(!exclusive[port], "Unbalanced exclusive port claim");
            --exclusive[port];
        }
        binding = {};
    }

    bool empty() const
    {
        const auto occupied = [](auto count) { return count; };
        return std::none_of(pending.begin(), pending.end(), occupied) &&
               std::none_of(exclusive.begin(), exclusive.end(), occupied);
    }
};

} // namespace gem5::o3
#endif // __CPU_O3_PORT_BINDING_HH__
