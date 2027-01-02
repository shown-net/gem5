// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <cstdint>
#include <tuple>

namespace gem5
{

// Translation evidence has no TLB hit status or timing information.
constexpr uint8_t kTranslationLeafKnown = 1;
constexpr uint8_t kTranslationPathKnown = 2;
constexpr uint8_t kTranslationGlobal = 4;

enum class TranslationKind : uint8_t
{
    kPaged = 0, kLocalApic = 1, kIo = 2, kMsr = 3, kPciConfig = 4,
    kInterrupt = 5, kM5 = 6
};

struct TranslationMapping
{
    TranslationKind kind = TranslationKind::kPaged;
    uint64_t request_physical_base = 0, request_virtual_base = 0;
    uint64_t address_space_id = 0, walk_root = 0;
    uint64_t virtual_base = 0, physical_base = 0;
    std::array<uint64_t, 8> pte_addresses{};
    uint16_t pcid = 0;
    uint8_t page_bits = 0, levels = 0, flags = 0;

    auto
    identity() const
    {
        return std::tie(address_space_id, walk_root, virtual_base,
                        physical_base, pte_addresses, pcid, page_bits,
                        levels, flags, kind, request_physical_base,
                        request_virtual_base);
    }

    bool
    operator<(const TranslationMapping &other) const
    {
        return identity() < other.identity();
    }
};

struct TranslationFragment
{
    uint64_t virtual_address = 0, physical_address = 0;
    uint32_t size = 0;
    TranslationMapping mapping;
};

} // namespace gem5
