// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/service_wait.hh"
#include "cpu/o3/sml/operand_progress.hh"
#include "cpu/o3/sml/rename_value.hh"
#include "cpu/o3/sml/stage_claim.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{

TEST(RenameValue, EncodedImmediateAndAccumulatedOffsetAreIndependent)
{
    EXPECT_TRUE(fitsSignedOffset(-1024, 1024));
    EXPECT_FALSE(fitsSignedOffset(1024, 1024));
    EXPECT_TRUE(fitsSignedOffset(1023, 1024));
    EXPECT_FALSE(fitsSignedOffset(-1025, 1024));
    EXPECT_FALSE(fitsSignedOffset(0, 0));
    EXPECT_TRUE(canMergeOffset(0, 1023, 256));
    EXPECT_TRUE(canMergeOffset(127, 254, 256));
    EXPECT_FALSE(canMergeOffset(254, 381, 256));
    EXPECT_TRUE(canMergeOffset(-128, -256, 256));
    EXPECT_FALSE(canMergeOffset(-256, -257, 256));
    EXPECT_TRUE(canMergeOffset(512, 1024, 0));
}

TEST(RenameValue, AdmissionCanBeReconsideredUntilPublication)
{
    RenameValue result;
    EXPECT_FALSE(result.active());
    result.select(true, false);
    EXPECT_TRUE(result.deferred());
    result.select(false, false);
    EXPECT_FALSE(result.active());
    result.select(true, false);
    result.select(true, true);
    EXPECT_TRUE(result.direct());
    result.publish();
    EXPECT_TRUE(result.published());
    EXPECT_THROW(result.select(true, false), GTestException);
    EXPECT_THROW(result.publish(), GTestException);
    result.squash();
    EXPECT_TRUE(result.published());
}

TEST(RenameValue, OneProjectionAndNoPublicationAfterSquash)
{
    RenameValue value;
    value.select(true, false);
    EXPECT_THROW(value.publish(), GTestException);
    value.wake();
    EXPECT_FALSE(value.deferred());
    EXPECT_THROW(value.wake(), GTestException);
    value.publish();
    EXPECT_TRUE(value.published());
    for (int stage = 0; stage < 3; ++stage) {
        RenameValue old;
        old.select(true, stage == 0);
        if (stage == 2)
            old.wake();
        old.squash();
        old.squash();
        EXPECT_TRUE(old.cancelled());
        EXPECT_THROW(old.publish(), GTestException);
    }
}

TEST(RenameValue, ProjectedIntegerKeepsItsFlagGrant)
{
    RenameValue value;
    value.split();
    EXPECT_TRUE(value.offsetWaiting());
    EXPECT_FALSE(value.bypassesIQ());
    value.select(true, false);
    EXPECT_TRUE(value.bypassesIQ());
    value.split();
    EXPECT_THROW(value.publish(), GTestException);
    value.wake();
    EXPECT_TRUE(value.offsetQueued());
    EXPECT_FALSE(value.bypassesIQ());
    EXPECT_THROW(value.split(), GTestException);
    value.publish();
    EXPECT_TRUE(value.flagsOnly());
    EXPECT_FALSE(value.bypassesIQ());
    EXPECT_FALSE(value.published());
    EXPECT_THROW(value.publish(), GTestException);
    value.squash();
    EXPECT_TRUE(value.cancelled());

    RenameValue wrong_path;
    wrong_path.split();
    wrong_path.wake();
    wrong_path.squash();
    EXPECT_THROW(wrong_path.publish(), GTestException);
}

TEST(ServiceWait, NotificationWithoutNewService)
{
    sml::ServiceWait wait;
    ASSERT_TRUE(wait.waiting());
    wait.stillBlocked();
    EXPECT_TRUE(wait.waiting());
    wait.resumed();
    EXPECT_TRUE(wait.done());
    EXPECT_THROW(wait.resumed(), GTestException);
    EXPECT_THROW(wait.granted(), GTestException);
}

TEST(ServiceWait, InvalidationBeforeRegrant)
{
    sml::ServiceWait wait;
    EXPECT_THROW(wait.granted(), GTestException);
    wait.mustIssue();
    EXPECT_TRUE(wait.contending());
    EXPECT_THROW(wait.resumed(), GTestException);
    wait.invalidated();
    EXPECT_TRUE(wait.waiting());
    wait.mustIssue();
    wait.granted();
    EXPECT_TRUE(wait.done());
    EXPECT_THROW(wait.granted(), GTestException);
}

TEST(ServiceWait, SquashWhileBlockedOrContending)
{
    for (bool ready : {false, true}) {
        sml::ServiceWait wait;
        if (ready)
            wait.mustIssue();
        wait.cancel();
        EXPECT_TRUE(wait.done());
        EXPECT_THROW(wait.mustIssue(), GTestException);
        EXPECT_THROW(wait.resumed(), GTestException);
    }
}

