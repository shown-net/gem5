// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/types.hh"
#include "mem/ruby/protocol/RubyRequestType.hh"

namespace gem5
{

class System;

namespace ruby
{

class RubySystem;

using Access = std::function<void(Addr, RubyRequestType, bool)>;
using Replay = std::function<void(const Access &)>;

enum class WarmupLevel { L1D, L2, LLC };

// Read-only observations. Even valid data can be stale under a private
// owner, so this is separate from the actual first retired load source.
bool snapshotSprHome(RubySystem &ruby,
                     std::unordered_map<Addr, uint8_t> &tags);

struct CacheSupplement
{
    Addr pa;
    WarmupLevel level;
    uint64_t first = 0;
};

struct WarmupResidency
{
    bool filtering = false;
    uint64_t replayed = 0, redundant = 0;
    uint64_t l1i = 0, l1d = 0, l2 = 0, llc = 0, sfDropped = 0;
    uint64_t homeDemands = 0, homeHits = 0, homeReturns = 0;
    uint64_t homeReused = 0, homeExclusiveData = 0, homeDirty = 0;
    uint64_t homeVictimSets = 0, homeCodeSets = 0;
    uint64_t homeOmitted = 0;
    double selectionSeconds = 0, installSeconds = 0;
    uint64_t victims = 0, bypassed = 0;
    uint64_t addedL1d = 0, addedL2 = 0, addedLlc = 0, conflicts = 0;
};

// The producer calls access in order, including page walk reads.
// HANDOFF LLC seeding passes no replay and no ROI.
WarmupResidency primeSprCaches(
    RubySystem &ruby, System &system, int cpu, const Replay &replay,
    const std::unordered_set<Addr> *targets, bool mappingsComplete,
    const std::unordered_set<Addr> &pteLines,
    const std::unordered_set<Addr> &codePages,
    const std::vector<CacheSupplement> &supplements);

} // namespace ruby
} // namespace gem5
