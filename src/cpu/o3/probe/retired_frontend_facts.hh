#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <stdexcept>


namespace fastsim::fst {
inline constexpr std::uint64_t kRetiredFrontendFacts = 1ull << 11;
enum RetiredFrontendFlag : std::uint32_t {
    kFrontendSharedAllocation = 1u << 0,
    kFrontendMicrocode = 1u << 1,
    kFrontendPseudo = 1u << 2,
    kFrontendComplete = 1u << 3,
    kFrontendUnconditionalBranch = 1u << 4,
    kFrontendCodeIdentity = 1u << 5,
    kFrontendInstructionBytes = 1u << 6,
    kFrontendSemanticIdentity = 1u << 7,
    // The actual architectural leader is present in this observed span.
    // Descriptor creation alone never establishes this fact.
    kFrontendStartsMacro = 1u << 8,
    // Decoded control placement permits a reusable expansion. This is not
    // a native DSB hit, insertion, capacity, or source-choice observation.
    kFrontendDsbEligible = 1u << 9,
};
inline constexpr std::uint32_t kFrontendRequiredKnown = 1023;
inline constexpr std::uint32_t kFrontendValueFlags = 31u | kFrontendStartsMacro | kFrontendDsbEligible;
// Fixed little-endian row. One row describes an observed consecutive retired
// macro span; Complete=false explicitly describes an abandoned/truncated prefix.
// Code identity is decoder context plus exact code bytes. Semantic identity is
// the ordered static semantics of the observed functional UOPs. Neither is a
// native frontend source, hit result, or timestamp.
struct RetiredFrontendMacro {
    std::uint64_t begin_record=0, end_record=0, pc=0, address_space_id=0;
    std::uint64_t code_identity=0, semantic_identity=0;
    std::uint32_t flags=0, known_flags=0;
    std::uint8_t instruction_size=0;
    std::array<std::uint8_t,15> bytes{};
    std::uint32_t observed_uops=0, reserved=0;
};
static_assert(sizeof(RetiredFrontendMacro)==80);
inline std::uint64_t frontend_hash(std::uint64_t h, const void* p, std::size_t n) {
    const auto* b=static_cast<const unsigned char*>(p);
    for(std::size_t i=0;i<n;++i) h=(h^b[i])*1099511628211ull;
    return h;
}
inline constexpr std::uint64_t kFrontendHashSeed=14695981039346656037ull;
} // namespace fastsim::fst
