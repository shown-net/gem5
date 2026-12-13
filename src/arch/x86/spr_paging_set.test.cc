// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string_view>

#include "arch/x86/spr_paging_set.hh"

namespace gem5::X86ISA
{

TEST(SprPagingSet, PrefixDomains)
{
    for (unsigned tag = 0; tag < 512; ++tag) {
        const SprPagingSet root(0, tag), pdp(1, tag), pd(2, tag);
        EXPECT_EQ(root.first(), 0);
        EXPECT_EQ(root.ways(), 2);
        EXPECT_EQ(pdp.first(), 2);
        EXPECT_EQ(pdp.ways(), 4);
        EXPECT_EQ(pd.first(), 6 + 4 * ((tag / 2) % 8));
        EXPECT_LE(pd.first() + pd.ways(), SprPagingSet::Entries);
    }
}

TEST(SprPagingSet, VictimAfterTouch)
{
    for (unsigned level = 0; level < 3; ++level) {
        const SprPagingSet set(level, 15);
        for (unsigned initial = 0; initial < 8; ++initial) {
            unsigned bits = initial;
            const unsigned i = set.victim(bits);
            ASSERT_LT(i, set.ways());
            set.touch(bits, i);
            EXPECT_NE(i, set.victim(bits));
            if (!level)
                continue;
            set.touch(bits, i ^ 2);
            EXPECT_EQ(i ^ 1, set.victim(bits));
        }
    }
}

// Steady-state misses per sixteen prefix references. LRU would give
// eight and three respectively on the two distinguishing schedules.
TEST(SprPagingSet, AccessOrder)
{
    const SprPagingSet set(2, 0);
    auto misses = [&](std::string_view order) {
        std::array<char, 4> entries{};
        unsigned bits = 0, count = 0;
        for (int i = 0; i < 9; ++i) {
            count = 0;
            for (char tag : order) {
                auto it = std::find(entries.begin(), entries.end(), tag);
                if (it == entries.end()) {
                    it = entries.begin() + set.victim(bits);
                    *it = tag;
                    ++count;
                }
                set.touch(bits, it - entries.begin());
            }
        }
        return count;
    };
    EXPECT_EQ(misses("1240210430210432"), 5);
    EXPECT_EQ(misses("1030431234210104"), 6);
}

} // namespace gem5::X86ISA
