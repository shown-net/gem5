// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <gtest/gtest.h>

#include "mem/demand_visibility.hh"
#include "mem/taotrace_response.hh"

namespace gem5
{

TEST(DemandMissObservation, SharedCopiesCloseEachPopulationOnce)
{
    std::array<int, 5> counts{};
    DemandMissObservation observation;
    observation.begin([&](unsigned kind, int change, Tick) {
        counts.at(kind) += change;
    }, true);
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 1, 1}));
    auto copy = observation.clone();
    auto *shared = dynamic_cast<DemandMissObservation *>(copy.get());
    ASSERT_NE(shared, nullptr);
    shared->observe(0, true);
    shared->observe(0, true);
    observation.observe(1, true);
    EXPECT_EQ(counts, (std::array<int, 5>{1, 1, 0, 1, 0}));
    shared->finish();
    observation.finish();
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 0, 0}));
}

TEST(DemandMissObservation, PrefetchWaitBelongsOnlyToLiveReaders)
{
    std::array<int, 8> live{};
    const auto count = [&](unsigned kind, int change, Tick tick) {
        live.at(kind) += change;
        if (kind == 7) EXPECT_EQ(90, tick);
    };
    PrefetchMissObservation hint;
    auto early = std::make_shared<DemandMissObservation>();
    auto late = std::make_shared<DemandMissObservation>();
    early->begin(count, true);
    hint.join(early);
    EXPECT_EQ(live[6], 0);
    hint.send(10);
    EXPECT_EQ(live[6], 1);
    early->finish();
    hint.homeMiss(90);
    EXPECT_EQ(live[7], 0);
    late->begin(count, true);
    hint.join(late);
    EXPECT_EQ(live[1], 0);
    EXPECT_EQ(live[5], 0);
    EXPECT_EQ(live[6], 1);
    EXPECT_EQ(live[7], 1);
    late->finish();
    EXPECT_EQ(live, (std::array<int, 8>{}));
}

TEST(DemandMissObservation, UncacheableRequestOnlyCountsOutstandingLoad)
{
    std::array<int, 5> counts{};
    DemandMissObservation observation;
    observation.begin([&](unsigned kind, int change, Tick) {
        counts.at(kind) += change;
    }, false);
    observation.observe(0, true);
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 1, 0}));
    observation.finish();
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 0, 0}));
}

TEST(DemandMissObservation, PeerLookupAndHomeMemoryAreDistinct)
{
    std::array<int, 6> counts{};
    DemandMissObservation observation;
    const auto change = [&](unsigned kind, int delta, Tick notice) {
        counts.at(kind) += delta;
        if (kind == 5)
            EXPECT_EQ(101, notice);
    };
    observation.begin(change, true);
    observation.observe(2, true);
    EXPECT_EQ(counts[2], 1);
    EXPECT_EQ(counts[5], 0);
    observation.finish();
    observation.begin(change, true);
    auto copy = observation.clone();
    auto *shared = dynamic_cast<DemandMissObservation *>(copy.get());
    ASSERT_NE(shared, nullptr);
    shared->observe(2, true);
    observation.noteOffcoreSend(35);
    EXPECT_EQ(35, shared->offcoreSend());
    observation.observeHomeMemory(101);
    shared->observeHomeMemory(108);
    EXPECT_EQ(counts[5], 1);
    shared->finish();
    observation.observeHomeMemory(400);
    observation.finish();
    EXPECT_EQ(counts, (std::array<int, 6>{}));
    observation.begin(change, false);
    EXPECT_EQ(MaxTick, observation.offcoreSend());
    observation.observeHomeMemory(101);
    EXPECT_EQ(counts[5], 0);
    observation.finish();
}

TEST(DemandVisibility, OverlappingIndicationsAcrossSamples)
{
    DemandVisibility pending;
    pending.add(151);
    pending.add(100);
    pending.add(100);
    EXPECT_EQ(0, pending.count(99));
    EXPECT_EQ(2, pending.count(100));
    EXPECT_EQ(0, pending.overlap(9, 10, 10));
    EXPECT_EQ(3, pending.overlap(9, 13, 10));
    pending.remove(100);
    EXPECT_EQ(1, pending.count(150));
    EXPECT_EQ(1, pending.overlap(13, 14, 10));
    pending.remove(100);
    EXPECT_EQ(0, pending.overlap(14, 16, 10));
    EXPECT_EQ(3, pending.overlap(14, 19, 10));
    pending.remove(151);
    EXPECT_EQ(0, pending.overlap(19, 30, 10));
}

TEST(DemandVisibility, EarlyDataDoesNotLeaveALateIndication)
{
    DemandVisibility pending;
    pending.add(105);
    EXPECT_EQ(0, pending.overlap(1, 8, 10));
    pending.remove(105);
    EXPECT_EQ(0, pending.count(115));
    EXPECT_EQ(0, pending.overlap(8, 21, 10));
}

TEST(DemandMissObservation, DemandPromotesAnOutstandingHardwareFill)
{
    // The first demand creates an L1 fill. Only its L2 lookup was
    // merged. The next L1 follower must not inherit either outcome.
    TaoTraceServiceSummary demand, follower;
    demand.add({3, 2, 2, false, LookupMerged, LookupSkipped});
    follower.add({3, 2, 2, true, LookupSkipped, LookupSkipped});
    EXPECT_EQ(demand.dataL2Mask, LookupMiss);
    EXPECT_EQ(demand.dataL3Mask, LookupMiss);
    EXPECT_EQ(demand.requestSuppliers, RetiredLocalMemory);
    EXPECT_EQ(follower.dataL3Mask, LookupSkipped);
    EXPECT_EQ(follower.requestSuppliers, 0u);

    TaoTraceServiceSummary split;
    split.add({2, 2, 1, false, LookupMerged, LookupSkipped});
    EXPECT_EQ(split.dataL3Mask, LookupHit);
    split.merge(demand);
    EXPECT_EQ(split.dataL2Mask, LookupMiss);
    EXPECT_EQ(split.dataL3Mask, LookupHit | LookupMiss);
    split.invalidate();
    EXPECT_EQ(split.dataL3Mask, LookupUnknown);
    TaoTraceServiceSummary unresolved;
    unresolved.add({0, 2, 0, false, LookupMerged, LookupSkipped});
    EXPECT_EQ(unresolved.dataL3Mask, LookupUnknown);
}

TEST(DemandMissObservation, FollowerSourceStaysSeparateFromOwnLookup)
{
    const auto noLookup = uint8_t{1u << 3};
    TaoTraceServiceSummary follower;
    follower.add({2, 2, 1, true, noLookup, noLookup});
    follower.add({4, 2, 2, true, noLookup, noLookup});
    follower.add({3, 2, 2, true, noLookup, noLookup});
    EXPECT_EQ(follower.followerSources, (1u << 2) | (1u << 3) | (1u << 4));
    EXPECT_EQ(follower.requestSuppliers, 0u);

    // A split load can have a follower fragment and its own lower lookup.
    TaoTraceServiceSummary split;
    split.add({2, 2, 1, false, 1u << 2, 1u << 1});
    split.merge(follower);
    EXPECT_EQ(split.count, 4u);
    EXPECT_EQ(split.requestSuppliers, 1u << 1);
    EXPECT_EQ(split.followerSources, follower.followerSources);

    follower.add({0, 0, 0, true, 1, 1});
    EXPECT_EQ(follower.requestSuppliers, 1u << 3);
}

} // namespace gem5
