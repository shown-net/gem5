// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "cpu/o3/serial_service.hh"

namespace gem5::o3
{

TEST(SerialService, DivideAssistEntryAndBody)
{
    for (bool tiny : {false, true}) {
        SerialService service(divideAssistProgram(tiny));
        unsigned entry = 0, body = 0, delivered = 0, busy = 0;
        unsigned runs = 0;
        bool previous = false;
        for (unsigned i = 0; i < 100 && !service.done(); ++i) {
            const auto p = service.advance();
            entry += p.entry;
            body += p.retired;
            delivered += p.delivered;
            runs += p.delivered && !previous;
            previous = p.delivered;
            busy += p.active;
            while (service.needsPort())
                service.grant();
        }
        EXPECT_TRUE(service.done());
        EXPECT_EQ(entry, 3u);
        EXPECT_EQ(runs, 6u);
        EXPECT_EQ(body, tiny ? 39u : 37u);
        EXPECT_EQ(delivered, body + 1);
        EXPECT_EQ(busy, 81u);
    }
}

TEST(SerialService, ReceiverAndRevocationAreIndependentOfRedirectCause)
{
    for (const auto &plan : {directionTransition(true),
                             directionTransition(false),
                             divideAssistProgram(true),
                             farReturnProgram(false),
                             systemCallProgram(), *exceptionProgram(14)}) {
        SerialService service(plan);
        unsigned supply = 0, cancelled = 0, dropped = 0;
        for (unsigned n = 0; !service.done(); ++n) {
            ASSERT_LT(n, 600);
            const auto p = service.advance();
            if (p.receiver) {
                ++supply;
                EXPECT_EQ(p.branchRedirect,
                          plan.kind == SerialProgram::Kind::Direction);
            } else {
                EXPECT_EQ(0u, p.delivered);
            }
            EXPECT_LE(p.dropped, p.cancelled);
            cancelled += p.cancelled;
            dropped += p.dropped;
            while (service.needsPort())
                service.grant();
        }
        EXPECT_EQ(supply, plan.compute);
        EXPECT_EQ(cancelled, plan.redirects);
        EXPECT_EQ(dropped, plan.redirects ? 1u : 0u);
    }
}

TEST(SerialService, DirectionSwitchCancelsBeforeSelection)
{
    for (bool set : {true, false}) {
        auto plan = directionTransition(set);
        SerialService s(plan);
        unsigned delivered = 0, retired = 0, executed = 0, active = 0;
        for (int n = 0; n < 100 && !s.done(); ++n) {
            const auto p = s.advance();
            delivered += p.delivered;
            retired += p.retired;
            active += p.active;
            while (s.needsPort()) {
                ++executed;
                s.grant();
            }
        }
        EXPECT_TRUE(s.done());
        EXPECT_EQ(plan.body + plan.redirects, delivered);
        EXPECT_EQ(plan.body, retired);
        EXPECT_EQ(plan.body, executed);
        EXPECT_EQ(plan.compute, active);
    }
}

TEST(SerialService, SamePrivilegeReturnsAccountForControlPackets)
{
    for (bool restoreFlags : {false, true}) {
        auto program = farReturnProgram(restoreFlags);
        ASSERT_TRUE(program.valid());
        SerialService s(program);
        unsigned delivered = 0, retired = 0, executed = 0;
        unsigned blocked = 0, active = 0;
        unsigned steering = 0;
        for (int cycle = 0; cycle < 200 && !s.done(); ++cycle) {
            blocked += s.blocked();
            auto p = s.advance();
            EXPECT_EQ(0u, p.dropped + p.entry);
            EXPECT_LE(p.control, 1u);
            EXPECT_FALSE(p.control && p.delivered);
            steering += p.control;
            delivered += p.delivered;
            retired += p.retired;
            active += p.active;
            if (s.needsPort()) {
                ++executed;
                s.grant();
            }
        }
        EXPECT_TRUE(s.done());
        EXPECT_EQ(program.body, delivered);
        EXPECT_EQ(program.body, retired);
        EXPECT_EQ(program.fixedActions, executed);
        EXPECT_EQ(program.startup, blocked);
        EXPECT_EQ(program.compute + program.startup, active);
        EXPECT_GT(steering, program.startup);
    }
}

TEST(SerialService, UserSyscallKeepsArchitecturalUpdatesInTheIsa)
{
    SerialService service(systemCallProgram());
    unsigned delivered = 0, retired = 0, actions = 0;
    for (unsigned cycle = 0; !service.done(); ++cycle) {
        ASSERT_LT(cycle, 100u);
        const auto p = service.advance();
        delivered += p.delivered;
        retired += p.retired;
        while (service.needsPort()) {
            service.grant();
            ++actions;
        }
    }
    EXPECT_EQ(delivered, 33u);
    EXPECT_EQ(retired, 30u);
    EXPECT_EQ(actions, 28u);
}

TEST(SerialService, OnlyQualifiedExceptionEntriesConsumePackets)
{
    for (unsigned vector : {0, 1, 8, 10, 32, 128})
        EXPECT_FALSE(exceptionProgram(vector));
    for (unsigned vector : {3, 6, 13, 14}) {
        const auto plan = exceptionProgram(vector);
        ASSERT_TRUE(plan);
        EXPECT_TRUE(plan->valid());
        auto incomplete = *plan;
        --incomplete.compute;
        EXPECT_FALSE(incomplete.valid());
        SerialService service(*plan);
        unsigned delivered = 0, retired = 0, cancelled = 0, executed = 0;
        for (unsigned cycle = 0; !service.done(); ++cycle) {
            ASSERT_LT(cycle, 600u);
            const auto p = service.advance();
            EXPECT_LE(p.delivered, 4u);
            delivered += p.delivered;
            retired += p.retired;
            cancelled += p.cancelled;
            if (service.needsPort()) {
                const auto mask = service.portMask();
                EXPECT_EQ(service.advance().delivered, 0u);
                EXPECT_EQ(service.portMask(), mask);
            }
            while (service.needsPort()) {
                service.grant();
                ++executed;
            }
        }
        EXPECT_EQ(delivered, retired + cancelled);
        EXPECT_EQ(retired, plan->body);
        EXPECT_EQ(cancelled, plan->redirects);
        EXPECT_EQ(executed, plan->fixedActions);
    }
}

TEST(SerialService, ARefusedActionHoldsThePacket)
{
    SerialService service(directionTransition(true));
    while (!service.needsPort() && !service.done())
        service.advance();
    ASSERT_TRUE(service.needsPort());
    EXPECT_TRUE(service.allocationBlocked());
    const auto mask = service.portMask();
    const auto held = service.advance();
    EXPECT_FALSE(held.receiver);
    EXPECT_EQ(held.delivered, 0u);
    EXPECT_EQ(held.retired, 0u);
    EXPECT_EQ(service.portMask(), mask);
}

} // namespace gem5::o3
