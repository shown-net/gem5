// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_FLAG_ENTRIES_HH__
#define __CPU_O3_FLAG_ENTRIES_HH__

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <vector>

#include "base/logging.hh"

namespace gem5::o3
{

// Data and standalone flags share the ordinary result budget. An
// arithmetic projection with a separate flag action only consumes
// combined capacity. Its GPR keeps the reference to its base entry.
// Use the ZAPS version as the owner, just as for a standalone TEST.
class FlagEntries
{
    enum class Kind : uint8_t { None, Ordinary, Projected };
    std::vector<Kind> owners;
    unsigned extra = 0;
    unsigned ordinary = 0;
    unsigned projected = 0;

  public:
    void init(unsigned fragments, unsigned additional)
    {
        owners.resize(fragments);
        extra = additional;
    }

    bool supportsProjection() const { return !owners.empty(); }

    // free is the count after data allocations, before flag allocations.
    unsigned available(unsigned free) const
    {
        const unsigned used = ordinary + (projected - std::min(extra, projected));
        assert(free >= used);
        return free - used;
    }

    bool fits(unsigned free, unsigned data, unsigned split) const
    {
        return data <= available(free) &&
            uint64_t(data) + split + ordinary + projected <=
            uint64_t(free) + extra;
    }

    void allocate(unsigned index, unsigned free, bool split)
    {
        if (owners.empty())
            return;
        panic_if(owners[index] != Kind::None || !fits(free, !split, split),
                 "No available entry for flags result");
        owners[index] = split ? Kind::Projected : Kind::Ordinary;
        ++(split ? projected : ordinary);
    }

    void release(unsigned index)
    {
        if (owners.empty() || owners[index] == Kind::None)
            return;
        auto &count = owners[index] == Kind::Projected ? projected : ordinary;
        assert(count);
        --count;
        owners[index] = Kind::None;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_FLAG_ENTRIES_HH__
