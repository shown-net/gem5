// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

#include "mem/translation_facts.hh"

namespace gem5::ftc::fst
{

// One run covers consecutive macro spans with the same translation
// evidence. VA and fragment lengths follow from the span PC and code size.
// The decoder root, translation owner and original walk root can differ.
struct FetchPage
{
    uint64_t origin, walkRoot, virtualBase, physicalBase;
    std::array<uint64_t, 8> ptes;
    uint16_t pcid;
    uint8_t bits, levels, flags;
    std::array<uint8_t, 3> reserved{};

    bool operator==(const FetchPage &) const = default;
};

struct FetchRun
{
    enum Status : uint8_t { Unknown, Mapped, Hardware };
    enum Reason : uint8_t { None, MissingBytes, MissingLeaf, Conflict, Geometry };
    uint64_t begin, decodeRoot;
    Status status;
    Reason reason;
    uint8_t pages, split; // nonzero split is the size of the first fragment
    uint32_t reserved = 0;
};
static_assert(sizeof(FetchRun) == 24 && sizeof(FetchPage) == 104);

struct FetchMapping
{
    FetchRun run{};
    std::array<FetchPage, 2> pages{};

    bool
    sameMapping(const FetchMapping &other) const
    {
        const auto &a = run;
        const auto &b = other.run;
        return a.decodeRoot == b.decodeRoot && a.status == b.status &&
            a.reason == b.reason && a.pages == b.pages && a.split == b.split &&
            std::equal(pages.begin(), pages.begin() + a.pages,
                       other.pages.begin());
    }
};

// Only Atomic observes the actual translated chunks. A new decoder
// boundary resets this witness even when execution revisits the same PC.
class InstructionFetch
{
    std::array<TranslationFragment, 3> pieces;
    unsigned count = 0;
    uint64_t pc = 0, root = 0;

    static bool
    valid(const TranslationFragment &piece)
    {
        const auto &m = piece.mapping;
        if (m.kind != TranslationKind::kPaged || (m.flags & ~7) ||
            m.request_physical_base || m.request_virtual_base ||
            (m.page_bits != 12 && m.page_bits != 21 &&
             m.page_bits != 22 && m.page_bits != 30) ||
            m.pcid > 4095 || m.levels > m.pte_addresses.size() ||
            bool(m.flags & kTranslationPathKnown) != bool(m.levels))
            return false;
        const auto mask = (uint64_t{1} << m.page_bits) - 1;
        const auto offset = piece.virtual_address - m.virtual_base;
        if ((m.virtual_base & mask) || (m.physical_base & mask) ||
            offset > mask || !piece.size || piece.size - 1 > mask - offset ||
            piece.physical_address != m.physical_base + offset)
            return false;
        for (unsigned i = 0; i < m.pte_addresses.size(); ++i) {
            if (i < m.levels ? m.pte_addresses[i] & 3 : m.pte_addresses[i])
                return false;
        }
        return true;
    }

  public:
    void
    begin(uint64_t address, uint64_t asid)
    {
        count = 0;
        pc = address;
        root = asid;
    }

    void
    observe(const TranslationFragment &piece)
    {
        // A 15-byte x86 instruction can require three 8-byte fetches.
        if (count >= pieces.size())
            throw std::runtime_error("too many Atomic fetch chunks");
        pieces[count++] = piece;
    }

    FetchMapping
    mapping(uint64_t address, unsigned bytes) const
    {
        FetchMapping result;
        auto &run = result.run;
        if (!bytes) {
            run.status = FetchRun::Hardware;
            return result;
        }
        run.decodeRoot = root;
        auto unknown = [&](FetchRun::Reason why) {
            run.status = FetchRun::Unknown;
            run.reason = why;
            run.pages = run.split = 0;
            return result;
        };
        if (pc != address || !count)
            return unknown(FetchRun::MissingBytes);
        if (bytes > 15 || pc > UINT64_MAX - (bytes - 1))
            return unknown(FetchRun::Geometry);
        unsigned covered = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto &piece = pieces[i];
            const auto &m = piece.mapping;
            if (!(m.flags & kTranslationLeafKnown))
                return unknown(FetchRun::MissingLeaf);
            if (!valid(piece) || covered == bytes)
                return unknown(FetchRun::Geometry);
            const auto next = pc + covered;
            if (piece.virtual_address > next)
                return unknown(FetchRun::MissingBytes);
            const auto offset = next - piece.virtual_address;
            if (offset >= piece.size || (i && offset))
                return unknown(FetchRun::Conflict);
            if (!i || m.identity() != pieces[i - 1].mapping.identity()) {
                if (run.pages == 2)
                    return unknown(FetchRun::Geometry);
                run.split = covered;
                result.pages[run.pages++] = {
                    m.address_space_id, m.walk_root, m.virtual_base,
                    m.physical_base, m.pte_addresses, m.pcid,
                    m.page_bits, m.levels, m.flags};
            }
            covered += std::min<unsigned>(piece.size - offset, bytes - covered);
        }
        if (covered != bytes)
            return unknown(FetchRun::MissingBytes);
        run.status = FetchRun::Mapped;
        return result;
    }
};

} // namespace gem5::ftc::fst
