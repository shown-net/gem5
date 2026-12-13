// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <gtest/gtest.h>

#include "mem/taotrace_response.hh"

namespace gem5
{

TEST(DemandMissObservation, SharedCopiesCloseEachPopulationOnce)
{
    std::array<int, 5> counts{};
    DemandMissObservation observation;
    observation.begin([&](unsigned kind, int change) { counts.at(kind) += change; }, true);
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

TEST(DemandMissObservation, UncacheableRequestOnlyCountsOutstandingLoad)
{
    std::array<int, 5> counts{};
    DemandMissObservation observation;
    observation.begin([&](unsigned kind, int change) { counts.at(kind) += change; }, false);
    observation.observe(0, true);
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 1, 0}));
    observation.finish();
    EXPECT_EQ(counts, (std::array<int, 5>{0, 0, 0, 0, 0}));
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
