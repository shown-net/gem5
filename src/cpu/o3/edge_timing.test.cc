// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/edge_timing.hh"

#include <gtest/gtest.h>

#include <vector>

#include "base/gtest/logging.hh"
#include "cpu/timebuf.hh"

namespace gem5::o3
{
namespace
{

struct Edge
{
    uint64_t inputs;
    uint64_t outputs;
    unsigned latency;
};

struct Output
{
    Tick deadline = MaxTick;
};

TEST(EdgeTiming, SnapshotCutsDoNotReopenAWait)
{
    uint64_t last = 9;
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 9), 0u);
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 10), 0u);
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 14), 4u);
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 14), 0u);
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 20), 6u);
    EXPECT_EQ(last, 19u);
    last = 9;
    EXPECT_EQ(PipelineDeadlines::skippedBefore(last, 20), 10u);
}

TEST(EdgeTiming, RecycleOnlyExpiredPayloads)
{
    for (int past = 0; past <= 3; ++past) {
        for (int future = 0; future <= 2; ++future) {
            using Payload = std::vector<unsigned>;
            TimeBuffer<Payload> original(past, future);
            TimeBuffer<Payload> recycled(past, future);
            for (unsigned tick = 1; tick <= 20; ++tick) {
                for (int i = -past; i <= future; ++i)
                    EXPECT_EQ(original[i], recycled[i]);
                original[future].push_back(tick);
                recycled[future].push_back(tick);
                const auto expired = original[-past];
                original.advance();
                recycled.advance([&](Payload &slot) {
                    EXPECT_EQ(slot, expired);
                    slot.clear();
                });
                EXPECT_TRUE(recycled[future].empty());
            }
        }
    }
}

TEST(EdgeTiming, PairedTargetNeedsForwardDistanceAndAnotherRegion)
{
    EXPECT_FALSE(canPairTarget(0, 48));
    EXPECT_FALSE(canPairTarget(48, 64));
    EXPECT_FALSE(canPairTarget(32, 64));
    EXPECT_FALSE(canPairTarget(64, 0));
    EXPECT_TRUE(canPairTarget(24, 72));
    EXPECT_TRUE(canPairTarget(0, 64));
}

TEST(EdgeTiming, RevisitHoldsOnlyTheNextLookupWithinAnAlignedRegion)
{
    EXPECT_EQ(nextTargetLookup(5, 5, 48, 56, 0, Cycles(0)), 5u);
    EXPECT_EQ(nextTargetLookup(5, 5, 48, 56, 32, Cycles(2)), 7u);
    EXPECT_EQ(nextTargetLookup(5, 5, 56, 64, 32, Cycles(2)), 5u);
    EXPECT_EQ(nextTargetLookup(5, 5, 32, 24, 64, Cycles(2)), 7u);
    EXPECT_EQ(nextTargetLookup(5, 5, 32, 24, 32, Cycles(2)), 5u);
    EXPECT_EQ(nextTargetLookup(5, 8, 32, 40, 32, Cycles(2)), 8u);
}

TEST(EdgeTiming, SameEdgeCutoffsShareWidth)
{
    EdgeBudget cleanup{4};
    EXPECT_EQ(cleanup.take(Cycles(12), 3), 3u);
    EXPECT_EQ(cleanup.take(Cycles(12), 7), 1u);
    EXPECT_FALSE(cleanup.grant(Cycles(12)));
    EXPECT_EQ(cleanup.take(Cycles(13), 6), 4u);
    EXPECT_EQ(cleanup.take(Cycles(14), 2), 2u);
    EXPECT_TRUE(cleanup.grant(Cycles(14)));
    EXPECT_EQ(cleanup.take(Cycles(50), 5), 4u);
    EdgeBudget disabled{};
    EXPECT_FALSE(disabled.grant(Cycles(0)));
}

