// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/join.hh"
#include "base/sml/memory_progress.hh"
#include "base/sml/service_slot.hh"
#include "base/sml/service_wait.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::sml
{
namespace
{

TEST(SmlMachine, JoinedInputsOnlyOfferOneCandidate)
{
    struct Address {};
    struct Data {};
    Join<Address, Data> first, second;
    EXPECT_FALSE(first.arrive(Address{}));
    EXPECT_FALSE(second.arrive(Data{}));
    EXPECT_FALSE(first.arrive(Address{}));
    EXPECT_FALSE(first.has<Data>());
    EXPECT_TRUE(first.arrive(Data{}));
    EXPECT_TRUE(first.ready());
    EXPECT_FALSE(second.ready());
    EXPECT_TRUE(second.arrive(Address{}));
    EXPECT_FALSE(first.arrive(Data{}));
    EXPECT_FALSE(second.arrive(Address{}));
}

TEST(SmlMachine, ServiceEndsBeforeSlotReuse)
{
    ServiceSlot first, second;
    EXPECT_THROW(first.release(10), GTestException);
    EXPECT_TRUE(first.tryAcquire(3));
    EXPECT_FALSE(first.tryAcquire(5));
    EXPECT_EQ(MaxTick, first.nextReady());
    first.release(11);
    EXPECT_THROW(first.release(12), GTestException);
    EXPECT_TRUE(second.tryAcquire(5));
    second.release(5);
    EXPECT_TRUE(second.tryAcquire(5));
    EXPECT_FALSE(first.tryAcquire(10));
    EXPECT_EQ(11, first.nextReady());
    EXPECT_TRUE(first.tryAcquire(11));
    first.release(18);
    EXPECT_TRUE(first.tryAcquire(90));
}

TEST(SmlMachine, ReadinessAndTransportHaveSeparateOwners)
{
    ServiceWait port;
    MemoryProgress request;
    request.translated();
    request.submit([] { return false; });
    port.mustIssue();
    EXPECT_TRUE(request.retrying());
    port.invalidated();
    EXPECT_THROW(port.granted(), GTestException);
    EXPECT_TRUE(port.waiting());
    port.mustIssue();
    port.granted();
    request.submit([] { return true; });
    EXPECT_TRUE(port.done());
    EXPECT_FALSE(request.returned());
    request.detach();
    EXPECT_THROW(request.received(), GTestException);
    EXPECT_TRUE(request.detached());
}

} // anonymous namespace
} // namespace gem5::sml
