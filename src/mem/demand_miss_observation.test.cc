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

} // namespace gem5