TEST(OperandProgress, ReadMissKeepsTheGrantAndRequiresRealInput)
{
    OperandProgress read;
    EXPECT_TRUE(read.hint());
    EXPECT_THROW(read.launch(), GTestException);
    EXPECT_FALSE(read.inputsReady());
    read.expire();
    EXPECT_TRUE(read.hint());
    read.reserveRead();
    EXPECT_TRUE(read.reading());
    EXPECT_FALSE(read.executing());
    read.readDue(false);
    EXPECT_TRUE(read.waiting());
    EXPECT_FALSE(read.hint());
    EXPECT_TRUE(read.inputsReady());
    EXPECT_FALSE(read.inputsReady());
    read.launch();
    EXPECT_TRUE(read.executing());
    read.resultDue();
    read.complete();
    EXPECT_TRUE(read.completed());
}

TEST(OperandProgress, PartialNamedReadCanMissAgain)
{
    OperandProgress read;
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_TRUE(read.inputsReady());
        read.reserveRead();
        read.readDue(false);
        read.resultDue();
        EXPECT_TRUE(read.waiting());
    }
    EXPECT_TRUE(read.inputsReady());
    read.resultDue();
    EXPECT_TRUE(read.candidate());
    read.delay();
    EXPECT_TRUE(read.inputsReady());
    read.reserveRead();
    read.readDue(true);
    read.resultDue();
    EXPECT_TRUE(read.executing());
    EXPECT_THROW(read.reserveRead(), GTestException);
}

TEST(OperandProgress, RevokeAtEveryObservationPoint)
{
    for (unsigned stage = 0; stage < 6; ++stage) {
        OperandProgress read;
        if (stage == 1) EXPECT_TRUE(read.hint());
        if (stage >= 2) EXPECT_TRUE(read.inputsReady());
        if (stage >= 3) read.reserveRead();
        if (stage >= 4) read.readDue(stage == 5);
        read.cancel();
        EXPECT_TRUE(read.cancelled());
        EXPECT_FALSE(read.inputsReady());
        EXPECT_THROW(read.resultDue(), GTestException);
        EXPECT_THROW(read.cancel(), GTestException);
    }
}

TEST(StageClaim, ArrivalAndReleaseBelongToIndependentOwners)
{
    struct Instruction { StageClaim rob, iq; } inst;
    PendingClaims<Instruction *> rob, iq;
    rob.reserve(&inst, inst.rob, 0);
    iq.reserve(&inst, inst.iq, 2);
    iq.arrive(inst.iq);
    EXPECT_TRUE(iq.empty());
    EXPECT_TRUE(inst.rob.reserved());
    EXPECT_TRUE(inst.iq.resident());
    EXPECT_EQ(1, inst.iq.releaseOne());
    EXPECT_EQ(0, inst.iq.releaseOne());
    EXPECT_THROW(iq.withdraw(inst.iq), GTestException);
    inst.iq.release();
    EXPECT_THROW(inst.iq.release(), GTestException);
    rob.arrive(inst.rob);
    EXPECT_EQ(0, inst.rob.slots());
    EXPECT_TRUE(inst.rob.resident());
    iq.reserve(&inst, inst.iq, 1);
    iq.arrive(inst.iq);
    inst.iq.release();
    inst.rob.release();
    EXPECT_FALSE(inst.rob.held());
    EXPECT_FALSE(inst.iq.held());
}

TEST(StageClaim, UnorderedRemovalPreservesOlderAndOtherThreadMembers)
{
    struct Member
    {
        ThreadID threadNumber;
        InstSeqNum seqNum;
        StageClaim claim{};
    };
    Member a{0, 1}, b{0, 3}, c{1, 4}, d{0, 5}, e{0, 7};
    PendingClaims<Member *> queue;
    for (auto *member : {&a, &b, &c, &d, &e})
        queue.reserve(member, member->claim, 1);
    EXPECT_THROW(queue.reserve(&a, a.claim, 1), GTestException);
    queue.arrive(b.claim);
    queue.cancelAfter(0, 1, [&](Member *member) {
        queue.withdraw(member->claim);
    });
    EXPECT_TRUE(b.claim.resident());
    EXPECT_TRUE(a.claim.reserved());
    EXPECT_TRUE(c.claim.reserved());
    EXPECT_FALSE(d.claim.held());
    EXPECT_FALSE(e.claim.held());
    EXPECT_THROW(queue.arrive(d.claim), GTestException);
    queue.arrive(c.claim);
    queue.withdraw(a.claim);
    EXPECT_TRUE(queue.empty());
    b.claim.release();
    c.claim.release();
}

} // namespace gem5::o3
