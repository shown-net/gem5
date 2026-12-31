// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/join.hh"
#include "base/sml/memory_progress.hh"
#include "base/sml/store_group.hh"
#include "cpu/o3/physical_byte_coverage.hh"
#include "cpu/o3/sml/store_progress.hh"
#include "cpu/o3/store_address_check.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

TEST(StoreAddressCheck, HistoryStopsAfterBothStages)
{
    StoreAddressCheck check(20, 3, 2);
    EXPECT_FALSE(check.recent(MaxTick));
    EXPECT_FALSE(check.recent(15));
    EXPECT_FALSE(check.recent(17));
    EXPECT_TRUE(check.recent(18));
    EXPECT_TRUE(check.recent(20));
    EXPECT_FALSE(check.recent(21));
    EXPECT_FALSE(StoreAddressCheck(20, 0, 0).recent(20));
}

TEST(StoreAddressCheck, DelayedTranslationStillNeedsPhysicalComparison)
{
    StoreAddressCheck check(20, 3, 2);
    EXPECT_FALSE(check.recent(17));
    EXPECT_EQ(check.aliasReady(), 0);
    check.observe(19, 0, true, true);
    check.observe(19, 64, false, false);
    check.observe(18, 128, true, false);
    EXPECT_EQ(check.aliasReady(), 22);
    EXPECT_EQ(check.publicationReady(), 0);
}

TEST(StoreAddressCheck, SameLineGrantsShareExclusion)
{
    StoreAddressCheck check(20, 3, 2);
    check.observe(19, 0, false, false);
    check.observe(19, 0, false, false);
    EXPECT_EQ(check.publicationReady(), 0);
    check.observe(18, 64, false, false);
    EXPECT_EQ(check.publicationReady(), 0);
    EXPECT_EQ(check.aliasReady(), 0);
}

TEST(StoreAddressCheck, NewestGrantsWinInEitherOrder)
{
    for (const bool latest_first : {false, true}) {
        StoreAddressCheck check(20, 3, 2);
        if (latest_first)
            check.observe(20, 0, false, false);
        check.observe(19, 64, false, false);
        check.observe(19, 128, false, false);
        if (!latest_first)
            check.observe(20, 0, false, false);
        EXPECT_EQ(check.publicationReady(), 21);
        check.observe(20, 64, true, false);
        EXPECT_EQ(check.publicationReady(), 22);
        EXPECT_EQ(check.aliasReady(), 23);
    }
}

TEST(StoreAddressCheck, PublicationAndAliasCanBeDisabledSeparately)
{
    StoreAddressCheck alias(6, 3, 0);
    StoreAddressCheck grants(6, 0, 2);
    StoreAddressCheck visible(6, 3, 2);
    for (Addr line : {0, 64}) {
        alias.observe(6, line, true, false);
        grants.observe(6, line, true, false);
        visible.observe(4, line, false, false);
    }
    EXPECT_EQ(alias.aliasReady(), 9);
    EXPECT_EQ(alias.publicationReady(), 0);
    EXPECT_EQ(grants.aliasReady(), 0);
    EXPECT_EQ(grants.publicationReady(), 8);
    EXPECT_EQ(visible.publicationReady(), 0);
}

TEST(LoadStoreChecks, OnlyEncounteredStoresCanTrainOrRecover)
{
    LoadStoreChecks checks;
    checks.record(24).predicted = true;
    checks.record(24).bypassed = true;
    checks.record(16).bypassed = true; // Disjoint page offsets.
    EXPECT_TRUE(checks.lookup(24).predicted);
    EXPECT_FALSE(checks.lookup(20).predicted); // Known between unknowns.
    EXPECT_FALSE(checks.lookup(20).bypassed);
    EXPECT_FALSE(checks.lookup(16).predicted);
    EXPECT_TRUE(checks.lookup(16).bypassed);

    checks.cancelAttempt();
    EXPECT_FALSE(checks.lookup(24).bypassed);
    EXPECT_FALSE(checks.lookup(16).bypassed);
    EXPECT_TRUE(checks.lookup(24).predicted);
    checks.record(16).bypassed = true;
    EXPECT_FALSE(checks.lookup(24).bypassed);

    // The same LQ slot on the corrected path has no old subscriptions.
    checks.clear();
    EXPECT_FALSE(checks.lookup(16).bypassed);
    EXPECT_FALSE(checks.lookup(24).predicted);
}

