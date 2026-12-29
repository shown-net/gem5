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
    Generic, Unbound, Functional, PerfCounterRead, TimestampRead,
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
        "generic", "unbound", "functional", "perf_counter_read", "timestamp_read",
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
    uint16_t ports = 0;
    unsigned unit;
    bool shared;
    unsigned interval;
    unsigned executionCycles = 1;
    // Extra cycles on a consuming grant. Folded sources do not stack.
    unsigned foldedInputCycles = 0;
    unsigned foldedIssueCycles = 0;
    unsigned publishAt = 0;
    // Named architectural input-to-output latency edges.
    std::vector<std::string> edgeInputs;
    std::vector<std::string> edgeOutputs;
    std::vector<unsigned> edgeLatencies;
    // A nonempty list groups named ISA computations in this single grant.
    std::vector<std::string> computations;
    std::vector<unsigned> computationPublishAt;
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
    // ISA-declared dependencies of each output in this role. An action
    // can have a sparse graph, so mere coverage of both axes is insufficient.
    uint64_t requiredInputs = 0;
};

// Constructed once for a decoded operation. The configured service grants
// all of the operation's work together while results retain their own timing.
struct BoundInstructionAction
{
    uint16_t ports;
    unsigned unit;
    bool shared;
    unsigned interval;
    unsigned executionCycles;
    unsigned foldedInputCycles;
    unsigned foldedIssueCycles;
    unsigned publishAt;

    struct Computation
    {
        unsigned operation;
        uint64_t inputs;
        uint64_t outputs;
        unsigned publishAt;
        uint32_t effects;
    };
    struct Edge
    {
        uint64_t inputs;
        uint64_t outputs;
        unsigned latency;
    };

    std::vector<Computation> named;
    std::vector<Edge> edges;
    uint64_t launchInputs = 0;

    // Latency when the input arrives at launch. Zero means no dependency.
    unsigned resultLatency(unsigned source, unsigned destination) const;

    BoundInstructionAction(const InstructionActionTiming &timing,
                           unsigned sources, unsigned destinations,
                           const std::vector<FunctionalComputation> &functions,
                           const std::vector<FunctionalOperandRole> &roles);
};

} // namespace gem5
#endif
