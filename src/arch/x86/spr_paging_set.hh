// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_SPR_PAGING_SET_HH__
#define __ARCH_X86_SPR_PAGING_SET_HH__

#include <cassert>
#include <cstdint>

namespace gem5::X86ISA
{

/** Virtual prefixes of four-level paging. The input
 * tag has already been shifted by 39, 30 or 21 address bits. */
struct SprPagingSet
{
    static constexpr unsigned Sets = 10;
    static constexpr unsigned Entries = 2 + 4 + 8 * 4;
    const unsigned index;

    SprPagingSet(unsigned level, uint64_t tag)
        : index(level < 2 ? level : 2 + ((tag >> 1) & 7))
    {
        assert(level < 3);
    }

    unsigned ways() const { return index ? 4 : 2; }
    unsigned first() const { return index ? 2 + 4 * (index - 1) : 0; }

    unsigned
    victim(unsigned bits) const
    {
        const unsigned half = bits & 1;
        if (!index)
            return half;
        return 2 * half + ((bits >> (1 + half)) & 1);
    }

    void
    touch(unsigned &bits, unsigned way) const
    {
        assert(way < ways());
        if (!index) {
            bits = way ^ 1;
            return;
        }
        const unsigned half = way / 2;
        const unsigned branch = 1 + half;
        bits = (bits & ~1U) | (1 - half);
        bits = (bits & ~(1U << branch)) | ((1 - way % 2) << branch);
    }
};

} // namespace gem5::X86ISA

#endif
