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

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string>

#include "arch/x86/spr_tlb_tree.hh"

namespace gem5
{
namespace X86ISA
{
namespace
{

struct InstructionWay
{
    bool trieHandle = false;
    uint64_t lruSeq = 0;
    unsigned page = 0;
};

TEST(SprItlbSet, PreviewAndRelease)
{
    std::array<InstructionWay, SprItlbSet::Ways> set{};
    for (unsigned i = 0; i < set.size(); ++i)
        set[i] = {true, 8 - i, i};
    // Preview twice, as for a squashed fetch followed by a retry.
    for (unsigned i = 0; i < 2; ++i) {
        const auto choice = SprItlbSet::choose(set.data(), 0, 8);
        EXPECT_TRUE(choice.release);
        EXPECT_EQ(choice.way, 1u);
    }
    // The last translation stays protected even across a release.
    const auto retained = SprItlbSet::choose(set.data(), 8, 8);
    EXPECT_FALSE(retained.release);
    EXPECT_EQ(retained.way, 1u);
    // An invalidated way wins even over older unprotected ways.
    set[6].trieHandle = false;
    const auto invalid = SprItlbSet::choose(set.data(), 8, 8);
    EXPECT_FALSE(invalid.release);
    EXPECT_EQ(invalid.way, 6u);
}

TEST(SprItlbSet, InterleavedSetsShareProtection)
{
    using Itlb = SprItlbSet;
    std::array<InstructionWay, Itlb::Sets * Itlb::Ways> entries{};
    uint64_t seq = 0;
    uint64_t since = 0;
    unsigned misses = 0;
    unsigned releases = 0;
    auto access = [&](unsigned page) {
        auto *set = &entries[Itlb::first(uint64_t(page) << 12)];
        for (unsigned i = 0; i < Itlb::Ways; ++i) {
            if (set[i].trieHandle && set[i].page == page) {
                set[i].lruSeq = ++seq;
                return;
            }
        }
        ++misses;
        const auto choice = Itlb::choose(set, since, seq);
        if (choice.release) {
            ++releases;
            since = seq;
        }
        set[choice.way] = {true, ++seq, page};
    };
    // Nine pages each in two sets, with an arbitrary distance between
    // the sets. Once warm there are two misses for every three lookups.
    for (unsigned lap = 0; lap < 100; ++lap) {
        if (lap == 50)
            misses = releases = 0;
        for (unsigned row = 0; row < 9; ++row) {
            access(32 * row);
            access(32 * row + 17);
        }
    }
    EXPECT_EQ(misses, 600u);
    EXPECT_EQ(releases, 60u);
}

TEST(SprTlbTree, DirectionBits)
{
    std::array<bool, SprTlbTree::Ways> reachable{};
    for (unsigned state = 0; state < SprTlbTree::States; ++state) {
        const auto victim = SprTlbTree::victim(state);
        ASSERT_LT(victim, reachable.size());
        reachable[victim] = true;
        for (unsigned way = 0; way < SprTlbTree::Ways; ++way) {
            unsigned after = state;
            SprTlbTree::touch(after, way);
            ASSERT_LT(after, SprTlbTree::States);
            ASSERT_NE(SprTlbTree::victim(after) / 8, way / 8);
        }
    }
    EXPECT_EQ(std::count(reachable.begin(), reachable.end(), true),
              SprTlbTree::Ways);
}

struct TreeTrace
{
    std::array<int, SprTlbTree::Ways> tags;
    unsigned state;

    explicit TreeTrace(unsigned start) : state(start) { tags.fill(-1); }

    char operator()(int page)
    {
        const auto hit = std::find(tags.begin(), tags.end(), page);
        const bool miss = hit == tags.end();
        const unsigned way = miss ? SprTlbTree::victim(state) :
            unsigned(hit - tags.begin());
        tags[way] = page;
        SprTlbTree::touch(state, way);
        return miss ? '1' : '0';
    }
};

TEST(SprTlbTree, ColdSharedSets)
{
    // All sets start empty. An eleven-page cycle following a streaming
    // prefix distinguishes the two orientations of the irregular tree.
    unsigned fullyResident = 0;
    for (unsigned set = 0; set < 128; ++set) {
        TreeTrace access(SprTlbTree::coldSharedState(set));
        for (int page = 0; page < 48 + 11; ++page)
            ASSERT_EQ(access(page), '1');
        for (int page = 48; page < 48 + 11; ++page)
            access(page);
        unsigned misses = 0;
        for (int page = 48; page < 48 + 11; ++page)
            misses += access(page) == '1';
        EXPECT_TRUE(misses == 0 || misses == 3);
        fullyResident += !misses;
    }
    EXPECT_EQ(fullyResident, 64);
}

TEST(SprTlbTree, ColdAndReorderedStores)
{
    TreeTrace access(0);
    for (int page = 0; page < 32; ++page)
        EXPECT_EQ(access(page), '1');
    EXPECT_EQ(std::count(access.tags.begin(), access.tags.end(), -1), 2);

    // One observed orientation. Reorder after the second lap to
    // distinguish the two groups with identical streaming behavior.
    std::string lap, redirect, suffix;
    for (int page = 16; page < 32; ++page)
        lap += access(page);
    for (int page : {29, 18, 23, 18, 16, 27, 30, 26,
                     16, 29, 20, 25, 27, 19, 28, 31})
        redirect += access(page);
    for (int page : {25, 20, 26, 22, 19, 30, 29, 20,
                     16, 26, 24, 21, 21, 21, 25, 23})
        suffix += access(page);
    EXPECT_EQ(lap, "1001100110011001");
    EXPECT_EQ(redirect, "0010110000100101");
    EXPECT_EQ(suffix, "0000000000110001");
}

TEST(SprTlbTree, SharedSetFold)
{
    constexpr uint64_t page = 0x4000000 + 27;
    const auto set = SprTlbTree::foldedSet(page);
    for (unsigned i = 0; i < 7; ++i) {
        const uint64_t low = 1ULL << i;
        const uint64_t high = low << 7;
        EXPECT_NE(SprTlbTree::foldedSet(page ^ low), set);
        EXPECT_NE(SprTlbTree::foldedSet(page ^ high), set);
        EXPECT_EQ(SprTlbTree::foldedSet(page ^ low ^ high), set);
    }
}

TEST(SprTlbTree, SerializedLoadsAfterFixedPrimer)
{
    // Addresses entering one shared set. First-level padding accesses
    // map to a different set. The expected mask is a native walk trace.
    for (unsigned start = 0; start < SprTlbTree::States; ++start) {
        TreeTrace access(start);
        for (int i = 0; i < 48; ++i)
            access(i);
        for (int i : {38, 39, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                      17, 18, 19, 10, 28, 19, 15, 13, 30, 31, 32, 33, 34,
                      35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
                      41, 35, 32, 20, 41, 35, 32, 21, 5, 6, 7, 8, 9, 10,
                      11, 12, 13, 14, 15, 16, 17, 18, 19})
            access(i);
        for (int i = 0; i < 16; ++i)
            access(96 + i);
        std::string suffix;
        for (int i : {3, 9, 1, 8, 6, 4, 2, 13, 5, 10, 7, 0, 11, 8, 9, 14,
                      5, 4, 1, 6, 8, 2, 0, 12, 10, 9, 4, 11, 8, 0, 14, 13})
            suffix += access(96 + i);
        ASSERT_EQ(suffix, "00110101101110110110010100000000") << start;
    }
}

} // anonymous namespace
} // namespace X86ISA
} // namespace gem5
