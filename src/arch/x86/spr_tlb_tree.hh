/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __ARCH_X86_SPR_TLB_TREE_HH__
#define __ARCH_X86_SPR_TLB_TREE_HH__

#include <cassert>
#include <cstdint>

namespace gem5
{
namespace X86ISA
{

/**
 * SPR replacement tree for 4 KiB translations. The store-only
 * TLB and each folded STLB set keep independent direction bits. Each
 * 2 MiB store uses the same state as the smaller stores, never a private tree.
 * A tree chooses between the left and right halves, then between two
 * groups in that half. Groups 0, 1 and 2 each have two pairs. Group 3
 * has a single pair. Touching group 3 also redirects the next victim
 * of group 0 to its first pair. Sequential fills thus alternate between
 * 12 leaves, while hits can expose the remaining pair.
 *
 * This describes observable replacement, not the physical entry count.
 * Bits 0, 1..2, 3..5 and 6..12 select half, group, pair and member.
 */
class SprTlbTree
{
    static unsigned bit(unsigned state, unsigned node)
    {
        return (state >> node) & 1U;
    }

    static void set(unsigned &state, unsigned node, unsigned value)
    {
        state = (state & ~(1U << node)) | (value << node);
    }

  public:
    static constexpr unsigned Ways = 14;
    static constexpr unsigned States = 1U << 13;

    static constexpr unsigned
    foldedSet(uint64_t page)
    {
        return (page ^ (page >> 7)) & 127;
    }

    static unsigned
    victim(unsigned state)
    {
        assert(state < States);
        const unsigned half = bit(state, 0);
        const unsigned group = 2 * half + bit(state, 1 + half);
        const unsigned pair = group == 3 ? 6 :
            2 * group + bit(state, 3 + group);
        return 2 * pair + bit(state, 6 + pair);
    }

    static void
    touch(unsigned &state, unsigned way)
    {
        assert(state < States && way < Ways);
        const unsigned pair = way / 2;
        const unsigned group = pair / 2;
        const unsigned half = group / 2;
        set(state, 0, 1 - half);
        set(state, 1 + half, 1 - group % 2);
        if (group == 3)
            set(state, 3, 0);
        else
            set(state, 3 + group, 1 - pair % 2);
        set(state, 6 + pair, 1 - way % 2);
    }
};

} // namespace X86ISA
} // namespace gem5

#endif // __ARCH_X86_SPR_TLB_TREE_HH__
