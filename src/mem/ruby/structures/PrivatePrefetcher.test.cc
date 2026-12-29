// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/structures/PrivatePrefetcher.hh"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

namespace gem5::ruby
{

TEST(PrivatePrefetcher, IndependentPcAndObservedPageChange)
{
    PrivatePrefetcher p(4, 0, false, false);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    p.observe(1, 59 * 64, emit);
    p.observe(2, 60 * 64, emit);
    p.observe(1, 60 * 64, emit);
    EXPECT_TRUE(hits.empty());
    p.observe(1, 61 * 64, emit);
    p.observe(1, 62 * 64, emit);
    p.observe(1, 63 * 64, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{62 * 64, 63 * 64}));
    hits.clear();
    p.observe(1, 0x5000, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{0x5040, 0x5080, 0x50c0, 0x5100}));
}

TEST(PrivatePrefetcher, DescendingAndConflictingStride)
{
    PrivatePrefetcher p(8, 0, false, false);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    for (int pos : {6, 4, 2, 0})
        p.observe(1, pos * 64, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{0}));
    p.observe(1, 64, emit);
    EXPECT_EQ(hits.size(), 1u);
}

TEST(PrivatePrefetcher, AdjacentCrossesAlignedPairsWithinPage)
{
    PrivatePrefetcher p(0, 0, false, true);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    for (unsigned pos : {12, 11, 10, 9, 8, 7})
        p.observeL2(pos * 64, false, emit);
    EXPECT_TRUE(hits.empty());
    for (unsigned pos : {1, 2, 63, 62})
        p.observeL2(pos * 64, false, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{128, 192}));
}

TEST(PrivatePrefetcher, AdjacentAndStreamShareOneOffer)
{
    PrivatePrefetcher p(0, 16, false, true);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    for (unsigned line = 0; line < 64; ++line)
        p.observeL2(line * 64, false, emit);
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits.front(), 3 * 64);
    EXPECT_LT(*std::max_element(hits.begin(), hits.end()), 4096);
    std::sort(hits.begin(), hits.end());
    EXPECT_EQ(std::adjacent_find(hits.begin(), hits.end()), hits.end());
}

TEST(PrivatePrefetcher, InterleavedCongruentPagesKeepTheirProgress)
{
    PrivatePrefetcher p(0, 0, false, true);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    for (int i = 0; i < 7; ++i)
        for (Addr page : {0, 32, 64, 96})
            p.observeL2(page * 4096 + i * 128, false, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{
        832, 32 * 4096 + 832, 64 * 4096 + 832, 96 * 4096 + 832}));
}

TEST(PrivatePrefetcher, DensePagesTransferTrainingAndSparsePagesDecay)
{
    PrivatePrefetcher p(0, 0, false, true);
    std::vector<Addr> hits;
    auto emit = [&](Addr line) { hits.push_back(line); };
    for (Addr page = 0; page < 128; ++page)
        for (int line = 0; line < 32; ++line)
            p.observeL2(page * 4096 + line * 128, false, emit);
    hits.clear();
    p.observeL2(128 * 4096, false, emit);
    EXPECT_EQ(hits, (std::vector<Addr>{128 * 4096 + 64}));
    for (Addr page = 129; page < 256; ++page)
        p.observeL2(page * 4096, false, emit);
    hits.clear();
    for (int retry = 0; retry < 16; ++retry)
        p.observeL2(256 * 4096, false, emit);
    EXPECT_TRUE(hits.empty());
}

TEST(PrivatePrefetcher, DisabledAndRepeatedLoads)
{
    for (bool dcu : {false, true}) {
        PrivatePrefetcher p(0, 0, dcu, false);
        unsigned n = 0;
        auto emit = [&](Addr line) { ++n; EXPECT_EQ(line, 128); };
        for (auto line : {0, 64, 64, 4032, 4032}) {
            p.observe(42, line, emit);
            p.observeL2(line, false, emit);
        }
        EXPECT_EQ(n, unsigned(dcu));
    }
}

} // namespace gem5::ruby
