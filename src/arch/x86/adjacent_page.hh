// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_ADJACENT_PAGE_HH__
#define __ARCH_X86_ADJACENT_PAGE_HH__

#include <algorithm>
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
    };

    const unsigned entries;
    uint64_t epoch = 0;
    std::vector<Candidate> pending; // oldest first

  public:
    explicit AdjacentPage(unsigned size) : entries(size) {}

    bool enabled() const { return entries != 0; }

    std::optional<Addr>
    observe(Addr va, uint64_t pcid, uint64_t generation)
    {
        constexpr Addr limit = Addr{1} << 47;
        constexpr Addr pageSize = 4096;
        const Addr line = va >> 6;
        const unsigned offset = line & 63;
        const bool forward = offset == 52 || offset == 53;
        if (!enabled() || va >= limit ||
            (!forward && offset != 11 && offset != 10))
            return {};

        if (generation != epoch) {
            pending.clear();
            epoch = generation;
        }

        const Addr page = va & ~(pageSize - 1);
        if (forward ? page == limit - pageSize : page == 0)
            return {};

        const Addr trigger = (page >> 6) + (forward ? 53 : 10);
        const auto it = std::find_if(pending.begin(), pending.end(),
            [=](const Candidate &c) {
                return c.line == trigger && c.pcid == pcid;
            });

        if (line == trigger) {
            if (it == pending.end())
                return {};
            pending.erase(it);
            return forward ? page + pageSize : page - pageSize;
        }

        // Reobserving a first line refreshes one entry. Forward and
        // backward streams compete for the same bounded history.
        if (it != pending.end())
            pending.erase(it);
        else if (pending.size() == entries)
            pending.erase(pending.begin());
        pending.push_back({trigger, pcid});
        return {};
    }
};

} // namespace gem5::X86ISA
#endif
