// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/network/garnet/SwitchRequest.hh"

#include <gtest/gtest.h>

#include "mem/ruby/network/garnet/PortActivity.hh"

namespace gem5::ruby::garnet
{
namespace
{

TEST(SwitchService, ASecondCallbackCannotGrantTwice)
{
    SwitchService service;
    PortActivity ports;
    ports.init(133);
    ports.mark(0);
    ports.mark(64);
    ports.mark(132);
    unsigned cursor = 63;
    auto grant = [&](Tick when) {
        if (!service.open(when))
            return -1;
        SwitchRequest winner;
        for (int i = ports.next(); i >= 0; i = ports.next(i + 1))
            winner.consider(i, 2, cursor);
        if (winner.inport >= 0) {
            ports.clear(winner.inport);
            cursor = (winner.inport + 1) % 133;
        }
        return winner.inport;
    };
    EXPECT_EQ(grant(0), 64);
    ports.mark(65);
    EXPECT_EQ(grant(0), -1);
    EXPECT_EQ(grant(4), 65);
    EXPECT_EQ(grant(8), 132);
    EXPECT_EQ(grant(12), 0);
    EXPECT_EQ(grant(16), -1);
}

} // anonymous namespace
} // namespace gem5::ruby::garnet
