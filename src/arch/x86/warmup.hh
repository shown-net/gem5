// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <bit>
#include <cstdint>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::X86ISA::warmup
{

// Little endian: Header, history words, Targets, PageSignatures.
// Identity is the existing 32-character checkpoint generation.
struct Header
{
    char identity[32];
    uint64_t cr3, begin, start, end, words, targets, signatures;
};

enum class Kind : uint8_t
{
    Fetch, Read, Write, Flush, ConditionalFallthrough, ConditionalTaken,
    Jump, IndirectJump, Call, IndirectCall, Return, BranchPC
};

constexpr Addr AddressMask = (Addr(1) << 47) - 1;
constexpr Addr PageMask4K = 4095;
constexpr Addr LineMask64 = 63;
constexpr unsigned LengthShift = 51;
constexpr uint64_t DataProbe = 1ULL << LengthShift;
constexpr uint64_t ReadProbe = DataProbe << 1;
constexpr uint64_t ProbeMask = DataProbe | ReadProbe;

inline Kind kind(uint64_t word) { return Kind((word >> 47) & 15); }
inline Addr address(uint64_t word) { return word & AddressMask; }
inline unsigned width(uint64_t word) { return (word >> LengthShift) + 1; }
inline bool isMemory(Kind k) { return k >= Kind::Read && k <= Kind::Flush; }
inline uint64_t
key(Addr va, Kind k)
{
    fatal_if(va > AddressMask, "Invalid user warmup VA %#x", va);
    return va | (uint64_t(k) << 47);
}

inline uint64_t
encode(Addr va, Kind k, unsigned bytes)
{
    fatal_if(!bytes || bytes > 8192 || va > AddressMask - (bytes - 1),
             "Invalid warmup range %#x + %u", va, bytes);
    return key(va, k) | (uint64_t(bytes - 1) << LengthShift);
}

struct Target
{
    uint64_t key, first;
};

struct PageSignature
{
    uint64_t page, signature;
};

enum class Tier : uint64_t { L1D, L2, LLC, ReadDtlb, Stlb };

struct Observation
{
    uint64_t index;
    Tier tier;
};

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(Header) == 88 && sizeof(Target) == 16 &&
              sizeof(PageSignature) == 16 && sizeof(Observation) == 16);

} // namespace gem5::X86ISA::warmup
