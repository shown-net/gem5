// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_PRED_GOLDEN_PATH_HH__
#define __CPU_PRED_GOLDEN_PATH_HH__

#include <array>
#include <cstdint>

namespace gem5::branch_prediction
{

/**
 * A taken-path snapshot. Bit zero is the newest history bit. Keep the
 * original bits so prediction, late lookup and recovery can use the same
 * snapshot with any configured history length.
 */
class GoldenPath
{
  public:
    static constexpr unsigned MaxBits = 388;

    void reset() { words.fill(0); directions = 0; }

    // Keep the speculative direction stream separate from the path.
    // Both are included in snapshots for late lookups and rollback.
    void observeDirection(bool taken) { directions = (directions << 1) | taken; }
    uint32_t directionBits() const { return directions; }

    // Half&Half Fig. 4b and Table 3. Only taken branches advance the path.
    void
    append(uint64_t pc, uint64_t target)
    {
        const unsigned source = ((pc >> 3) & 0xff) | ((pc & 7) << 8) |
                                (pc & 0xf800);
        const unsigned dest = (target & 3) | ((target & 0x3c) << 6);
        for (unsigned i = words.size() - 1; i; --i)
            words[i] = (words[i] << 2) | (words[i - 1] >> 62);
        words[0] = (words[0] << 2) ^ source ^ dest;
    }

    // PC[5] selects a partition. The shortest bank uses eight pairs
    // starting at bits 6 and 1. Longer banks repeat every 16 bits.
    unsigned
    conditionalIndex(uint64_t pc, unsigned length, bool shortest) const
    {
        const unsigned partition = (pc & 0x20) << 3;
        if (shortest) {
            const unsigned prefix = words[0] & mask(length) & 0x3fffff;
            return partition | (packEven((prefix >> 6) ^
                                         (prefix >> 1)) & 0xff);
        }
        const unsigned all = fold<16>(length);
        // Even stream starts at 10. Odd bit 1 contributes to index bit 7.
        const unsigned even = all ^ (words[0] & mask(length) & 0x3ff);
        return partition | packEven(rotate<16>(even, 10) ^
                                    rotate<16>(all, 3));
    }

    // Independent 15-bit period is a model choice for PC[11:0] and path.
    uint16_t
    conditionalTag(uint64_t pc, unsigned length) const
    {
        return (pc & 0xfff) ^ fold<15>(length);
    }

    // Independently fold the same speculative taken path for the exception
    // table. Neither the partitioned PHT index nor its tag is a unique key.
    uint32_t
    correctionKey(uint64_t pc) const
    {
        const uint32_t index = fold<17>(MaxBits) ^ (pc & 0x1ffff);
        const uint32_t tag = fold<21>(MaxBits) ^ ((pc >> 5) & 0xffff);
        const uint32_t both = (index << 15) ^ tag;
        // Keep the high tag bits, but bank the exception table by
        // fetch block. A single dispatch site can address at most
        // 1024 sets even when many unrelated blocks use the table.
        const uint32_t key = both ^ (both >> 16);
        return (key & 0xffff03ffu) | (((pc >> 5) & 63u) << 10);
    }

    unsigned
    indirectIndex(unsigned length) const
    {
        return indirectFold<9, 5>(length);
    }

    uint16_t
    indirectTag(uint64_t pc, unsigned length) const
    {
        // Indirector Fig. 9 uses a separate permutation for the low bits.
        static constexpr unsigned even[8] = {3, 4, 0, 1, 2, 9, 5, 6};
        static constexpr unsigned odd[8] = {9, 5, 6, 7, 8, 3, 4, 0};
        static constexpr unsigned addr[10] = {3, 9, 4, 5, 0, 6, 1, 7, 2, 8};
        unsigned result = indirectFold<11, 6>(length);
        for (unsigned i = 0; i < 8; ++i) {
            result ^= ((words[0] >> (2 * i)) & 1) << even[i];
            result ^= ((words[0] >> (2 * i + 1)) & 1) << odd[i];
        }
        for (unsigned i = 0; i < 10; ++i)
            result ^= ((pc >> (6 + i)) & 1) << addr[i];
        return result;
    }

  private:
    std::array<uint64_t, (MaxBits + 63) / 64> words{};
    uint32_t directions = 0;

    static uint64_t
    mask(unsigned length)
    {
        return length >= 64 ? ~uint64_t{0} : (uint64_t{1} << length) - 1;
    }

    // XOR all history bits with the same position modulo Period, one
    // word at a time. Length has been checked by the predictor.
    template<unsigned Period>
    unsigned
    fold(unsigned length) const
    {
        static_assert(Period >= 15 && Period <= 22);
        unsigned i = (length - 1) / 64;
        uint64_t value = words[i] & mask(length - i * 64);
        while (i) {
            // Shifting an old word up by 64 advances each bit by the
            // remainder. Fold the top partial period before shifting.
            constexpr unsigned shift = 64 % Period;
            if constexpr (shift)
                value ^= value >> (64 - shift);
            value = (value << shift) ^ words[--i];
        }
        if constexpr (4 * Period < 64)
            value ^= value >> (4 * Period);
        value ^= value >> (2 * Period);
        value ^= value >> Period;
        return value & mask(Period);
    }

    template<unsigned Width>
    static unsigned
    rotate(unsigned value, unsigned right)
    {
        return ((value >> right) | (value << (Width - right))) & mask(Width);
    }

    static unsigned
    packEven(unsigned v)
    {
        v &= 0x55555555;
        v = (v | (v >> 1)) & 0x33333333;
        v = (v | (v >> 2)) & 0x0f0f0f0f;
        v = (v | (v >> 4)) & 0x00ff00ff;
        return (v | (v >> 8)) & 0xffff;
    }

    // Indirector Figs. 8-9. Skip the first 16 bits. Rotating the odd
    // stream left by R is equivalent to starting it 2*R bits earlier.
    template<unsigned Width, unsigned R>
    unsigned
    indirectFold(unsigned length) const
    {
        constexpr unsigned period = 2 * Width;
        const unsigned upper = fold<period>(length) ^ (words[0] & 0xffff);
        return packEven(rotate<period>(upper, 16) ^
                        rotate<period>(upper, 17 - 2 * R));
    }
};

} // namespace gem5::branch_prediction

#endif
