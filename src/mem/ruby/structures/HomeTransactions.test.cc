// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/structures/HomeTransactions.hh"

#include <gtest/gtest.h>

namespace gem5::ruby
{

using Op = HomeTransactions::Op;
using Phase = HomeTransactions::Phase;
using Request = HomeTransactions::Request;

TEST(VictimAdmission, SampleAndProtect)
{
    VictimAdmission policy;
    unsigned fills = 0;
    for (unsigned i = 0; i < 100; ++i) {
        fills += policy.replace(false, 3);
        policy.returned(3);
    }
    EXPECT_EQ(fills, 3u);
    policy.access(true, false);
    EXPECT_TRUE(policy.replace(false, 3));
    EXPECT_FALSE(policy.replace(true, 3));
    policy.access(true, true);
    EXPECT_FALSE(policy.replace(false, 3));
    for (unsigned i = 0; i < 15; ++i)
        policy.access(true, true);
    EXPECT_TRUE(policy.replace(false, 3));
    for (unsigned i = 0; i < 16; ++i)
        policy.access(false, false);
    EXPECT_FALSE(policy.replace(false, 3));
}

TEST(HomeTransactions, LookupAcrossSnapshotsAndFollowerAdmission)
{
    HomeTransactions home;
    uint64_t lookup = 0, service = 0;
    auto observe = [&](const Request &r, uint64_t elapsed) {
        lookup += r.lookupCycles(elapsed);
        service += elapsed - r.lookupCycles(elapsed);
    };
    EXPECT_FALSE(home.admit(64, Op::Data, true, 10));
    home.advance(64, Phase::Memory, 10, observe, 8);
    home.sample(12, observe);
    EXPECT_TRUE(home.admit(64, Op::Code, true, 14));
    home.sample(20, observe);
    EXPECT_EQ(lookup, 12u);
    EXPECT_EQ(service, 4u);
    home.complete(64, 23, observe);
    EXPECT_EQ(lookup, 12u);
    EXPECT_EQ(service, 10u);
}

TEST(HomeTransactions, GrantAcrossWindow)
{
    HomeTransactions home;
    uint64_t occupied = 0, grant = 0;
    auto observe = [&](const Request &r, uint64_t interval) {
        EXPECT_EQ(r.op, Op::Data);
        EXPECT_TRUE(r.miss);
        occupied += interval;
        if (r.phase == Phase::Grant) grant += interval;
    };
    home.admit(64, Op::Data, true, 3);
    home.sample(8, observe);
    EXPECT_EQ(occupied, 5u);
    occupied = 0;
    home.advance(64, Phase::Grant, 12, observe);
    home.sample(20, observe);
    home.sample(20, observe);
    EXPECT_EQ(occupied, 12u);
    EXPECT_EQ(grant, 8u);
    home.complete(64, 22, observe);
    home.complete(64, 23, observe);
    home.sample(36, observe);
    EXPECT_EQ(occupied, 14u);
    EXPECT_EQ(grant, 10u);
}

TEST(HomeTransactions, FollowersAndIndependentLines)
{
    HomeTransactions home;
    uint64_t misses = 0, hits = 0, writes = 0;
    auto observe = [&](const Request &r, uint64_t interval) {
        if (r.op == Op::FullStream) writes += interval;
        else (r.miss ? misses : hits) += interval;
    };
    home.admit(0, Op::Code, true, 4);
    home.admit(0, Op::Data, false, 7);
    home.admit(64, Op::FullStream, true, 11);
    home.complete(0, 13, observe);
    home.sample(16, observe);
    EXPECT_EQ(misses, 9u);
    EXPECT_EQ(hits, 6u);
    EXPECT_EQ(writes, 5u);
    home.complete(64, 17, observe);
    EXPECT_EQ(writes, 6u);
}

TEST(HomeTransactions, IndependentWritebacksAndMergedPhases)
{
    HomeTransactions home;
    uint64_t lookups = 0, memory = 0, peers = 0, wb = 0;
    uint64_t modified = 0, clean = 0;
    auto observe = [&](const Request &r, uint64_t interval) {
        if (r.op == Op::ModifiedWB) modified += interval;
        if (r.op == Op::CleanWB) clean += interval;
        if (r.phase == Phase::Lookup) lookups += interval;
        if (r.phase == Phase::Memory) memory += interval;
        if (r.phase == Phase::Peer) peers += interval;
        if (r.phase == Phase::Writeback) wb += interval;
    };
    EXPECT_TRUE(home.admitVictim(64, 0, false, Op::ModifiedWB, 2));
    EXPECT_TRUE(home.admitVictim(64, 1, true, Op::CleanWB, 4));
    EXPECT_FALSE(home.admitVictim(64, 1, false, Op::CodeWB, 5));
    EXPECT_FALSE(home.admit(64, Op::Data, false, 7));
    home.advance(64, Phase::Peer, 9, observe);
    EXPECT_TRUE(home.admit(64, Op::Code, false, 10));
    home.sample(11, observe);
    home.advance(64, Phase::Memory, 13, observe);
    EXPECT_TRUE(home.releaseVictim(64, 1, 14, observe));
    home.complete(64, 16, observe);
    home.sample(17, observe);
    EXPECT_TRUE(home.releaseVictim(64, 0, 20, observe));
    EXPECT_EQ(modified, 18u);
    EXPECT_EQ(clean, 10u);
    EXPECT_FALSE(home.releaseVictim(64, 0, 20, observe));
    home.sample(100, observe);
    EXPECT_EQ(lookups, 2u);
    EXPECT_EQ(peers, 7u);
    EXPECT_EQ(memory, 6u);
    EXPECT_EQ(wb, 28u);
}

} // namespace gem5::ruby
