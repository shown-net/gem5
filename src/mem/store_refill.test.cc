// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "mem/store_refill.hh"
#include "mem/tso_ordered_store.hh"

namespace gem5
{

TEST(StreamingDrain, FenceWaitsAcrossPublicationAndReorderedReplies)
{
    auto owner = std::make_shared<StreamingDrain>();
    StreamingStore first(owner, 8), second(owner, 8);
    auto copy = first.clone();
    EXPECT_FALSE(owner->waiting(0));
    owner->admit();
    owner->admit();
    second.drain->acknowledge(90);
    EXPECT_TRUE(owner->waiting(82));
    static_cast<StreamingStore &>(*copy).drain->acknowledge(83);
    EXPECT_TRUE(owner->waiting(89));
    EXPECT_FALSE(owner->waiting(90));
    owner->admit();
    EXPECT_TRUE(owner->waiting(91));
    owner->acknowledge(112);
    EXPECT_FALSE(owner->waiting(112));
}

TEST(StoreRefill, DataProbeSeesFirstAuthorization)
{
    StoreRefill data(true, {});
    auto copy = data.clone();
    auto &queued = static_cast<StoreRefill &>(*copy);
    EXPECT_EQ(queued.authorizedAt(), MaxTick);
    data.authorize(9);
    data.authorize(17);
    EXPECT_EQ(queued.authorizedAt(), 9);
    EXPECT_TRUE(queued.fetchData);
}

TEST(StoreRefill, PermissionWaitKeepsTheStoresRetirementTime)
{
    StoreRefill data(true, {});
    StoreRefill permission(false, data);
    auto copy = permission.clone();
    auto &queued = static_cast<StoreRefill &>(*copy);
    EXPECT_FALSE(queued.fetchData);
    EXPECT_TRUE(data.fetchData);
    EXPECT_EQ(queued.authorizedAt(), MaxTick);
    data.authorize(11);
    permission.authorize(23);
    EXPECT_EQ(queued.authorizedAt(), 11);
    EXPECT_EQ(data.authorizedAt(), 11);
}

TEST(StoreRefill, SquashedOrMissHasNoPair)
{
    unsigned calls = 0;
    auto report = [&](auto) { ++calls; };
    StoreRefill probe(true, report), miss(false, report);
    probe.local(5, 18);
    miss.publish(11);
    EXPECT_EQ(0, calls);
}

TEST(StoreRefill, PublicationAndLocalService)
{
    using Phase = StoreRefill::Phase;
    for (Tick at : {7, 8, 9, 19, 20, 21}) {
        unsigned calls = 0;
        StoreRefill observed(true, [&](auto phase) {
            ++calls;
            EXPECT_EQ(at <= 8 ? Phase::Later :
                      at < 20 ? Phase::InFlight : Phase::Ready, phase);
        });
        auto copy = observed.clone();
        auto &probe = static_cast<StoreRefill &>(*copy);
        if (at < 8)
            observed.publish(at);
        probe.local(8, 20);
        if (at >= 8)
            observed.publish(at);
        observed.local(100, 110);
        EXPECT_EQ(1, calls);
    }
}

} // namespace gem5
