// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_STORE_ADDRESS_CHECK_HH__
#define __CPU_O3_STORE_ADDRESS_CHECK_HH__

#include <algorithm>
#include <cassert>
#include <vector>

#include "base/types.hh"

namespace gem5::o3
{

// Reduce older SQ grants at one load attempt. SQ order need not agree
// with the order of address generation. No state survives a new attempt.
class StoreAddressCheck
{
  private:
    const Tick now;
    const Tick compare;
    const Tick visibility;
    Tick alias = 0;
    Tick publication = 0;
    std::vector<std::pair<Tick, Addr>> grants;

  public:
    StoreAddressCheck(Tick tick, Tick compare_delay, Tick publication_delay)
        : now(tick), compare(compare_delay), visibility(publication_delay)
    {}

    // Only consider lines in the comparison and publication stages.
    bool
    recent(Tick grant) const
    {
        return grant != MaxTick && grant <= now &&
            now - grant < std::max(compare, visibility);
    }

    void
    observe(Tick grant, Addr line, bool overlap, bool delayed_translation)
    {
        assert(recent(grant));
        if (overlap && now - grant < compare)
            alias = std::max(alias, grant + compare);

        // A long translation already exposed the offset. Its physical
        // comparison above is still required when the bytes overlap.
        if (now - grant >= visibility || delayed_translation)
            return;
        for (const auto &[tick, first] : grants) {
            if (tick != grant)
                continue;
            if (first != line)
                publication = std::max(publication, grant + visibility);
            return;
        }
        grants.emplace_back(grant, line);
    }

    Tick aliasReady() const { return alias; }

    // Same-line writes share a negative check. Two new addresses
    // competing across lines consume the publication path under SSBD.
    Tick publicationReady() const { return publication; }
};

} // namespace gem5::o3

#endif
