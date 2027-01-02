// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace gem5::ftc::fst
{

// Functional companion rows are little endian like the FST hot record.
// A dictionary index denotes decoder inputs, never a dynamic expansion.
static_assert(std::endian::native == std::endian::little);
constexpr uint64_t kDynamicTranslations = 1ull << 9;
constexpr uint64_t kMacroSpans = 1ull << 20;
constexpr uint64_t kFetchRuns = 1ull << 21;
constexpr uint64_t kOperandLayouts = 1ull << 22;

// FST v8. The layout describes declared register slots, not their values.
struct Record
{
    uint64_t pc = 0, address = 0, nextPc = 0;
    uint32_t token = 0, layout = 0;
    uint16_t size = 0, flags = 0;
    int16_t op = 0;
    uint16_t reserved = 0;
};

struct Header
{
    char magic[8] = "FSTRC01";
    uint32_t version = 8, headerSize = 72, recordSize = sizeof(Record);
    uint32_t core = 0;
    uint64_t records = 0, features = 0;
    uint64_t metadataOffset = 0, syscallCount = 0, syscallWidth = 0, abi = 1;
};

// The ABI number and successful member ordinal identify a syscall.
// Optional fields carry no task identity, timestamps or return values.
struct Syscall
{
    uint64_t ordinal, index, thread, number;
    uint64_t optional[12]{};
};

static_assert(sizeof(Header) == 72);
static_assert(sizeof(Record) == 40);
static_assert(sizeof(Syscall) == 128);

inline uint32_t
recordHash(const void *record)
{
    const auto *bytes = static_cast<const uint8_t *>(record);
    uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < sizeof(Record); ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

struct TableHeader
{
    char magic[8];
    uint32_t version = 1, headerSize = 48, core = 0, rowSize = 0;
    uint64_t records = 0, rows = 0, streamHash = 0;
};

struct Encoding
{
    uint64_t context; // entry micro-PC for hardware microcode
    uint8_t size;
    std::array<uint8_t, 15> bytes;

    bool operator==(const Encoding &) const = default;
};

struct Span
{
    enum Flag : uint32_t {
        Starts = 1, Complete = 2, Hardware = 4,
        Microcode = 8, IntermediateControl = 32
    };
    uint64_t end;
    uint32_t code, flags;
};

// Sources then destinations, in decoder slot order. Repeated registers
// retain their distinct slots. Temporary identity is local to one span.
struct OperandPrefix
{
    enum Store : uint8_t { None, Unified, Address, Data };
    uint32_t microPC;
    uint8_t sources, destinations;
    Store store;
    uint8_t zeroIdiom;
};

struct Operand
{
    uint16_t originalIndex, flatIndex;
    uint8_t originalClass, flatClass;
    uint8_t temporary, originalFlat;
};

static_assert(sizeof(TableHeader) == 48 && sizeof(Encoding) == 24);
static_assert(sizeof(Span) == 16);
static_assert(sizeof(OperandPrefix) == 8 && sizeof(Operand) == 8);

} // namespace gem5::ftc::fst
