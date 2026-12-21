// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_PAGING_STRUCTURE_CACHE_HH__
#define __ARCH_X86_PAGING_STRUCTURE_CACHE_HH__

#include <array>
#include <optional>

#include "arch/x86/pagetable.hh"
#include "arch/x86/spr_paging_set.hh"
#include "base/statistics.hh"
#include "params/X86PagingStructureCache.hh"
#include "sim/sim_object.hh"

namespace gem5::X86ISA
{

// Upper virtual-address prefixes, not leaf translations or physical PTE data.
// Both walkers share this object on the SPR core. Prefix placement does
// not change the permission checks, context tags or invalidation rules.
class PagingStructureCache : public SimObject
{
  public:
    struct Prefix {
        unsigned level;
        uint64_t cr3, cr4, efer;
        uint16_t pcid;
        Addr tag, pteAddress;
        uint64_t pte;
        fastsim::fst::TranslationMapping provenance;

        bool
        matches(uint64_t root, uint64_t control, uint64_t feature,
                uint16_t context, Addr key) const
        {
            return cr3 == root && cr4 == control && efer == feature &&
                   pcid == context && tag == key;
        }
    };

  private:
    std::array<std::optional<Prefix>, SprPagingSet::Entries> slots{};
    std::array<unsigned, SprPagingSet::Sets> directions{};
    struct Stats : statistics::Group {
        statistics::Scalar lookups, misses, fills, invalidated;
        statistics::Vector hits;
        explicit Stats(statistics::Group *parent);
    } stats;

  public:
    explicit PagingStructureCache(const X86PagingStructureCacheParams &p);
    static unsigned shift(unsigned level) { return 39 - 9 * level; }
    bool lookup(uint64_t cr3, uint64_t cr4, uint64_t efer, uint16_t pcid,
                Addr address, Prefix &result);
    void insert(Prefix prefix);
    void invalidate(int pcid = -1, std::optional<Addr> address = std::nullopt);
};

} // namespace gem5::X86ISA
#endif
