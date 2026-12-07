// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_INSTRUCTION_ACTION_HH__
#define __CPU_INSTRUCTION_ACTION_HH__

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gem5
{

// Emitted by x86 functional definitions. The generic O3 OpClass describes
// statistics and instruction kinds independently of these service bindings.
enum class ExecutionService : uint8_t
{
    Generic, Unbound, Functional,
    IntegerAlu, IntegerMultiply, IntegerDivideStep, Branch,
    IntegerShift, IntegerSlow, IntegerSelect, IntegerBitOperation,
    IntegerBitMask, ComplexAddress, IntegerDividePrepare,
    Load, Store, StoreAddress, StoreData,
    FpAdd, FpMultiply, FpMultiplyAccumulate, FpDivide64, FpDivide32,
    FpSqrt64, FpSqrt32, FpLong, FpCompare, FpConvert, FpMove,
    VectorAlu, VectorAdd, VectorCompare, VectorShift, VectorMisc,
    VectorMultiply, VectorMultiplyAccumulate, VectorPack, VectorInsert,
    VectorExtract, VectorLong,
    Count
};

inline constexpr std::array<std::string_view, unsigned(ExecutionService::Count)>
    executionServiceNames = {
        "generic", "unbound", "functional",
        "integer_alu", "integer_multiply", "integer_divide_step", "branch",
        "integer_shift", "integer_slow", "integer_select", "integer_bit_operation",
        "integer_bit_mask", "complex_address", "integer_divide_prepare",
        "load", "store", "store_address", "store_data",
        "fp_add", "fp_multiply", "fp_multiply_accumulate", "fp_divide64",
        "fp_divide32", "fp_sqrt64", "fp_sqrt32", "fp_long", "fp_compare",
        "fp_convert", "fp_move", "vector_alu", "vector_add", "vector_compare",
        "vector_shift", "vector_misc", "vector_multiply",
        "vector_multiply_accumulate", "vector_pack", "vector_insert",
        "vector_extract", "vector_long"
    };

constexpr bool
usesFpDivider(ExecutionService service)
{
    return service == ExecutionService::FpDivide64 ||
        service == ExecutionService::FpDivide32 ||
        service == ExecutionService::FpSqrt64 ||
        service == ExecutionService::FpSqrt32;
}

struct InstructionActionTiming
{
    struct Grant
    {
        uint16_t ports;
        unsigned unit;
        bool shared;
        unsigned interval;
        unsigned uop = 0;
    };
    uint16_t ports = 0;
    unsigned unit;
    bool shared;
    unsigned interval;
    unsigned executionCycles = 1;
    std::vector<unsigned> readAt;
    std::vector<unsigned> publishAt;
    // Named architectural input-to-output latency edges.
    std::vector<std::string> edgeInputs;
    std::vector<std::string> edgeOutputs;
    std::vector<unsigned> edgeLatencies;
    // A nonempty list groups named ISA computations in this single grant.
    std::vector<std::string> computations;
    std::vector<unsigned> computationReadAt;
    std::vector<unsigned> computationPublishAt;
    // Empty means that all named computations use the top-level grant.
    std::vector<Grant> grants;
    std::vector<unsigned> computationGrant;

    unsigned read(unsigned i) const
    { return i < readAt.size() ? readAt[i] : 0; }
    unsigned publish(unsigned i) const
    { return publishAt.size() == 1 ? publishAt.front() : publishAt.at(i); }
};

struct FunctionalComputation
{
    // Architectural effects that are not carried by the renamed operand
    // masks. These are declarations, not permission to speculate the effect.
    enum Effect : uint32_t {
        None = 0,
        MemoryRead = 1u << 0,
        AddressContext = 1u << 1,
        ReadMxcsr = 1u << 2,
        ReadCr4 = 1u << 3,
        CommitMxcsrOr = 1u << 4,
        MayFault = 1u << 5,
    };
    std::string_view name;
    uint64_t inputs;
    uint64_t outputs;
    uint32_t effects = None;
};

struct FunctionalOperandRole
{
    std::string_view name;
    uint64_t inputs;
    uint64_t outputs;
};

// Constructed once for a decoded functional operation. The configured
// service is shared by its stages; the stage lists are specialized to the
// actual operand counts of this static instruction.
struct BoundInstructionAction
{
    uint16_t ports;
    unsigned unit;
    bool shared;
    unsigned interval;
    unsigned executionCycles;
    std::vector<unsigned> readAt;
    std::vector<unsigned> publishAt;
    std::vector<InstructionActionTiming::Grant> grants;

    unsigned read(unsigned i) const
    { return i < readAt.size() ? readAt[i] : 0; }
    unsigned publish(unsigned i) const
    { return publishAt.size() == 1 ? publishAt.front() : publishAt.at(i); }

    struct Computation
    {
        unsigned operation;
        unsigned grant;
        uint64_t inputs;
        uint64_t outputs;
        unsigned readAt;
        unsigned publishAt;
        uint32_t effects;
    };
    struct Stage
    {
        unsigned cycle;
        uint64_t inputs = 0;
        std::vector<unsigned> outputs;
    };
    struct Edge
    {
        uint64_t inputs;
        uint64_t outputs;
        unsigned latency;
    };

    std::vector<Stage> stages;
    std::vector<Computation> named;
    std::vector<Edge> edges;
    uint64_t launchInputs = 0;
    unsigned firstPublish;
    unsigned lastRead;

    BoundInstructionAction(const InstructionActionTiming &timing,
                           unsigned sources, unsigned destinations,
                           const std::vector<FunctionalComputation> &functions,
                           const std::vector<FunctionalOperandRole> &roles);
};

} // namespace gem5
#endif