TEST(PhysicalLineCoverage, LocalPublicationMustProveDisjointBytes)
{
    using Coverage = PhysicalLineCoverage;
    const Coverage::Lines read = {{0x4000, (uint64_t(1) << 63) | 0xf0}};
    EXPECT_TRUE(Coverage::disjointWrite(read, 0x4000, 0x4000, 4, {}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4003, 2, {}));
    EXPECT_TRUE(Coverage::disjointWrite(read, 0x4000, 0x4003, 2,
                                        {true, false}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4003, 2,
                                         {false, true}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x403f, 1, {}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4000, 64, {}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4000, 4, {true}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x403e, 4, {}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4040, 4, {}));
    EXPECT_FALSE(Coverage::disjointWrite({}, 0x4000, 0x4000, 4, {}));
    EXPECT_FALSE(Coverage::disjointWrite(read, 0x4000, 0x4000, 0, {}));
}

TEST(StoreSources, OriginalRangesSurvivePartialOverwrite)
{
    StoreSources bytes;
    bytes.record(64, 8, 8, 11);
    EXPECT_EQ(bytes[7].sequence, 0);
    EXPECT_EQ(bytes[8].sequence, 11);
    EXPECT_EQ(bytes[16].sequence, 0);
    bytes.record(64, 0, 16, 13);
    bytes.record(64, 4, 4, 17);
    bytes.record(64, 63, 1, 21);
    EXPECT_EQ(bytes.youngest(), 21);
    EXPECT_EQ(bytes[0].sequence, 13);
    EXPECT_EQ(bytes[5].offset, 4);
    EXPECT_EQ(bytes[5].width, 4);
    EXPECT_EQ(bytes[5].sequence, 17);
    EXPECT_EQ(bytes[8].offset, 0);
    EXPECT_EQ(bytes[8].width, 16);
    EXPECT_EQ(bytes[8].sequence, 13);
    EXPECT_EQ(bytes[62].sequence, 0);
    EXPECT_EQ(bytes[63].sequence, 21);
    bytes.record(64, 0, 64, 22);
    for (unsigned byte = 0; byte < 64; ++byte)
        EXPECT_EQ(bytes[byte].sequence, 22);
}

TEST(PacketProgress, RepliesBeforeRetryAndAtLastAdmission)
{
    // Enumerate both early and delayed returns at every possible rejected
    // prefix. Only the rejected packet may be attempted a second time.
    for (unsigned count = 1; count <= 8; ++count) {
        for (unsigned stop = 0; stop < count; ++stop) {
            for (unsigned early = 0; early <= stop; ++early) {
                sml::PacketProgress packets;
                unsigned accepted = 0;
                EXPECT_FALSE(packets.admit(count, [&](unsigned next) {
                    EXPECT_EQ(accepted, next);
                    if (next == stop)
                        return false;
                    ++accepted;
                    return true;
                }));
                EXPECT_EQ(stop, packets.outstanding());
                for (unsigned i = 0; i < early; ++i) {
                    EXPECT_FALSE(packets.lastResponse(count));
                    packets.finishResponse();
                }
                EXPECT_EQ(early != 0, packets.hasReply());
                EXPECT_TRUE(packets.admit(count, [&](unsigned next) {
                    EXPECT_EQ(accepted, next);
                    ++accepted;
                    return true;
                }));
                EXPECT_EQ(count, accepted);
                for (unsigned i = early; i < count; ++i) {
                    EXPECT_EQ(count - i, packets.outstanding());
                    EXPECT_EQ(i + 1 == count, packets.lastResponse(count));
                    packets.finishResponse();
                }
                EXPECT_EQ(0u, packets.outstanding());
            }
        }
    }
}

TEST(PacketProgress, DetachedPrefixOnlyDrainsItsAdmissions)
{
    sml::MemoryProgress request;
    sml::PacketProgress packets;
    request.translate();
    request.translated();
    request.beginOffer();
    EXPECT_FALSE(packets.admit(3, [](unsigned i) { return i < 2; }));
    request.finishOffer(false);
    packets.finishResponse();
    request.detach();
    EXPECT_FALSE(request.maySend());
    EXPECT_FALSE(packets.lastResponse(3));
    packets.finishResponse();
    EXPECT_EQ(0u, packets.outstanding());
    EXPECT_FALSE(request.returned());
}

