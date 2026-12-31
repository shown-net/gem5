// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/ready_order.hh"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <set>
#include <vector>

namespace gem5::o3
{
namespace
{

TEST(ReplayVictims, CategoryPressureProtectsUnrelatedGroups)
{
    constexpr unsigned load = 2, math = 8;
    const std::vector<ReplayVictim> groups{
        {32, 1, load}, {28, 1, math}, {24, 1, math}};
    EXPECT_EQ(replayVictims(groups, 0, math), std::vector<InstSeqNum>{28});
    EXPECT_EQ(replayVictims(groups, 1, math), std::vector<InstSeqNum>{28});
    EXPECT_EQ(replayVictims(groups, 1, 0), std::vector<InstSeqNum>{32});
    EXPECT_EQ(replayVictims(groups, 0, load | math),
              (std::vector<InstSeqNum>{32, 28}));
    EXPECT_TRUE(replayVictims(groups, 0, 0).empty());
}

TEST(ReplayVictims, FailedAdmissionSuspendsNothing)
{
    constexpr unsigned load = 2, math = 8;
    const std::vector<ReplayVictim> groups{{32, 1, load}, {28, 1, load}};
    EXPECT_TRUE(replayVictims(groups, 0, load | math).empty());
    EXPECT_TRUE(replayVictims(groups, 3, load).empty());
    EXPECT_TRUE(replayVictims({}, 1, 0).empty());
}

TEST(ReplayVictims, SharedGroupCreditsAreCountedOnce)
{
    constexpr unsigned load = 2, math = 8;
    const std::vector<ReplayVictim> groups{
        {32, 1, 0}, {28, 2, load | math}};
    EXPECT_EQ(replayVictims(groups, 2, load | math),
              std::vector<InstSeqNum>{28});
    EXPECT_EQ(replayVictims(groups, 3, load | math),
              (std::vector<InstSeqNum>{28, 32}));
    EXPECT_TRUE(replayVictims(groups, 4, math).empty());
}

TEST(ReadyOrder, BlockedClassStaysInPlace)
{
    ReadyOrder order;
    order.offer(IntAluOp, 1, true, true);
    order.offer(FloatAddOp, 7, true, true);
    order.offer(IntMultOp, 4, true, true);
    auto it = order.begin();
    const auto *first = &*it;
    ++it; // no physical lane left for IntAlu this pass
    EXPECT_EQ(it->queue, IntMultOp);
    it = order.advance(it, 5);
    EXPECT_EQ(it->oldestInst, 5);
    it = order.advance(it, 9);
    EXPECT_EQ(it->oldestInst, 7);
    it = order.advance(it, std::nullopt);
    EXPECT_EQ(it->oldestInst, 9);
    it = order.advance(it, std::nullopt);
    EXPECT_EQ(it, order.end());
    EXPECT_EQ(first, &*order.begin());
    EXPECT_EQ(order.begin()->oldestInst, 1);
    order.clear();
    EXPECT_TRUE(order.empty());
    order.offer(IntAluOp, 20, true, true);
    EXPECT_EQ(first, &*order.begin());
    EXPECT_EQ(order.begin()->oldestInst, 20);
}

TEST(ReadyOrder, MixedIntegerServicesPreserveProgramAge)
{
    using Service = ExecutionService;
    ReadyOrder order;
    const auto counter = order.queueFor(
        IntAluOp, Service::PerfCounterRead, true);
    const auto setcc = order.queueFor(
        IntAluOp, Service::IntegerSelect, true);
    const auto fused = order.queueFor(
        IntAluOp, Service::IntegerSelect, false);
    EXPECT_NE(counter, setcc);
    EXPECT_NE(setcc, fused);
    EXPECT_EQ(fused, unsigned(IntAluOp));
    EXPECT_EQ(order.queueFor(MemReadOp, Service::Load, true),
              unsigned(MemReadOp));
    EXPECT_EQ(order.queueFor(IntAluOp, Service::Generic, true),
              unsigned(IntAluOp));

    order.offer(fused, 6, true, false);
    order.offer(setcc, 2, true, true);
    order.offer(counter, 1, true, true);
    auto it = order.begin();
    it->serviceReady = Cycles(10);
    ASSERT_TRUE(it->held(Cycles(9)));
    ++it;
    ASSERT_EQ(it->queue, setcc);
    it = order.advance(it, 7);
    ASSERT_EQ(it->queue, fused);
    it = order.advance(it, std::nullopt);
    ASSERT_EQ(it->oldestInst, 7);
    EXPECT_EQ(order.begin()->queue, counter);
    EXPECT_FALSE(order.begin()->held(Cycles(10)));
}

TEST(ReadyOrder, PhysicalMaskSeparatesNarrowAndWideActions)
{
    ReadyOrder order;
    constexpr auto alu = ExecutionService::IntegerAlu;
    constexpr unsigned narrow = (1u << 0) | (1u << 6);
    constexpr unsigned wide = narrow | (1u << 1) | (1u << 5) | (1u << 11);
    const auto rotate = order.queueFor(IntAluOp, alu, true, narrow);
    order.offer(rotate, 1, true, true);
    auto first = order.begin();
    const auto add = order.queueFor(IntAluOp, alu, true, wide);
    const auto native = order.queueFor(IntAluOp, alu, true);
    EXPECT_EQ(order.ports(rotate), narrow);
    EXPECT_EQ(order.ports(add), wide);
    EXPECT_EQ(order.ports(native), 0u);
    ASSERT_NE(rotate, add);
    ASSERT_NE(native, add);
    ASSERT_EQ(order.queueFor(IntAluOp, alu, false, narrow),
              unsigned(IntAluOp));
    // Allocating a new mask cannot invalidate the active head. Exhausted
    // p0/p6 still leave p1/p5/p11 available for a younger ADD.
    order.offer(add, 4, true, true);
    order.offer(native, 9, true, true);
    EXPECT_EQ(first->queue, rotate);
    auto it = std::next(first);
    ASSERT_EQ(it->queue, add);
    it = order.advance(it, std::nullopt);
    EXPECT_EQ(it->queue, native);
    order.clear();
    EXPECT_EQ(order.queueFor(IntAluOp, alu, true, wide), add);
    EXPECT_EQ(order.queueFor(IntAluOp, ExecutionService::IntegerShift,
                             true, narrow), rotate);
}

TEST(ReadyOrder, DifferentEligibilitySetsStopIndependently)
{
    ReadyOrder order;
    constexpr auto shift = ExecutionService::IntegerShift;
    constexpr unsigned left = 1u, right = 1u << 6;
    const auto either = order.queueFor(IntAluOp, shift, true, left | right);
    const auto a = order.queueFor(IntAluOp, shift, true, left);
    const auto b = order.queueFor(IntAluOp, shift, true, right);
    ASSERT_NE(a, b);
    EXPECT_NE(a, either);
    EXPECT_NE(b, either);
    order.offer(a, 1, true, true);
    order.offer(b, 2, true, true);
    order.begin()->serviceReady = Cycles(10);
    ASSERT_TRUE(order.begin()->held(Cycles(9)));
    EXPECT_FALSE(std::next(order.begin())->held(Cycles(9)));
    // Returning the IQ claim breaks the hold on its original heap.
    order.invalidateService(a);
    EXPECT_FALSE(order.uniform(a));
    EXPECT_TRUE(order.uniform(b));
}

TEST(ReadyOrder, IntervalFollowsTheServiceNotTheHead)
{
    ReadyOrder order;
    order.offer(FloatDivOp, 7, true, true);
    order.begin()->serviceReady = Cycles(144);
    // A late wake for an older member does not free a busy divider.
    order.offer(FloatDivOp, 2, false, true);
    order.offer(FloatDivOp, 9, false, true);
    EXPECT_EQ(order.begin()->oldestInst, 2);
    EXPECT_TRUE(order.begin()->held(Cycles(143)));
    auto next = order.advance(order.begin(), 7);
    EXPECT_TRUE(next->held(Cycles(143)));
    EXPECT_FALSE(next->held(Cycles(144)));
    // A younger member with another port mask must still be seen now.
    order.offer(FloatDivOp, 14, false, false);
    EXPECT_FALSE(order.uniform(FloatDivOp));
    EXPECT_FALSE(next->held(Cycles(143)));
    order.offer(FloatDivOp, 16, false, true);
    EXPECT_FALSE(order.uniform(FloatDivOp));
}

TEST(ReadyOrder, ReclaimedCreditOrNewHeapForgetsTheInterval)
{
    ReadyOrder order;
    order.offer(IntMultOp, 2, true, true);
    order.begin()->serviceReady = Cycles(22);
    order.invalidateService(IntMultOp);
    EXPECT_FALSE(order.begin()->held(Cycles(1)));
    EXPECT_FALSE(order.uniform(IntMultOp));
    order.advance(order.begin(), std::nullopt);
    order.offer(IntMultOp, 3, true, true);
    ASSERT_TRUE(order.uniform(IntMultOp));
    order.begin()->serviceReady = Cycles(42);
    order.advance(order.begin(), std::nullopt);
    order.offer(IntMultOp, 4, true, true);
    EXPECT_FALSE(order.begin()->held(Cycles(1)));
    order.clear();
    order.offer(IntMultOp, 5, true, false);
    EXPECT_FALSE(order.uniform(IntMultOp));
}

TEST(ReadyOrder, HeldClassesMatchPerEdgeServiceChecks)
{
    const OpClass ops[] = {IntMultOp, FloatAddOp, FloatDivOp, FloatMultOp};
    const unsigned intervals[] = {1, 2, 13, 3};
    for (unsigned first = 0; first < 4; ++first) {
        ReadyOrder order;
        std::array<std::set<InstSeqNum>, 4> heaps;
        std::array<unsigned, 4> next{};
        std::set<InstSeqNum> reference;
        for (unsigned n = 1; n <= 128; ++n) {
            const auto age = 1 + n * 29 % 128;
            auto &heap = heaps[age % 4];
            order.offer(ops[age % 4], age, heap.empty(), true);
            heap.insert(age);
            reference.insert(age);
        }
        for (unsigned edge = 0; edge < 512 && !reference.empty(); ++edge) {
            // Independent age scan with a two-port budget. The same lane
            // can also be taken by an external grant while we are waiting.
            if (edge % 17 == 0)
                next[first] = std::max(next[first], edge + 3);
            auto ready = next;
            std::vector<InstSeqNum> expected, selected;
            for (auto age : reference) {
                auto lane = age % 4;
                if (next[lane] > edge)
                    continue;
                expected.push_back(age);
                next[lane] = edge + intervals[lane];
                if (expected.size() == 2)
                    break;
            }
            for (auto age : expected)
                reference.erase(age);

            for (auto it = order.begin();
                 it != order.end() && selected.size() < 2;) {
                auto lane = it->oldestInst % 4;
                ASSERT_EQ(it->queue, ops[lane]);
                if (it->held(Cycles(edge))) {
                    ++it;
                    continue;
                }
                if (edge < ready[lane]) {
                    it->serviceReady = Cycles(ready[lane]);
                    ++it;
                    continue;
                }
                selected.push_back(it->oldestInst);
                ready[lane] = edge + intervals[lane];
                auto &heap = heaps[lane];
                heap.erase(heap.begin());
                it = heap.empty() ? order.advance(it, std::nullopt) :
                    order.advance(it, *heap.begin());
            }
            ASSERT_EQ(selected, expected);
        }
        EXPECT_TRUE(reference.empty());
        EXPECT_TRUE(order.empty());
    }
}

TEST(ReadyOrder, MatchesScanningEveryEligibleInstruction)
{
    const OpClass ops[] = {IntAluOp, FloatAddOp, IntMultOp, FloatDivOp};
    for (unsigned blocked = 0; blocked < 16; ++blocked) {
        ReadyOrder order;
        std::array<std::set<InstSeqNum>, Num_OpClasses> queues;
        std::set<InstSeqNum> expected;
        // Invert wakeup order within each heap, then add younger work.
        for (unsigned slot = 0; slot < 61; ++slot) {
            const InstSeqNum age = 1 + (slot * 23) % 61;
            const unsigned kind = (age * 7) % 4;
            auto op = ops[kind];
            auto &heap = queues[op];
            order.offer(op, age, heap.empty(), true);
            heap.insert(age);
            if (!(blocked & (1u << kind)))
                expected.insert(age);
        }
        std::vector<InstSeqNum> selected;
        for (auto it = order.begin(); it != order.end();) {
            auto &heap = queues[it->queue];
            ASSERT_FALSE(heap.empty());
            ASSERT_EQ(*heap.begin(), it->oldestInst);
            if (!expected.count(*heap.begin())) {
                ++it;
                continue;
            }
            selected.push_back(*heap.begin());
            heap.erase(heap.begin());
            it = heap.empty() ? order.advance(it, std::nullopt) :
                order.advance(it, *heap.begin());
        }
        EXPECT_EQ(selected, std::vector<InstSeqNum>(
            expected.begin(), expected.end()));
        for (auto it = order.begin(); it != order.end(); ++it)
            EXPECT_FALSE(expected.count(it->oldestInst));
    }
}

} // anonymous namespace
} // namespace gem5::o3
