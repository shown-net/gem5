// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

// Retired, identity-checked boundary. Other observers can finish attaching
// architectural effects to this sequence at CommitPCAdvanced.
struct RoiEndpoint
{
    bool begin;
    InstSeqNum sequence;
    Addr pc;
    Addr root;
    Tick tick;
};

} // namespace gem5::o3
