// SPDX-License-Identifier: BSD-3-Clause
#include "arch/x86/paging_structure_cache.hh"

#include <algorithm>

namespace gem5::X86ISA
{

PagingStructureCache::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(lookups, statistics::units::Count::get(), "Upper-prefix cache queries"),
      ADD_STAT(misses, statistics::units::Count::get(), "Queries requiring the root walk"),
      ADD_STAT(fills, statistics::units::Count::get(), "Validated upper-prefix fills"),
      ADD_STAT(invalidated, statistics::units::Count::get(), "Prefix entries removed by invalidation"),
      ADD_STAT(hits, statistics::units::Count::get(), "Hits by cached upper paging level")
{
    hits.init(3);
    hits.subname(0, "pml4");
    hits.subname(1, "pdp");
    hits.subname(2, "pd");
}

PagingStructureCache::PagingStructureCache(const X86PagingStructureCacheParams &p)
    : SimObject(p), stats(this)
{}

bool
PagingStructureCache::lookup(uint64_t cr3, uint64_t cr4, uint64_t efer,
                            uint16_t pcid, Addr address, Prefix &result)
{
    ++stats.lookups;
    for (int level = 2; level >= 0; --level) {
        const Addr tag = (address & mask(48)) >> shift(level);
        const SprPagingSet set(level, tag);
        for (unsigned i = 0; i < set.ways(); ++i) {
            const auto &p = slots[set.first() + i];
            if (p && p->matches(cr3, cr4, efer, pcid, tag)) {
                result = *p;
                set.touch(directions[set.index], i);
                ++stats.hits[level];
                return true;
            }
        }
    }
    ++stats.misses;
    return false;
}

void
PagingStructureCache::insert(Prefix prefix)
{
    const SprPagingSet set(prefix.level, prefix.tag);
    auto &bits = directions[set.index];
    unsigned way = set.victim(bits);
    // A second walk may fill the same prefix while a PTE is in
    // flight. Update that slot even if another way is invalid.
    for (unsigned i = 0; i < set.ways(); ++i) {
        const auto &p = slots[set.first() + i];
        if (p && p->matches(prefix.cr3, prefix.cr4, prefix.efer,
                            prefix.pcid, prefix.tag)) {
            way = i;
            break;
        }
        if (!p && slots[set.first() + way])
            way = i;
    }
    slots[set.first() + way] = std::move(prefix);
    set.touch(bits, way);
    ++stats.fills;
}

void
PagingStructureCache::invalidate(int pcid, std::optional<Addr> address)
{
    for (auto &p : slots) {
        if (p && (pcid < 0 || p->pcid == pcid) &&
            (!address || p->tag == ((*address & mask(48)) >> shift(p->level)))) {
            p.reset();
            ++stats.invalidated;
        }
    }
}

} // namespace gem5::X86ISA
