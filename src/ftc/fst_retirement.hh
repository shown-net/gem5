// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <array>
#include <cstdint>

// Portable functional instruction origin, never an observed PMU/cache result.
// HardwareEntry identifies simulator-generated external interrupt/trap entry
// microcode with no decoded architectural macro instruction. Keep its work in
// the functional stream; internal memory operations are not retired x86 loads.
namespace gem5::ftc::fst {
constexpr std::uint64_t kFunctionalRetirement = 1ull << 7;
struct RetirementHeader {
    std::array<char,8> magic{'F','S','T','R','E','T','V','1'};
    std::uint32_t version=3,header_size=56,core_id=0,flags=1;
    std::uint64_t record_count=0,row_count=0,stream_hash=14695981039346656037ull;
    std::uint32_t row_size=48,reserved=0;
};
// Acceptance is a boundary before the next successful ordinal. It need
// not have a following member. Hardware rows refer to successful members.
struct RetirementRow {
    enum Kind : std::uint32_t { Hardware = 1, Abandoned = 2, Accepted = 4 };
    enum Cause : std::uint16_t {
        PageFault = 1, ExternalInterrupt, Nmi, Smi, Init, Sipi, Trap, OtherFault
    };
    std::uint64_t record_ordinal = 0;
    std::uint32_t hot_record_hash = 0, flags = Hardware;
    std::uint64_t pc = 0, faultAddress = 0, errorCode = UINT64_MAX;
    std::uint32_t microPC = 0;
    std::uint16_t cause = 0, vector = 0;
};
static_assert(sizeof(RetirementHeader)==56);
static_assert(sizeof(RetirementRow)==48);
}
