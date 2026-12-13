// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "base/sml/join.hh"
#include "base/sml/memory_progress.hh"
#include "cpu/o3/sml/store_progress.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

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
    EXPECT_FALSE(packets.admit(3, [](unsigned i) { return i < 2; }));
    request.reject();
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
    EXPECT_THROW(request.sent(), GTestException);
    request.translate();
    EXPECT_TRUE(request.translating());
    EXPECT_FALSE(request.maySend());
    request.translated();
    EXPECT_TRUE(request.maySend());
    request.reject();
    request.reject();
    EXPECT_TRUE(request.retrying());
    EXPECT_FALSE(request.issued());
    EXPECT_THROW(request.received(), GTestException);
    request.sent();
    EXPECT_TRUE(request.issued());
    EXPECT_FALSE(request.maySend());
    EXPECT_FALSE(request.returned());
    EXPECT_THROW(request.sent(), GTestException);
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
        if (stage >= 2)
            request.reject();
        request.fault();
        EXPECT_TRUE(request.faulted());
        EXPECT_FALSE(request.maySend());
        EXPECT_THROW(request.sent(), GTestException);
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
        if (stage >= 2)
            request.reject();
        if (stage >= 3)
            request.sent();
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
    EXPECT_THROW(request.sent(), GTestException);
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
    sml::MemoryProgress line;
    line.translated();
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

} // anonymous namespace
} // namespace gem5::o3
