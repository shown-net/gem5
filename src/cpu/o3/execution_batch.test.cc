// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/execution_batch.hh"

#include <gtest/gtest.h>

#include <functional>
#include <string>

#include "base/gtest/logging.hh"
#include "cpu/o3/sml/arbitration.hh"
#include "cpu/o3/sml/core_edge.hh"
#include "cpu/o3/timestamp_service.hh"
#include "cpu/o3/sml/recovery.hh"
#include "cpu/o3/stage_link.hh"

namespace gem5::o3
{
namespace
{

struct Endpoint
{
    struct Inst { unsigned seqNum; };
    Inst *inst;
    std::function<void()> callback;
    void process() { callback(); }
};

TEST(LocalDeadline, WithdrawDuringReleaseAndRearm)
{
    EndpointQueue<Endpoint> queue;
    std::string trace;
    Endpoint::Inst first{1}, sibling{2}, last{3};
    queue.append(8, {&sibling, [&] { trace += 'X'; }});
    queue.append(9, {&last, [&] { trace += 'C'; }});
    queue.append(8, {&first, [&] {
        trace += 'A';
        queue.withdraw(8, &sibling);
        queue.append(8, {&sibling, [&] { trace += 'B'; }});
    }});
    EXPECT_EQ(queue.drain(7), 0);
    EXPECT_EQ(queue.drain(8), 2);
    EXPECT_EQ(queue.next(), 9);
    EXPECT_EQ(queue.drain(12), 1);
    EXPECT_EQ(trace, "ABC");
    EXPECT_EQ(queue.next(), MaxTick);
}

TEST(LocalDeadline, WithdrawOnlyOneActionOfSameMember)
{
    struct Action {
        Endpoint::Inst *inst;
        unsigned index;
        unsigned *published;
        void process() { *published |= 1u << index; }
    };
    EndpointQueue<Action> queue;
    Endpoint::Inst member{7};
    unsigned published = 0;
    queue.append(9, {&member, 0, &published});
    queue.append(9, {&member, 1, &published});
    queue.withdrawIf(9, [](const Action &action) { return action.index == 1; });
    EXPECT_EQ(queue.drain(9), 1);
    EXPECT_EQ(published, 1);
}

struct Observer
{
    std::string trace;
    bool running = true, work = true, wake = true;
    bool component() const { return running; }
    void receive() { trace += 'R'; }
    void predict() { trace += 'P'; }
    void observeFetch() { trace += 'O'; }
    void fetch() { trace += 'B'; }
    void decode() { trace += 'd'; }
    void begin() { trace += 'B'; }
    void supply() { trace += 'F'; }
    void allocate() { trace += 'R'; }
    void memory() { trace += 'M'; }
    bool executionDue() const { return work; }
    void deliver() { trace += 'D'; }
    void dispatch() { trace += 'A'; }
    bool hasExecution() const { return work; }
    void execute() { trace += 'E'; }
    void loads() { trace += 'L'; }
    void publish() { trace += 'W'; }
    bool canSelect() const { return work; }
    void select() { trace += 'I'; }
    void noIssue() { trace += '-'; }
    void validate() { trace += 'V'; }
    void stores() { trace += 's'; }
    void returnCredits() { trace += 'c'; }
    bool active() const { return running; }
    void redirect() { trace += 'r'; }
    void complete() { trace += 'p'; }
    void retire() { trace += 'C'; }
    void settle() { trace += 'S'; }
    bool timed() const { return wake; }
    void arm() { trace += 'A'; }
};

TEST(CoreEdge, WritebackBeforeSelectionAndLateValidation)
{
    Observer core;
    runCoreEdge(core);
    EXPECT_EQ(core.trace, "BRPOFBRMDAELWIVscrCpSA");
    core.trace.clear();
    core.running = false;
    runCoreEdge(core);
    EXPECT_EQ(core.trace, "BRPOBdRMDAELWIVscpSA");
    core.trace.clear();
    core.running = true;
    core.work = core.wake = false;
    runCoreEdge(core);
    EXPECT_EQ(core.trace, "BRPOFBRMALW-VscrCpS");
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
    RecoveryControl control;
    control.start(1, 0);
    EXPECT_TRUE(control.waiting());
    EXPECT_FALSE(control.observe(1));
    control.start(2, 0);
    control.record(1);
    EXPECT_FALSE(control.observe(1));
    control.record(2);
    control.record(1);
    EXPECT_TRUE(control.observe(1));
    EXPECT_FALSE(control.waiting());
    EXPECT_FALSE(control.observe(1));
    control.granted();
    EXPECT_FALSE(control.active());
    control.start(3, 0);
    control.clear();
    control.record(4);
    control.start(4, 0);
    EXPECT_TRUE(control.observe(1));
}

TEST(Recovery, RegisterReuseCanPrecedeMapVisibility)
{
    RecoveryControl control;
    control.start(1, 17);
    control.record(1);
    EXPECT_TRUE(control.observe(13));
    EXPECT_TRUE(control.restoring());
    EXPECT_EQ(control.readyAt(), 17);
    EXPECT_FALSE(control.observe(16));
    EXPECT_TRUE(control.restoring());
    EXPECT_FALSE(control.observe(17));
    EXPECT_FALSE(control.restoring());
    control.granted();
    EXPECT_FALSE(control.active());
}

TEST(Recovery, NewRedirectSupersedesEitherWait)
{
    RecoveryControl control;
    control.start(2, 22);
    control.record(2);
    EXPECT_TRUE(control.observe(19));
    control.start(3, 25);
    EXPECT_FALSE(control.observe(22));
    EXPECT_TRUE(control.waiting());
    EXPECT_FALSE(control.observe(26));
    EXPECT_TRUE(control.waiting());
    control.record(3);
    EXPECT_TRUE(control.observe(27));
    EXPECT_FALSE(control.restoring());
    control.start(4, 30);
    control.record(4);
    EXPECT_TRUE(control.observe(29));
    control.clear();
    EXPECT_FALSE(control.observe(30));
    EXPECT_FALSE(control.active());
}

TEST(Timestamp, IndependentPortAndClockRegions)
{
    for (bool clock_first : {false, true}) {
        TimestampService service(15);
        for (unsigned i = 0; i < 15; ++i) {
            EXPECT_FALSE(service.ready(clock_first ? 10 : 9, 10));
            ASSERT_TRUE(service.needsPort());
            service.grant();
        }
        EXPECT_FALSE(service.needsPort());
        EXPECT_EQ(service.ready(clock_first ? 10 : 9, 10), clock_first);
        EXPECT_TRUE(service.ready(10, 10));
        EXPECT_TRUE(service.ready(10, 10));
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

TEST(StageLink, SharedDelayPublishesOnceAndReleasesAfterLastDelay)
{
    StageLink<unsigned> link;
    StageLink<unsigned>::Inbox a, b, later, direct;
    link.bind(a, 1);
    link.bind(later, 3);
    link.bindFeedback(b, 0);
    link.bind(direct);
    unsigned released = 0;
    auto clear = [&](auto &value) {
        if (value) ++released;
        value = 0;
    };
    link.observe(3);
    link.output() = 8;
    EXPECT_EQ(*direct.operator->(), 8);
    EXPECT_EQ(*a.operator->(), 0);
    link.publish(3, true, clear);
    EXPECT_EQ(a.next(), 4);
    EXPECT_EQ(b.next(), 4);
    EXPECT_EQ(later.next(), 6);
    unsigned visits = 0;
    EXPECT_EQ(link.nextIf([&](unsigned) { ++visits; return false; }),
              MaxTick);
    EXPECT_EQ(visits, 2);

    link.observe(4);
    EXPECT_EQ(*a.operator->(), 8);
    EXPECT_EQ(a.operator->(), b.operator->());
    link.publish(4, false, clear);
    EXPECT_EQ(released, 0);
    link.observe(6);
    EXPECT_EQ(*b.operator->(), 0);
    EXPECT_EQ(*later.operator->(), 8);
    link.publish(6, false, clear);
    EXPECT_EQ(released, 1);

    link.reset();
    link.output() = 9;
    link.publish(8, true, clear);
    link.observe(9);
    EXPECT_EQ(*b.operator->(), 9);
    EXPECT_EQ(*a.operator->(), 9);
    EXPECT_EQ(*later.operator->(), 0);
    link.publish(9, false, clear);
    EXPECT_EQ(link.next(), 11);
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
