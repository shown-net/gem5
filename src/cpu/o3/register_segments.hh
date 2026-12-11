// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_REGISTER_SEGMENTS_HH__
#define __CPU_O3_REGISTER_SEGMENTS_HH__

#include <algorithm>
#include <cstdint>
#include <vector>

#include "base/logging.hh"
#include "cpu/reg_class.hh"

namespace gem5::o3
{

// One architectural register may refer to several physical versions. Masks
// are disjoint, cover all bits and describe where each physical value is
// used. The same physical register can supply several disjoint masks.
struct RegisterSegments
{
    struct Source { uint64_t mask; PhysRegIdPtr reg; };
    std::vector<Source> sources;

    explicit RegisterSegments(PhysRegIdPtr reg)
        : sources{{~uint64_t(0), reg}} {}

    RegisterSegments replace(uint64_t written, PhysRegIdPtr reg) const
    {
        panic_if(!written, "Empty register segment write");
        RegisterSegments next(reg);
        next.sources.clear();
        for (const auto &source : sources) {
            const uint64_t remaining = source.mask & ~written;
            if (remaining) next.sources.push_back({remaining, source.reg});
        }
        auto same = std::find_if(next.sources.begin(), next.sources.end(),
            [reg](const auto &source) { return source.reg == reg; });
        if (same == next.sources.end()) next.sources.push_back({written, reg});
        else same->mask |= written;
        return next;
    }

    std::vector<Source> select(uint64_t needed) const
    {
        std::vector<Source> result;
        for (const auto &source : sources)
            if (const uint64_t mask = source.mask & needed)
                result.push_back({mask, source.reg});
        return result;
    }

    bool whole() const { return sources.size() == 1; }
};

} // namespace gem5::o3
#endif
