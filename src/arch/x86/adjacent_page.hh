// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_ADJACENT_PAGE_HH__
#define __ARCH_X86_ADJACENT_PAGE_HH__

#include <cstdint>
#include <optional>

#include "base/types.hh"

namespace gem5::X86ISA
{

// One stream of translated reads, in observed order. A line change
// establishes direction. More words on the same line can confirm a run
// but a single busy line cannot establish direction on its own.
class AdjacentPage
{
    Addr last = 0;
    uint64_t epoch = 0;
    unsigned samples = 0;
    int direction = 0;

  public:
    std::optional<Addr>
    observe(Addr va, uint64_t generation, unsigned minimum)
    {
        constexpr unsigned lines = 64;
        const Addr page = va & ~Addr{4095};
        const Addr line = va >> 6;
        const int offset = line % lines;
        const int delta = offset - int(last % lines);
        const bool start = !samples || generation != epoch ||
            line / lines != last / lines || delta > 1 || delta < -1;
        last = line;
        epoch = generation;
        if (start) {
            samples = 1;
            direction = 0;
            return {};
        }

        if (delta) {
            if (direction && delta != direction)
                samples = 1;
            direction = delta;
        } else if (samples >= minimum) {
            return {}; // Already considered this line.
        }
        if (samples < minimum)
            ++samples;
        if (samples < minimum)
            return {};

        // Trigger at the observed crossing, not at every subsequent line.
        // Limit requests to the same canonical user range.
        constexpr Addr limit = Addr{1} << 47;
        if (page >= limit)
            return {};
        if (offset == 53 && direction == 1 && page < limit - 4096)
            return page + 4096;
        if (offset == 10 && direction == -1 && page >= 4096)
            return page - 4096;
        return {};
    }
};

} // namespace gem5::X86ISA
#endif