TEST(EdgeTiming, AgreesWithTickByTickReadiness)
{
    // The multiply result depends on both inputs. One additional, longer
    // path constrains only the second output. Vary stalls independently.
    const Edge edges[] = {{3, 3, 2}, {1, 2, 4}};
    for (unsigned a = 0; a <= 6; ++a) {
        for (unsigned b = 0; b <= 6; ++b) {
            for (unsigned g = std::max(a, b); g <= 10; ++g) {
                for (unsigned d = 1; d <= 4; ++d) {
                    unsigned reads[2] = {};
                    std::array<Output, 2> results;
                    operandDeadlines(
                        results, 385 * g, d, 385, edges, [&](unsigned src) {
                            ++reads[src];
                            return Tick(385 * (src == 0 ? a : b));
                        });
                    unsigned cycle = g;
                    while (cycle - g < d || cycle - a < 2 ||
                           cycle - b < 2)
                        ++cycle;
                    EXPECT_EQ(results[0].deadline, cycle * 385);
                    while (cycle - a < 4)
                        ++cycle;
                    EXPECT_EQ(results[1].deadline, cycle * 385);
                    EXPECT_EQ(reads[0], 1u);
                    EXPECT_EQ(reads[1], 1u);
                }
            }
        }
    }
}

TEST(EdgeTiming, SparseRolesAndHighBit)
{
    const uint64_t high = uint64_t(1) << 63;
    const Edge edges[] = {{1, high, 4}, {high, 1, 3}};
    std::array<Output, 64> results;
    operandDeadlines(results, 10, 1, 1, edges,
        [](unsigned src) { return src ? 10 : 8; });
    EXPECT_EQ(results[0].deadline, 13u);
    EXPECT_EQ(results[1].deadline, 11u);
    EXPECT_EQ(results[63].deadline, 12u);
}

TEST(EdgeTiming, APathThatMissesItsReadCannotPublish)
{
    const Edge edges[] = {{1, 1, 2}};
    std::array<Output, 1> results;
    EXPECT_THROW(operandDeadlines(results, 10, 1, 1, edges,
        [](unsigned) { return 11; }), GTestException);
}

TEST(EdgeTiming, InterruptAndDrainPreemptOnlyAnOpenEdge)
{
    using D = PipelineDeadlines;
    // Interrupt an external wait, then notify again before selection.
    Tick due = D::wake(MaxTick, 50, 5, false);
    EXPECT_EQ(due, 50);
    EXPECT_EQ(D::wake(due, 50, 5, false), due);
    // A drain arriving after selection advances a far reservation once.
    due = D::wake(500, 50, 5, true);
    EXPECT_EQ(due, 55);
    EXPECT_EQ(D::wake(due, 50, 5, true), due);
    // Re-align to the new clock even when the old tick was earlier.
    EXPECT_EQ(D::wake(due, 50, 8, true, true), 58);
    EXPECT_EQ(D::wake(due, 50, 3, true, true), 53);
}

TEST(EdgeTiming, EarliestOpenEdgeTracksAllOwners)
{
    PipelineDeadlines work;
    EXPECT_EQ(work.next(10), MaxTick);
    work.completion = 18;
    work.frontend = 14;
    work.selection = 12;
    EXPECT_EQ(work.next(10), 12u);
    work.selection = MaxTick; // wrong path cancelled
    EXPECT_EQ(work.next(10), 14u);
    work.completion = 14;
    EXPECT_EQ(work.next(14), 14u);
    // A same-tick arrival after selection cannot advance twice.
    EXPECT_EQ(work.next(15), 15u);
    work.frontend = MaxTick;
    EXPECT_EQ(work.next(14), 14u);
    work.completion = MaxTick;
    EXPECT_EQ(work.next(14), MaxTick);
    work.execution = 32;
    work.retirement = 27;
    work.delivery = 19;
    EXPECT_EQ(work.next(16), 19u);
    work.delivery = MaxTick;
    EXPECT_EQ(work.next(16), 27u);
    work.retirement = MaxTick;
    EXPECT_EQ(work.next(16), 32u);
}

} // anonymous namespace
} // namespace gem5::o3
