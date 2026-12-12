// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/execution_batch.hh"

#include <gtest/gtest.h>

#include <functional>
#include <vector>

namespace gem5::o3
{
namespace
{

class ExecutionBatchTest : public ::testing::Test
{
  protected:
    struct Work
    {
        int inst;
        std::function<void()> run;
        void process() { run(); }
    };
    struct Counts
    {
        unsigned executionCallbacks = 0;
        unsigned executionEndpoints = 0;
        unsigned executionPreemptions = 0;
    } stats;
    using Batch = ExecutionBatch<Work, Counts>;

    EventQueue events{"execution batch"};
    Batch *latest = nullptr;
    std::vector<int> order;

    Batch *
    put(int id, Tick when = 10, Event::Priority p = 49,
        std::function<void()> after = {})
    {
        return Batch::append(events, stats, latest, when, p,
            Work{id, [this, id, after] {
                order.push_back(id);
                if (after)
                    after();
            }});
    }

    void SetUp() override { curEventQueue(&events); }
    void
    TearDown() override
    {
        EXPECT_TRUE(events.empty());
        EXPECT_TRUE(events.debugVerify());
        EXPECT_EQ(latest, nullptr);
        curEventQueue(nullptr);
    }
};

TEST_F(ExecutionBatchTest, ContinuousRun)
{
    std::vector<int> expected;
    for (int i = 0; i < 20; ++i) {
        put(i);
        expected.push_back(19 - i);
    }
    events.serviceEvents(10);
    EXPECT_EQ(order, expected);
    EXPECT_EQ(stats.executionCallbacks, 1);
    EXPECT_EQ(stats.executionEndpoints, 20);
    EXPECT_EQ(stats.executionPreemptions, 0);
}

TEST_F(ExecutionBatchTest, ExternalEventBetweenGroups)
{
    EventFunctionWrapper marker([&] { order.push_back(3); },
                                "marker", false, 49);
    events.schedule(&marker, 20);
    put(1);
    put(2);
    events.reschedule(&marker, 10);
    put(4);
    put(5);
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{5, 4, 3, 2, 1}));
    EXPECT_EQ(stats.executionCallbacks, 2);
}

TEST_F(ExecutionBatchTest, InsertInCallback)
{
    EventFunctionWrapper marker([&] { order.push_back(4); },
                                "marker", false, 49);
    put(1);
    put(2);
    put(3, 10, 49, [&] {
        events.schedule(&marker, 10);
        put(5);
        put(6, 10, 48);
        put(7, 10, 50);
    });
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{3, 6, 5, 4, 2, 1, 7}));
    EXPECT_EQ(stats.executionCallbacks, 5);
    EXPECT_EQ(stats.executionPreemptions, 1);
}

TEST_F(ExecutionBatchTest, DropAndRearm)
{
    auto *early = put(1);
    put(2);
    put(3);
    auto *late = put(4, 20);
    early->withdraw(2);
    late->withdraw(4);
    EXPECT_EQ(latest, nullptr);
    put(4);
    early->withdraw(3);
    EXPECT_TRUE(events.debugVerify());
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{4, 1}));
    EXPECT_EQ(stats.executionEndpoints, 2);
}

TEST_F(ExecutionBatchTest, DropAllWhileProcessing)
{
    auto *batch = put(1);
    put(2);
    put(3, 10, 49, [&] {
        put(4);
        batch->withdraw(1);
        batch->withdraw(2);
    });
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{3, 4}));
    EXPECT_EQ(stats.executionCallbacks, 2);
    EXPECT_EQ(stats.executionEndpoints, 2);
    EXPECT_EQ(stats.executionPreemptions, 0);
}

TEST_F(ExecutionBatchTest, DropOldestBeforeAndDuringProcessing)
{
    auto *batch = put(1);
    put(2);
    put(3);
    put(4);
    batch->withdraw(1);
    put(5, 10, 49, [&] { batch->withdraw(2); });
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{5, 4, 3}));
    EXPECT_EQ(stats.executionCallbacks, 1);
    EXPECT_EQ(stats.executionEndpoints, 3);
}

TEST_F(ExecutionBatchTest, WithdrawSingleAndReplace)
{
    put(1)->withdraw(1);
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(latest, nullptr);
    put(2);
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{2}));
    EXPECT_EQ(stats.executionCallbacks, 1);
    EXPECT_EQ(stats.executionEndpoints, 1);
}

TEST_F(ExecutionBatchTest, DropPreemptedSuffix)
{
    auto *batch = put(1);
    put(2, 10, 49, [&] { put(3, 10, 49, [&] { batch->withdraw(1); }); });
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{2, 3}));
    EXPECT_EQ(stats.executionCallbacks, 2);
    EXPECT_EQ(stats.executionPreemptions, 1);
}

TEST_F(ExecutionBatchTest, AlternatingDeadlinesKeepTheirOwnLifoOrder)
{
    EndpointQueue<Work, Counts> queue;
    for (int id = 0; id < 8; ++id) {
        queue.append(events, stats, 385, 385 * (1 + id % 2), 49,
                     Work{id, [this, id] { order.push_back(id); }});
    }
    events.serviceEvents(770);
    EXPECT_EQ(order, (std::vector<int>{6, 4, 2, 0, 7, 5, 3, 1}));
    EXPECT_EQ(stats.executionEndpoints, 8);
    EXPECT_EQ(stats.executionCallbacks, 2);
}

TEST_F(ExecutionBatchTest, SharedCallbackRetainsTieOrderAndWithdrawal)
{
    EndpointQueue<Work, Counts> queue;
    auto add = [&](int id) {
        return queue.append(events, stats, 10, 10, 49,
            Work{id, [this, id] { order.push_back(id); }});
    };
    auto *oldest = add(1);
    auto *withdrawn = add(2);
    auto *youngest = add(3);
    EXPECT_EQ(oldest, withdrawn);
    EXPECT_EQ(withdrawn, youngest);
    withdrawn->withdraw(2);
    events.serviceEvents(10);
    EXPECT_EQ(order, (std::vector<int>{3, 1}));
    EXPECT_EQ(stats.executionCallbacks, 1);
    EXPECT_EQ(stats.executionEndpoints, 2);
}

TEST_F(ExecutionBatchTest, ReusedBucketNeverOwnsAnotherDeadline)
{
    EndpointQueue<Work, Counts> queue;
    auto add = [&](int id, Tick due) {
        return queue.append(events, stats, 10, due, 49,
            Work{id, [this, id] { order.push_back(id); }});
    };
    auto *first = add(1, 10);
    auto *later = add(2, 90);
    first->withdraw(1);
    EXPECT_EQ(later, add(3, 90));
    put(4, 90, 49);
    EXPECT_NE(later, add(5, 90));
    add(6, 10);
    events.serviceEvents(90);
    EXPECT_EQ(order, (std::vector<int>{6, 5, 4, 3, 2}));
    EXPECT_EQ(stats.executionEndpoints, 5);
    EXPECT_EQ(stats.executionCallbacks, 4);
}

} // anonymous namespace
} // namespace gem5::o3
