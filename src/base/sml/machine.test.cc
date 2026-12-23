// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/join.hh"
#include "base/sml/memory_progress.hh"
#include "base/sml/phase.hh"
#include "base/sml/service_slot.hh"
#include "base/sml/service_wait.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::sml
{
namespace
{

template<class Event>
void
compareStep(Phase<ServiceWaitTable> &compact,
            dsl::sm<ServiceWaitTable> &reference, Event event)
{
    using Table = ServiceWaitTable;
    EXPECT_EQ(reference.process_event(event), compact.process_event(event));
    EXPECT_EQ(reference.is(dsl::state<Table::Waiting>),
              compact.is(dsl::state<Table::Waiting>));
    EXPECT_EQ(reference.is(dsl::state<Table::Contending>),
              compact.is(dsl::state<Table::Contending>));
    EXPECT_EQ(reference.is(dsl::X), compact.is(dsl::X));
}

TEST(SmlMachine, PhaseFollowsTheSameServiceWaitTable)
{
    using Table = ServiceWaitTable;
    static_assert(sizeof(Phase<Table>) == 1);
    Phase<Table> compact, other;
    dsl::sm<Table> reference;
    compareStep(compact, reference, Table::StillBlocked{});
    compareStep(compact, reference, Table::Granted{});
    compareStep(compact, reference, Table::MustIssue{});
    compareStep(compact, reference, Table::Invalidated{});
    compareStep(compact, reference, Table::MustIssue{});
    compareStep(compact, reference, Table::Granted{});
    compareStep(compact, reference, Table::Cancel{});
    EXPECT_TRUE(compact.is(dsl::X));
    EXPECT_TRUE(other.is(dsl::state<Table::Waiting>));
}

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
    request.beginOffer();
    request.finishOffer(false);
    port.mustIssue();
    EXPECT_TRUE(request.retrying());
    port.invalidated();
    EXPECT_THROW(port.granted(), GTestException);
    EXPECT_TRUE(port.waiting());
    port.mustIssue();
    port.granted();
    request.beginOffer();
    request.finishOffer(true);
    EXPECT_TRUE(port.done());
    EXPECT_FALSE(request.returned());
    request.detach();
    EXPECT_THROW(request.received(), GTestException);
    EXPECT_TRUE(request.detached());
}

} // anonymous namespace
} // namespace gem5::sml