TEST(MemoryProgress, LastAdmissionAndLastReply)
{
    sml::MemoryProgress request;
    EXPECT_FALSE(request.started());
    EXPECT_THROW(request.beginOffer(), GTestException);
    request.translate();
    EXPECT_TRUE(request.translating());
    EXPECT_FALSE(request.maySend());
    request.translated();
    EXPECT_TRUE(request.maySend());
    EXPECT_THROW(request.finishOffer(true), GTestException);
    request.beginOffer();
    EXPECT_FALSE(request.maySend());
    EXPECT_THROW(request.beginOffer(), GTestException);
    request.finishOffer(false);
    request.beginOffer();
    request.finishOffer(false);
    EXPECT_TRUE(request.retrying());
    EXPECT_FALSE(request.issued());
    EXPECT_THROW(request.received(), GTestException);
    request.beginOffer();
    request.finishOffer(true);
    EXPECT_TRUE(request.issued());
    EXPECT_FALSE(request.maySend());
    EXPECT_FALSE(request.returned());
    EXPECT_THROW(request.beginOffer(), GTestException);
    request.received();
    EXPECT_TRUE(request.returned());
    EXPECT_THROW(request.received(), GTestException);
}

TEST(MemoryProgress, FaultBeforeOrAfterTranslation)
{
    for (unsigned stage = 0; stage < 3; ++stage) {
        sml::MemoryProgress request;
        request.translate();
        if (stage >= 1)
            request.translated();
        if (stage >= 2) {
            request.beginOffer();
            request.finishOffer(false);
        }
        request.fault();
        EXPECT_TRUE(request.faulted());
        EXPECT_FALSE(request.maySend());
        EXPECT_THROW(request.beginOffer(), GTestException);
        request.detach();
        EXPECT_TRUE(request.detached());
    }
}

TEST(MemoryProgress, LateCallbacksCannotPublishAfterSquash)
{
    for (unsigned stage = 0; stage < 5; ++stage) {
        sml::MemoryProgress request;
        request.translate();
        if (stage >= 1)
            request.translated();
        if (stage >= 2) {
            request.beginOffer();
            request.finishOffer(false);
        }
        if (stage >= 3) {
            request.beginOffer();
            request.finishOffer(true);
        }
        if (stage >= 4)
            request.received();
        request.detach();
        EXPECT_TRUE(request.detached());
        EXPECT_FALSE(request.maySend());
        EXPECT_THROW(request.translated(), GTestException);
        EXPECT_THROW(request.received(), GTestException);
    }
}

TEST(MemoryProgress, LocalOrForwardedValue)
{
    sml::MemoryProgress request;
    request.translated();
    request.localComplete();
    EXPECT_TRUE(request.returned());
    EXPECT_FALSE(request.maySend());
    EXPECT_THROW(request.beginOffer(), GTestException);
    EXPECT_THROW(request.localComplete(), GTestException);
}

TEST(StoreProgress, AddressAndDataCanArriveInEitherOrder)
{
    struct Address {};
    struct Data {};
    sml::Join<Address, Data> operands;
    EXPECT_FALSE(operands.arrive(Address{}));
    EXPECT_TRUE(operands.has<Address>());
    EXPECT_FALSE(operands.has<Data>());
    EXPECT_FALSE(operands.arrive(Address{}));
    EXPECT_TRUE(operands.arrive(Data{}));
    EXPECT_TRUE(operands.ready());
    EXPECT_FALSE(operands.arrive(Data{}));
    operands = {};
    EXPECT_FALSE(operands.ready());
    EXPECT_FALSE(operands.arrive(Data{}));
    EXPECT_TRUE(operands.has<Data>());
    EXPECT_TRUE(operands.arrive(Address{}));
    EXPECT_FALSE(operands.arrive(Address{}));
}

