// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_OP_CLASS_HH__
#define __CPU_O3_PROBE_FST_OP_CLASS_HH__

#include <array>
#include <cstdint>

#include "enums/OpClass.hh"

namespace gem5::o3
{

// FST v7 SPR wire numbers index this fixed list. gem5 v26 inserted two
// Arm crypto classes before the memory classes in its internal OpClass enum.
inline constexpr auto fstOpClassNumbers = [] {
    using Op = enums::OpClass;
    constexpr Op wire_order[] = {
        Op::No_OpClass, Op::IntAlu, Op::IntMult, Op::IntDiv, Op::FloatAdd,
        Op::FloatCmp, Op::FloatCvt, Op::FloatMult, Op::FloatMultAcc,
        Op::FloatDiv, Op::FloatMisc, Op::FloatSqrt, Op::SimdAdd,
        Op::SimdAddAcc, Op::SimdAlu, Op::SimdCmp, Op::SimdCvt, Op::SimdMisc,
        Op::SimdPack, Op::SimdExtract, Op::SimdInsert, Op::SimdMult,
        Op::SimdMultAcc, Op::SimdMatMultAcc, Op::SimdShift, Op::SimdShiftAcc,
        Op::SimdDiv, Op::SimdSqrt, Op::SimdFloatAdd, Op::SimdFloatAlu,
        Op::SimdFloatCmp, Op::SimdFloatCvt, Op::SimdFloatDiv,
        Op::SimdFloatMisc, Op::SimdFloatMult, Op::SimdFloatMultAcc,
        Op::SimdFloatMatMultAcc, Op::SimdFloatSqrt, Op::SimdReduceAdd,
        Op::SimdReduceAlu, Op::SimdReduceCmp, Op::SimdFloatReduceAdd,
        Op::SimdFloatReduceCmp, Op::SimdAes, Op::SimdAesMix,
        Op::SimdSha1Hash, Op::SimdSha1Hash2, Op::SimdSha256Hash,
        Op::SimdSha256Hash2, Op::SimdShaSigma2, Op::SimdShaSigma3,
        Op::SimdSha3, Op::SimdSm4e, Op::SimdCrc, Op::SimdPredAlu,
        Op::SimdDotProd, Op::Matrix, Op::MatrixMov, Op::MatrixOP,
        Op::MemRead, Op::MemWrite, Op::X86StoreAddress, Op::X86StoreData,
        Op::FloatMemRead, Op::FloatMemWrite, Op::InstPrefetch,
        Op::SimdUnitStrideLoad, Op::SimdUnitStrideStore,
        Op::SimdUnitStrideMaskLoad, Op::SimdUnitStrideMaskStore,
        Op::SimdStridedLoad, Op::SimdStridedStore, Op::SimdIndexedLoad,
        Op::SimdIndexedStore, Op::SimdWholeRegisterLoad,
        Op::SimdWholeRegisterStore, Op::SimdUnitStrideFaultOnlyFirstLoad,
        Op::SimdUnitStrideSegmentedLoad, Op::SimdUnitStrideSegmentedStore,
        Op::SimdUnitStrideSegmentedFaultOnlyFirstLoad,
        Op::SimdStrideSegmentedLoad, Op::SimdStrideSegmentedStore,
        Op::SimdExt, Op::SimdFloatExt, Op::SimdConfig, Op::SimdBf16Add,
        Op::SimdBf16Cmp, Op::SimdBf16Cvt, Op::SimdBf16DotProd,
        Op::SimdBf16MatMultAcc, Op::SimdBf16Mult, Op::SimdBf16MultAcc,
        Op::Bf16Cvt, Op::System, Op::X86FloatSqrt32, Op::X86FloatSqrt64,
    };
    std::array<int16_t, Op::Num_OpClass> numbers{};
    for (auto &number : numbers)
        number = -1;
    int16_t wire = 0;
    for (const auto op : wire_order) {
        if (op != Op::Num_OpClass)
            numbers[op] = wire;
        ++wire;
    }
    return numbers;
}();

static_assert(fstOpClassNumbers[enums::MemRead] == 59 &&
              fstOpClassNumbers[enums::MemWrite] == 60 &&
              fstOpClassNumbers[enums::X86StoreAddress] == 61 &&
              fstOpClassNumbers[enums::X86StoreData] == 62 &&
              fstOpClassNumbers[enums::System] == 93 &&
              fstOpClassNumbers[enums::X86FloatSqrt32] == 94 &&
              fstOpClassNumbers[enums::X86FloatSqrt64] == 95);

} // namespace gem5::o3

#endif // __CPU_O3_PROBE_FST_OP_CLASS_HH__
