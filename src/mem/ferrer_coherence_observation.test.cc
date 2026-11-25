// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <gtest/gtest.h>

#include "mem/ferrer_coherence_observation.hh"

namespace gem5
{

TEST(FerrerCoherenceObservation, SharedRequestCopiesRetainPhasesUntilTheirActualEnd)
{
    std::array<int, FerrerCoherenceObservation::Count> counts{};
    FerrerCoherenceObservation observation;
    observation.bind([&](unsigned kind, int delta) { counts.at(kind) += delta; });
    auto copy = observation.clone();
    auto *same = dynamic_cast<FerrerCoherenceObservation *>(copy.get());
    ASSERT_NE(same, nullptr);
    EXPECT_TRUE(observation.beginMemory());
    EXPECT_FALSE(same->beginMemory());
    same->beginForward(FerrerCoherenceObservation::ForwardGetS);
    same->beginInvalidations(2);
    EXPECT_EQ(counts, (std::array<int, 4>{1, 1, 0, 1}));
    observation.acknowledge(1);
    EXPECT_EQ(counts, (std::array<int, 4>{1, 1, 0, 1}));
    same->acknowledge(1);
    observation.endMemory();
    EXPECT_EQ(counts, (std::array<int, 4>{0, 0, 0, 1}));
    same->finish();
    observation.finish();
    EXPECT_EQ(counts, (std::array<int, 4>{0, 0, 0, 0}));
}

} // namespace gem5