TEST(StoreProgress, DirectStoreOwnsOneOrderedReservation)
{
    StoreProgress store;
    EXPECT_FALSE(store.authorized());
    EXPECT_THROW(store.start(), GTestException);
    EXPECT_THROW(store.finish(), GTestException);
    store.permit();
    EXPECT_TRUE(store.eligible());
    EXPECT_THROW(store.permit(), GTestException);
    EXPECT_THROW(store.accept(), GTestException);
    store.start();
    EXPECT_TRUE(store.started());
    EXPECT_FALSE(store.eligible());
    EXPECT_THROW(store.start(), GTestException);
    store.accept();
    EXPECT_FALSE(store.completed());
    EXPECT_THROW(store.accept(), GTestException);
    EXPECT_TRUE(store.finish());
    EXPECT_TRUE(store.completed());
    EXPECT_THROW(store.finish(), GTestException);
    store = {};
    EXPECT_FALSE(store.authorized());
}

TEST(StoreProgress, BufferHandoffAndFailedConditional)
{
    StoreProgress offloaded;
    offloaded.permit();
    sml::StoreGroup line;
    line.ordinary();
    EXPECT_FALSE(offloaded.finish());
    EXPECT_TRUE(offloaded.completed());
    line.reject();
    EXPECT_TRUE(line.maySend());
    line.sent();
    EXPECT_FALSE(line.maySend());
    line.received();
    EXPECT_TRUE(line.returned());

    StoreProgress conditional;
    conditional.permit();
    conditional.start();
    EXPECT_FALSE(conditional.finish());
    EXPECT_TRUE(conditional.completed());
}

TEST(StoreGroup, PartialRetryHoldsOneSlotUntilPublication)
{
    NtWcBank bank;
    sml::StoreGroup line;
    bank.allocate(1);
    line.openLine();
    EXPECT_TRUE(line.combining());
    EXPECT_THROW(line.sent(), GTestException);
    line.sealLine();
    bank.seal();
    for (unsigned retry = 0; retry < 2; ++retry) {
        line.reject();
        EXPECT_TRUE(line.maySend());
        EXPECT_EQ(1u, bank.used());
        EXPECT_EQ(0u, bank.toSeal(1, 1));
    }
    line.sent();
    bank.admit(false);
    EXPECT_TRUE(line.issued());
    EXPECT_EQ(1u, bank.used());
    EXPECT_EQ(0u, bank.toSeal(1, 4));
    EXPECT_THROW(line.sent(), GTestException);
    line.received();
    bank.reply(false);
    EXPECT_EQ(0u, bank.used());
    EXPECT_TRUE(line.returned());
    EXPECT_THROW(line.received(), GTestException);
}

TEST(StoreGroup, PressureDiscountsFreeAndPromisedSlotsPerBank)
{
    NtWcBank bank;
    for (unsigned i = 0; i < 7; ++i)
        bank.allocate(8);
    EXPECT_EQ(2u, bank.toSeal(8, 4));
    bank.seal();
    bank.admit(true);
    EXPECT_EQ(6u, bank.used());
    EXPECT_EQ(0u, bank.toSeal(8, 2));
    EXPECT_EQ(2u, bank.toSeal(8, 4));
    bank.seal();
    bank.admit(false);
    EXPECT_EQ(1u, bank.toSeal(8, 4));
    bank.seal();
    EXPECT_EQ(0u, bank.toSeal(8, 4));
    bank.reply(true);
    EXPECT_EQ(6u, bank.used());
    bank.reply(false);
    EXPECT_EQ(5u, bank.used());
    EXPECT_EQ(0u, bank.toSeal(8, 4));
}

TEST(StoreGroup, RepeatedPressureKeepsAtMostTwoPendingPerBank)
{
    NtWcBank banks[2];
    for (auto &bank : banks) {
        for (unsigned i = 0; i < 8; ++i)
            bank.allocate(8);
        EXPECT_EQ(2u, bank.toSeal(8, 4));
        bank.seal();
        bank.admit(false);
        EXPECT_EQ(1u, bank.toSeal(8, 4));
        bank.seal();
        EXPECT_EQ(0u, bank.toSeal(8, 4));
        bank.admit(false);
        EXPECT_EQ(0u, bank.toSeal(8, 4));
    }
    banks[0].reply(false);
    EXPECT_EQ(1u, banks[0].toSeal(8, 4));
    EXPECT_EQ(0u, banks[1].toSeal(8, 4));
    // A fence still seals every remaining open group.
    for (unsigned i = 0; i < 6; ++i)
        banks[1].seal();
    EXPECT_EQ(0u, banks[1].toSeal(8, 4));
}

} // anonymous namespace
} // namespace gem5::o3
