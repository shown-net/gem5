// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_ADJACENT_PAGE_HH__
#define __ARCH_X86_ADJACENT_PAGE_HH__

#include <cstdint>
#include <optional>
#include <vector>

#include "base/types.hh"

namespace gem5::X86ISA
{

// Keep the expected second lines of directional pairs. An unrelated load
// cannot train or cancel a pair, even when it is on the same page.
class AdjacentPage
{
    struct Candidate
    {
        Addr line;
        uint64_t pcid;
        uint64_t ready;
        uint64_t copy;
        bool triggered;
    };

    const unsigned entries;
    const unsigned width;
    const uint64_t pairCycles;
    uint64_t lastCycle = 0;
    unsigned observed = 0;
    unsigned displaced = 0;
    uint64_t epoch = 0;
    std::vector<Candidate> history; // oldest first-line observation first

  public:
    explicit AdjacentPage(unsigned size, unsigned observations = 0,
                          uint64_t delay = 0)
        : entries(size), width(observations), pairCycles(delay)
    {}

    bool enabled() const { return entries != 0; }

    static bool
    directionalLine(Addr va)
    {
        const unsigned offset = (va >> 6) & 63;
        return offset == 52 || offset == 53 || offset == 11 || offset == 10;
    }

    std::optional<Addr>
    observe(Addr va, uint64_t pcid, uint64_t generation,
            std::optional<uint64_t> cycle = {}, uint64_t copy = 0,
            std::optional<uint64_t> grant = {});
};

} // namespace gem5::X86ISA
#endif
