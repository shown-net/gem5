// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/execution_batch.hh"

#include <gtest/gtest.h>

#include <functional>
#include <string>

#include "base/gtest/logging.hh"
#include "cpu/o3/core_edge.hh"
#include "cpu/o3/load_round.hh"
#include "cpu/o3/sml/recovery.hh"
#include "cpu/o3/stage_link.hh"
#include "cpu/o3/internal_alu_work.hh"

namespace gem5::o3
{
namespace
{

TEST(ActionCycle, OneCoreThresholdAcrossTwoThreads)
{
    ActionCycle thread[2], core;
    for (unsigned i = 0; i < 4; ++i) {
        EXPECT_EQ(i / 2, thread[i % 2].add(10, 1));
        EXPECT_EQ(i, core.add(10, 1));
    }
    EXPECT_EQ(2, thread[1].units);
    EXPECT_EQ(4, core.units);
    EXPECT_EQ(0, core.add(11, 1));
    EXPECT_EQ(1, core.units);
}

TEST(ActionCycle, EdgeDetectNeedsAnEmptyCycle)
{
    ActionCycle ms;
    EXPECT_TRUE(ms.beginsRun(0));
    ms.add(0, 1);
    EXPECT_FALSE(ms.beginsRun(0));
    EXPECT_FALSE(ms.beginsRun(1));
    ms.add(1, 1);
    EXPECT_TRUE(ms.beginsRun(3));
}

TEST(RecoverySignal, ConsecutiveStallsShareOneRisingEdge)
{
    RecoverySignal signal;
    signal.level(true, false);
    auto count = signal.sample(3, true);
    EXPECT_EQ(3, count.cycles);
    EXPECT_FALSE(count.branch);
    EXPECT_TRUE(count.rising);
    signal.level(true, true);
    count = signal.sample(1, true);
    EXPECT_EQ(1, count.cycles);
    EXPECT_TRUE(count.branch);
    EXPECT_FALSE(count.rising);
    EXPECT_EQ(0, signal.sample(4, false).cycles);
    EXPECT_TRUE(signal.sample(1, true).rising);
    signal.level(false, false);
    EXPECT_EQ(0, signal.sample(1, true).cycles);
}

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

TEST(LocalDeadline, RecycleMiddleAndReenterWithTiedAges)
{
    EndpointQueue<Endpoint> queue;
    Endpoint::Inst first{1}, sibling{2}, last{3};
    std::string trace;
    queue.append(15, {&last, [&] { trace += 'F'; }});
    queue.append(10, {&last, [&] { trace += 'X'; }});
    queue.append(5, {&first, [&] {
        trace += 'A';
        // The final entry at 5 has been removed. Reuse that storage
        // now, cancel a later sibling, then insert between deadlines.
        queue.append(5, {&sibling, [&] { trace += 'B'; }});
        queue.withdraw(10, &last);
        queue.append(9, {&last, [&] { trace += 'E'; }});
        queue.append(9, {&first, [&] { trace += 'C'; }});
        queue.append(9, {&first, [&] { trace += 'D'; }});
    }});
    EXPECT_EQ(queue.drain(8), 2u);
    EXPECT_EQ(queue.next(), 9u);
    EXPECT_EQ(queue.drain(15), 4u);
    EXPECT_EQ(trace, "ABCDEF");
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

// Components write into the same log so the whole edge can be observed
// without a second set of dispatch methods in the CPU.
struct Observer
{
    std::string trace;
    std::vector<int> activeThreads{0};
    bool frontend = true, work = true;
    Tick iqSelectionFinishedAt = MaxTick;
    Tick next = 12;

    Observer &commit = *this, &bac = *this, &fetch = *this;
    Observer &decode = *this, &rename = *this, &iew = *this;
    Observer &instQueue = *this, &ldstQueue = *this;

    void beginEdge() { trace = "begin"; }
    void receiveTraps() { trace += " traps"; }
    void receiveRedirects() { trace += " redirects"; }
    void openPorts() { trace += " ports"; }
    void offerTargets() { trace += " targets"; }
    void receiveSignals() { trace += " signals"; }
    void supplyRename() { trace += " supply"; }
    void requestBytes() { trace += " bytes"; }
    void offerDecoded() { trace += " decode"; }
    void allocate() { trace += " allocate"; }
    void serviceReturns() { trace += " returns"; }
    Tick nextExecutionDeadline() const { return work ? 10 : 11; }
    void deliver() { trace += " deliver"; }
    void dispatchFromRename() { trace += " dispatch"; }
    unsigned readyCount() const { return work; }
    void executeInsts() { trace += " execute"; }
    void serviceLoads() { trace += " loads"; }
    void publishResults(std::size_t &published)
    {
        EXPECT_EQ(iqSelectionFinishedAt == 10, published != 0);
        trace += published == 0 ? " early" : published == 1 ? " read" : " late";
        ++published;
    }
    bool selectionReady() const { return work; }
    void scheduleReadyInsts() { trace += " select"; }
    void noIssue() { trace += " no-issue"; }
    void validateReads()
    {
        EXPECT_EQ(iqSelectionFinishedAt, 10);
        trace += " validate";
    }
    void writebackStores() { trace += " stores"; }
    void finishCycle() { trace += " credits"; }
    void resolveRedirects() { trace += " resolve"; }
    void retire() { trace += " retire"; }
    void publish() { trace += " commit"; }
    Tick settleEdge() { trace += " settle"; return next; }
    void arrangeEdge(Tick due)
    {
        EXPECT_EQ(due, next);
        trace += " arm";
    }
};

TEST(CoreEdge, WritebackBeforeSelectionAndLateValidation)
{
    const std::string start = "begin traps redirects ports targets signals ";
    const std::string work = "supply bytes allocate returns deliver dispatch "
                             "execute loads";
    const std::string finish = " read validate late stores credits resolve "
                               "retire commit settle";
    Observer core;
    runCoreEdge(core, 10);
    EXPECT_EQ(core.trace, start + work + " early select" + finish + " arm");

    Observer waiting;
    waiting.work = false;
    waiting.next = MaxTick;
    runCoreEdge(waiting, 10);
    EXPECT_EQ(waiting.trace, start +
        "supply bytes allocate returns dispatch loads early no-issue" +
        finish);

    Observer suspended;
    suspended.activeThreads.clear();
    suspended.frontend = false;
    runCoreEdge(suspended, 10);
    EXPECT_EQ(suspended.trace, start + "bytes decode allocate returns deliver "
              "dispatch execute loads early select read validate late stores "
              "credits commit settle arm");
}

TEST(LocalDeadline, SquashAcrossBatchesPreservesSurvivors)
{
    struct Offer { Endpoint::Inst *inst; };
    Endpoint::Inst oldest{1}, retry{2}, wrong{3};
    EndpointQueue<Offer> queue;
    for (Tick t : {2, 3, 4, 5})
        queue.append(t, {&wrong});
    queue.append(3, {&oldest});
    queue.append(5, {&retry});
    queue.discardIf([](const Offer &o) { return o.inst->seqNum > 2; });
    EXPECT_EQ(queue.next(), 3u);
    EXPECT_EQ(queue.take().inst, &oldest);
    queue.append(4, {&retry});
    EXPECT_EQ(queue.next(), 4u);
    EXPECT_EQ(queue.take().inst, &retry);
    EXPECT_EQ(queue.next(), 5u);
    EXPECT_EQ(queue.take().inst, &retry);
    EXPECT_EQ(queue.next(), MaxTick);
}

TEST(Arbitration, MixedLoadsCompeteOnceByAge)
{
    struct Inst { unsigned seqNum; };
    struct Offer { Inst *inst; };
    Inst oldest{1}, retry{2}, fresh{3}, later{4};
    std::vector<Offer> ready{{&fresh}, {&oldest}, {&retry}}, round;
    openLoadRound(ready, round);
    ASSERT_EQ(round.size(), 3u);
    EXPECT_EQ(round[0].inst, &oldest);
    EXPECT_EQ(round[1].inst, &retry);
    ready.push_back({&later}); // synchronous arrival during the grant
    ready.push_back(round[2]); // denied, retry next round
    ASSERT_EQ(round.size(), 3u);
    EXPECT_EQ(round[2].inst, &fresh);
    round.clear();
    openLoadRound(ready, round);
    ASSERT_EQ(round.size(), 2u);
    EXPECT_EQ(round[0].inst, &fresh);
    EXPECT_EQ(round[1].inst, &later);
    EXPECT_TRUE(ready.empty());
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
        InternalAluWork service(15);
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
