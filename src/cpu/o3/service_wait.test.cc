// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/service_wait.hh"
#include "cpu/o3/flag_entries.hh"
#include "cpu/o3/sml/operand_progress.hh"
#include "cpu/o3/sml/rename_value.hh"
#include "cpu/o3/stage_claim.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{

TEST(FlagEntries, DataAndStandaloneFlagsShareCapacity)
{
    FlagEntries entries;
    entries.init(8, 2);
    entries.allocate(4, 3, false);
    EXPECT_EQ(entries.available(3), 2u);
    EXPECT_FALSE(entries.fits(3, 3, 0));
    EXPECT_TRUE(entries.fits(3, 2, 2));
    EXPECT_FALSE(entries.fits(3, 2, 3));
    EXPECT_THROW(entries.allocate(4, 3, true), GTestException);
    entries.release(2);
    EXPECT_EQ(entries.available(3), 2u);
    entries.release(4);
    EXPECT_EQ(entries.available(3), 3u);
}

TEST(FlagEntries, ZeroExtraKeepsProjectionWithoutExtraCapacity)
{
    FlagEntries entries;
    EXPECT_FALSE(entries.supportsProjection());
    entries.init(8, 0);
    EXPECT_TRUE(entries.supportsProjection());
    entries.allocate(3, 2, true);
    EXPECT_TRUE(entries.fits(2, 1, 0));
    EXPECT_FALSE(entries.fits(2, 1, 1));
    entries.release(3);
    EXPECT_EQ(entries.available(2), 2u);
}

TEST(FlagEntries, ProjectionsCanReachTheCombinedLimit)
{
    FlagEntries entries;
    entries.init(8, 2);
    entries.allocate(1, 1, true);
    entries.allocate(3, 1, true);
    EXPECT_TRUE(entries.fits(1, 1, 0));
    EXPECT_TRUE(entries.fits(1, 0, 1));
    EXPECT_FALSE(entries.fits(1, 1, 1));
    entries.allocate(4, 1, true);
    EXPECT_EQ(entries.available(1), 0u);
    EXPECT_THROW(entries.allocate(5, 1, true), GTestException);
    entries.release(3);
    EXPECT_EQ(entries.available(1), 1u);
    entries.allocate(3, 1, false);
    EXPECT_FALSE(entries.fits(1, 0, 1));
    entries.release(4);
    EXPECT_TRUE(entries.fits(1, 0, 1));
    EXPECT_FALSE(entries.fits(1, 1, 0));
    entries.release(3);
    entries.release(1);
    EXPECT_TRUE(entries.fits(1, 1, 2));
}

TEST(RenameValue, EncodedImmediateAndAccumulatedOffsetShareRange)
{
    EXPECT_TRUE(fitsSignedOffset(-1024, 1024));
    EXPECT_FALSE(fitsSignedOffset(1024, 1024));
    EXPECT_TRUE(fitsSignedOffset(1023, 1024));
    EXPECT_FALSE(fitsSignedOffset(-1025, 1024));
    EXPECT_FALSE(fitsSignedOffset(0, 0));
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
        if (stage == 1) {
            EXPECT_TRUE(read.hint());
        } else if (stage >= 2) {
            EXPECT_TRUE(read.inputsReady());
        }
        if (stage >= 3)
            read.reserveRead();
        if (stage >= 4)
            read.readDue(stage == 5);
        read.cancel();
        EXPECT_TRUE(read.cancelled());
        EXPECT_FALSE(read.inputsReady());
        EXPECT_THROW(read.resultDue(), GTestException);
        EXPECT_THROW(read.cancel(), GTestException);
    }
}

TEST(StageClaim, ArrivalAndReleaseBelongToIndependentOwners)
{
    StageClaim rob, iq;
    rob.reserve(0);
    iq.reserve(2);
    iq.arrive();
    EXPECT_TRUE(rob.reserved());
    EXPECT_TRUE(iq.resident());
    EXPECT_EQ(1u, iq.releaseOne());
    EXPECT_EQ(0u, iq.releaseOne());
    EXPECT_THROW(iq.withdraw(), GTestException);
    iq.release();
    EXPECT_THROW(iq.release(), GTestException);
    rob.arrive();
    EXPECT_EQ(0u, rob.slots());
    EXPECT_TRUE(rob.resident());
    iq.reserve(1);
    iq.arrive();
    iq.release();
    rob.release();
    EXPECT_FALSE(rob.held());
    EXPECT_FALSE(iq.held());
}

TEST(StageClaim, RevokeBeforeDispatchAfterRobArrival)
{
    StageClaim rob, iq;
    rob.reserve(1);
    iq.reserve(2);
    rob.arrive();
    iq.withdraw();
    EXPECT_TRUE(rob.resident());
    EXPECT_FALSE(iq.held());
    EXPECT_THROW(iq.arrive(), GTestException);
    EXPECT_THROW(rob.withdraw(), GTestException);
    rob.release();
    iq.reserve(1);
    EXPECT_THROW(iq.reserve(1), GTestException);
    iq.withdraw();
}

} // namespace gem5::o3
