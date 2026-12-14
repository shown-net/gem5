// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/execution_batch.hh"

#include <gtest/gtest.h>

#include <functional>
#include <string>

#include "base/gtest/logging.hh"
#include "cpu/o3/sml/arbitration.hh"
#include "cpu/o3/sml/core_edge.hh"
#include "cpu/o3/sml/timestamp_service.hh"
#include "cpu/o3/sml/recovery.hh"
#include "cpu/o3/stage_link.hh"

namespace gem5::o3
{
namespace
{

struct Endpoint
{
    unsigned inst;
    std::function<void()> callback;
    void process() { callback(); }
};

TEST(LocalDeadline, WithdrawDuringReleaseAndRearm)
{
    EndpointQueue<Endpoint> queue;
    std::string trace;
    queue.append(8, {1, [&] { trace += 'X'; }});
    queue.append(9, {2, [&] { trace += 'C'; }});
    queue.append(8, {3, [&] {
        trace += 'A';
        queue.withdraw(8, 1u);
        queue.append(8, {4, [&] { trace += 'B'; }});
    }});
    EXPECT_EQ(queue.drain(7), 0);
    EXPECT_EQ(queue.drain(8), 2);
    EXPECT_EQ(queue.next(), 9);
    EXPECT_EQ(queue.drain(12), 1);
    EXPECT_EQ(trace, "ABC");
    EXPECT_EQ(queue.next(), MaxTick);
}

struct Observer
{
    std::string trace;
    bool recovery = false, work = true, wake = true;
    void begin() { trace += 'B'; }
    void supply() { trace += 'F'; }
    void allocate() { trace += 'R'; }
    void memory() { trace += 'M'; }
    bool executionDue() const { return work; }
    void deliver() { trace += 'D'; }
    void dispatch() { trace += 'A'; }
    bool canExecute() const { return !recovery; }
    bool hasExecution() const { return work; }
    void execute() { trace += 'E'; }
    void publish() { trace += 'W'; }
    bool canSelect() const { return work; }
    void select() { trace += 'I'; }
    void noIssue() { trace += '-'; }
    void validate() { trace += 'V'; }
    void retire() { trace += 'C'; }
    void settle() { trace += 'S'; }
    bool timed() const { return wake; }
    void arm() { trace += 'A'; }
};

TEST(CoreEdge, WritebackBeforeSelectionAndLateValidation)
{
    Observer core;
    using Table = CoreEdge<Observer>;
    boost::sml::sm<Table, boost::sml::testing> edge{core};
    EXPECT_TRUE(edge.process_event(ClockEdge{}));
    EXPECT_EQ(core.trace, "BFRMDAEWIVCSA");
    EXPECT_TRUE(edge.is(boost::sml::state<Table::Idle>));
    core.trace.clear();
    core.recovery = true;
    EXPECT_TRUE(edge.process_event(ClockEdge{}));
    EXPECT_EQ(core.trace, "BFRMDAVCSA");
    core.trace.clear();
    core.work = core.recovery = core.wake = false;
    EXPECT_TRUE(edge.process_event(ClockEdge{}));
    EXPECT_EQ(core.trace, "BFRMAW-VCS");
    unsigned visited = 0;
    edge.visit_current_states([&](auto) { ++visited; });
    EXPECT_EQ(visited, 1);
}

TEST(Arbitration, DeniedAndSkippedCandidatesCannotSpin)
{
    unsigned cursor = 0, accepted = 0, denied = 0, rounds = 0;
    const Admission result[] = {Admission::Skip, Admission::Retry,
                                Admission::Grant, Admission::Grant};
    for (int i = 0; i < 2; ++i) {
        arbitrate([&] { return cursor < 4 && accepted < 1; },
                  [&] { return result[cursor++]; },
                  [&] { ++accepted; }, [&] { ++denied; }, [&] { ++rounds; });
    }
    EXPECT_EQ(cursor, 3);
    EXPECT_EQ(accepted, 1);
    EXPECT_EQ(denied, 1);
    EXPECT_EQ(rounds, 2);
}

TEST(Arbitration, MixedLoadsCompeteOnceByAge)
{
    struct Inst { unsigned seqNum; };
    struct Offer { Inst *inst; };
    Inst oldest{1}, retry{2}, fresh{3}, later{4};
    std::vector<Offer> ready{{&fresh}, {&oldest}, {&retry}}, round;
    std::vector<unsigned> accepted, denied;
    auto probe = [&](const Offer &offer) {
        if (offer.inst == &oldest)
            return Admission::Skip; // squashed
        return accepted.empty() ? Admission::Grant : Admission::Retry;
    };
    auto grant = [&](const Offer &offer) {
        accepted.push_back(offer.inst->seqNum);
        ready.push_back({&later});
    };
    auto defer = [&](const Offer &offer) {
        denied.push_back(offer.inst->seqNum);
        ready.push_back(offer);
    };
    arbitrateLoads(ready, round, probe, grant, defer);
    EXPECT_EQ(accepted, std::vector<unsigned>{2});
    EXPECT_EQ(denied, std::vector<unsigned>{3});
    EXPECT_TRUE(round.empty());
    ASSERT_EQ(ready.size(), 2);
    accepted.clear();
    denied.clear();
    arbitrateLoads(ready, round, probe, grant, defer);
    EXPECT_EQ(accepted, std::vector<unsigned>{3});
    EXPECT_EQ(denied, std::vector<unsigned>{4});
}

TEST(Recovery, AcknowledgementReleasesOnlyTheCurrentCutoff)
{
    struct Credits
    {
        uint64_t expected = 0;
        unsigned released = 0;
        void release() { ++released; }
    } credits;
    RecoveryControl<Credits> control(credits);
    control.start(1);
    EXPECT_TRUE(control.waiting());
    EXPECT_FALSE(control.canAllocate());
    EXPECT_EQ(credits.expected, 1);
    control.start(2);
    control.record(1);
    EXPECT_FALSE(control.canAllocate());
    EXPECT_EQ(credits.released, 0);
    control.record(2);
    EXPECT_TRUE(control.canAllocate());
    EXPECT_TRUE(control.canAllocate());
    EXPECT_EQ(credits.expected, 0);
    EXPECT_EQ(credits.released, 1);
    control.granted();
    EXPECT_FALSE(control.active());
    control.start(3);
    control.clear();
    control.record(4);
    control.start(4);
    EXPECT_TRUE(control.canAllocate());
    EXPECT_EQ(credits.released, 2);
}

TEST(Timestamp, IndependentPortAndClockRegions)
{
    for (bool clock_first : {false, true}) {
        TimestampService service;
        for (unsigned i = 0; i < 15; ++i) {
            EXPECT_FALSE(service.ready(clock_first));
            ASSERT_TRUE(service.needsPort());
            service.grant();
        }
        EXPECT_FALSE(service.needsPort());
        EXPECT_EQ(service.ready(false), clock_first);
        EXPECT_TRUE(service.ready(true));
        EXPECT_TRUE(service.ready(true));
    }
}

TEST(StageLink, LateProducerAndDrain)
{
    StageLink<unsigned> link;
    StageLink<unsigned>::Inbox early, slow;
    link.bindFeedback(early, 0);
    link.bindFeedback(slow, 3);
    unsigned released = 0;
    auto clear = [&](auto &value) {
        if (value) ++released;
        value = 0;
    };
    link.observe(7);
    link.output() = 33;
    EXPECT_EQ(*early.operator->(), 0);
    link.publish(7, true, clear);
    EXPECT_EQ(link.next(), 8);
    link.observe(8);
    EXPECT_EQ(*early.operator->(), 33);
    link.publish(8, false, clear);
    EXPECT_EQ(released, 0);
    EXPECT_EQ(link.next(), 10);
    link.observe(10);
    EXPECT_EQ(*early.operator->(), 0);
    EXPECT_EQ(*slow.operator->(), 33);
    link.publish(10, false, clear);
    EXPECT_EQ(released, 1);
    EXPECT_EQ(link.next(), MaxTick);
}

TEST(StageLink, EachReceiverOwnsItsObservationAndRelease)
{
    using Link = StageLink<std::unique_ptr<unsigned>>;
    Link link;
    Link::Inbox rob, iew, same;
    link.bind(rob, 1);
    link.bind(iew, 2);
    link.bind(same);
    unsigned released = 0;
    auto clear = [&](auto &p) {
        if (p) ++released;
        p.reset();
    };
    for (unsigned cycle = 0; cycle < 10; ++cycle) {
        link.observe(cycle);
        if (cycle) {
            ASSERT_TRUE(*rob.operator->());
            EXPECT_EQ(**rob.operator->(), cycle - 1);
        }
        if (cycle >= 2) {
            ASSERT_TRUE(*iew.operator->());
            EXPECT_EQ(**iew.operator->(), cycle - 2);
        }
        link.output() = std::make_unique<unsigned>(cycle);
        EXPECT_EQ(**same.operator->(), cycle);
        link.publish(cycle, true, clear);
    }
    EXPECT_EQ(released, 8);
    EXPECT_EQ(link.next(), 10u);
    link.reset();
    EXPECT_EQ(link.next(), MaxTick);
    link.observe(20);
    EXPECT_FALSE(*rob.operator->());
    EXPECT_FALSE(*iew.operator->());
}

} // anonymous namespace
} // namespace gem5::o3
