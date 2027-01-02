// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdint>

namespace gem5::ftc::fst
{

constexpr uint64_t kRequestFacts = 1ull << 23;

// One row per nonempty hot access, in the same order. The ordinal
// supplies its physical address and size. NoAccess and SoftwarePrefetch
// are mutually exclusive. Neither marks a demand access.
struct RequestFacts
{
    enum Attribute : uint32_t {
        Complete = 1 << 0, OrdinaryStore = 1 << 1, NoAccess = 1 << 2,
        Split = 1 << 3, Masked = 1 << 4, Secure = 1 << 5,
        Atomic = 1 << 6, Uncacheable = 1 << 7, StrictlyOrdered = 1 << 8,
        Htm = 1 << 9, Special = 1 << 10, Read = 1 << 11,
        OrdinaryLoad = 1 << 12, PagedFragments = 1 << 13,
        SoftwarePrefetch = 1 << 14
    };
    uint64_t ordinal = 0;
    uint32_t microPC = 0, attributes = 0;
    uint64_t flags = 0, byteEnable = 0;
    uint32_t context = 0, requestor = 0;
};

static_assert(sizeof(RequestFacts) == 40);

} // namespace gem5::ftc::fst
