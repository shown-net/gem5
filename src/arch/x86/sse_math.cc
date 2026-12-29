// SPDX-License-Identifier: BSD-3-Clause
#include "arch/x86/sse_math.hh"

#include <cmath>
#include <cstring>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

extern "C" {
#include "softfloat.h"
}
#include "arch/x86/faults.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/exec_context.hh"

namespace gem5::X86ISA
{
namespace
{
struct SoftfloatState
{
    const uint_fast8_t rounding = softfloat_roundingMode;
    const uint_fast8_t flags = softfloat_exceptionFlags;
    const uint_fast8_t tininess = softfloat_detectTininess;
    explicit SoftfloatState(unsigned mode)
    {
        static constexpr uint_fast8_t modes[] = {
            softfloat_round_near_even, softfloat_round_min,
            softfloat_round_max, softfloat_round_minMag};
        softfloat_roundingMode = modes[mode];
        softfloat_exceptionFlags = 0;
        softfloat_detectTininess = softfloat_tininess_afterRounding;
    }
    ~SoftfloatState()
    {
        softfloat_roundingMode = rounding;
        softfloat_exceptionFlags = flags;
        softfloat_detectTininess = tininess;
    }
};
uint8_t exceptionBits(uint_fast8_t flags)
{
    return ((flags & softfloat_flag_invalid) ? 1 : 0) |
        ((flags & softfloat_flag_infinite) ? 4 : 0) |
        ((flags & softfloat_flag_overflow) ? 8 : 0) |
        ((flags & softfloat_flag_underflow) ? 16 : 0) |
        ((flags & softfloat_flag_inexact) ? 32 : 0);
}
}

SSEMath::SSEMath(ExecContext *xc)
    : control(xc->readMiscReg(misc_reg::Mxcsr)) {}

uint64_t
SSEMath::toSigned(uint64_t bits, unsigned from, unsigned to, bool truncate)
{
    const uint64_t exponent = from == 4 ? 0x7f800000u : 0x7ff0000000000000ull;
    if ((control & (1u << 6)) && !(bits & exponent))
        return 0;
    SoftfloatState state(truncate ? 3 : (control >> 13) & 3);
    const auto rounding = softfloat_roundingMode;
    uint64_t result;
    if (from == 4) {
        float32_t input{uint32_t(bits)};
        result = to == 4 ? f32_to_i32(input, rounding, true) :
                           f32_to_i64(input, rounding, true);
    } else {
        float64_t input{bits};
        result = to == 4 ? f64_to_i32(input, rounding, true) :
                           f64_to_i64(input, rounding, true);
    }
    status |= exceptionBits(softfloat_exceptionFlags);
    if (softfloat_exceptionFlags & softfloat_flag_invalid)
        return uint64_t(1) << (to * 8 - 1); // x86 integer indefinite
    return result;
}

uint64_t
SSEMath::fromSigned(uint64_t bits, unsigned from, unsigned to)
{
    SoftfloatState state((control >> 13) & 3);
    const int64_t input = from == 4 ? int32_t(bits) : int64_t(bits);
    uint64_t result = to == 4 ? i64_to_f32(input).v : i64_to_f64(input).v;
    status |= exceptionBits(softfloat_exceptionFlags);
    return result;
}

uint64_t
SSEMath::roundIntegral(uint64_t value, unsigned bytes, unsigned imm)
{
    const uint64_t sign = uint64_t(1) << (bytes * 8 - 1);
    const uint64_t fraction = bytes == 4 ? mask(23) : mask(52);
    const uint64_t exponent = (sign - 1) ^ fraction;
    if ((value & exponent) == exponent && (value & fraction)) {
        const uint64_t quiet = (fraction + 1) >> 1;
        if (!(value & quiet)) status |= 1;
        return value | quiet;
    }
    if (!(value & exponent) && (control & (1 << 6)))
        return value & sign;
    SoftfloatState state((imm & 4) ? (control >> 13) & 3 : imm & 3);
    const bool exact = !(imm & 8);
    const uint64_t result = bytes == 4 ?
        f32_roundToInt(float32_t{uint32_t(value)}, softfloat_roundingMode, exact).v :
        f64_roundToInt(float64_t{value}, softfloat_roundingMode, exact).v;
    status |= exceptionBits(softfloat_exceptionFlags);
    return result;
}

uint32_t
SSEMath::reciprocalSqrtEstimate(uint32_t value)
{
    // The estimate has an implementation-dependent mantissa. RSQRT ignores
    // MXCSR rounding, treats denormals as signed zero and raises no flags.
    const auto magnitude = value & 0x7fffffffU;
    if (magnitude < 0x00800000) return (value & 0x80000000U) | 0x7f800000;
    if (magnitude > 0x7f800000) return value | 0x00400000;
    if (value >> 31) return 0xffc00000;
    if (magnitude == 0x7f800000) return 0;
    float input;
    std::memcpy(&input, &value, sizeof(input));
#if defined(__SSE__)
    float result = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(input)));
#else
    float result = 1.0f / std::sqrt(input);
#endif
    std::memcpy(&value, &result, sizeof(value));
    return value;
}

uint64_t
SSEMath::widenSingle(uint32_t value)
{
    if (!(value & 0x7f800000u) && (value & 0x007fffffu)) {
        if (control & (1u << 6))
            value &= 0x80000000u;
        else
            status |= 2;
    }
    SoftfloatState state((control >> 13) & 3);
    const uint64_t result = f32_to_f64(float32_t{value}).v;
    status |= exceptionBits(softfloat_exceptionFlags);
    return result;
}

uint32_t
SSEMath::narrowDouble(uint64_t value)
{
    const uint32_t sign = (value >> 32) & 0x80000000U;
    const uint64_t fraction = value & mask(52);
    const unsigned exponent = bits(value, 62, 52);
    if (exponent == 0x7ff && fraction) {
        if (!bits(fraction, 51))
            status |= 1;
        return sign | 0x7fc00000U | (fraction >> 29);
    }
    if (exponent == 0 && fraction) {
        if (control & (1u << 6))
            return sign;
        status |= 2;
    }
    SoftfloatState state((control >> 13) & 3);
    uint32_t result = f64_to_f32(float64_t{value}).v;
    status |= exceptionBits(softfloat_exceptionFlags);
    if ((status & 8) && !(control & (1u << 10)))
        status &= ~32;
    if (!(result & 0x7f800000U) && (result & 0x007fffffU)) {
        if (!(control & (1u << 11)))
            status |= 16;
        else if (control & (1u << 15)) {
            result = sign;
            status |= 0x30;
        }
    }
    return result;
}

uint64_t
SSEMath::element(uint64_t left, uint64_t right, unsigned bytes,
                 SSEOperation operation)
{
    assert(bytes == 4 || bytes == 8);
    const uint64_t sign = bytes == 4 ? 0x80000000ULL : 0x8000000000000000ULL;
    const uint64_t exponent = bytes == 4 ? 0x7f800000ULL : 0x7ff0000000000000ULL;
    const uint64_t fraction = bytes == 4 ? 0x007fffffULL : 0x000fffffffffffffULL;
    const uint64_t quiet = bytes == 4 ? 0x00400000ULL : 0x0008000000000000ULL;
    if (bytes == 4) { left &= 0xffffffff; right &= 0xffffffff; }
    const auto nan = [&](uint64_t value) {
        return (value & exponent) == exponent && (value & fraction);
    };
    const bool unary = operation == SSEOperation::Sqrt;
    const bool left_nan = nan(left), right_nan = !unary && nan(right);
    if (left_nan || right_nan) {
        if ((left_nan && !(left & quiet)) || (right_nan && !(right & quiet)))
            status |= 1;
        // Intel SDM Table4-8: SSE/AVX prefer the first source NaN, including
        // two NaNs; quiet a signaling payload without replacing its bits.
        return (left_nan ? left : right) | quiet;
    }
    uint8_t lane_status = 0;
    auto operand = [&](uint64_t value) {
        if (!(value & exponent) && (value & fraction)) {
            if (control & (1u << 6)) return value & sign;
            lane_status |= 2;
        }
        return value;
    };
    left = operand(left);
    if (!unary) right = operand(right);
    SoftfloatState state((control >> 13) & 3);
    uint64_t result = 0;
    if (bytes == 4) {
        float32_t a{uint32_t(left)}, b{uint32_t(right)}, out{};
        switch (operation) {
          case SSEOperation::Add: out = f32_add(a,b); break;
          case SSEOperation::Subtract: out = f32_sub(a,b); break;
          case SSEOperation::Multiply: out = f32_mul(a,b); break;
          case SSEOperation::Divide: out = f32_div(a,b); break;
          case SSEOperation::Sqrt: out = f32_sqrt(a); break;
        }
        result = out.v;
    } else {
        float64_t a{left}, b{right}, out{};
        switch (operation) {
          case SSEOperation::Add: out = f64_add(a,b); break;
          case SSEOperation::Subtract: out = f64_sub(a,b); break;
          case SSEOperation::Multiply: out = f64_mul(a,b); break;
          case SSEOperation::Divide: out = f64_div(a,b); break;
          case SSEOperation::Sqrt: out = f64_sqrt(a); break;
        }
        result = out.v;
    }
    const uint8_t arithmetic = exceptionBits(softfloat_exceptionFlags);
    // NaNs, invalid arithmetic and divide by zero have priority over a
    // denormal operand within the same element (SDM Vol.1, section 4.9.2).
    if (arithmetic & 5) lane_status = 0;
    lane_status |= arithmetic;
    if ((softfloat_exceptionFlags & softfloat_flag_invalid) && nan(result))
        result = sign | exponent | quiet; // x86 FP indefinite
    // IEEE SoftFloat reports tiny AND inexact. SSE with UM=0 also reports
    // an exact nonzero tiny result. A tiny value rounded to zero is covered
    // by the inexact condition; exact cancellation to zero is excluded.
    if (!(control & (1u << 11)) && !(result & exponent) &&
        ((result & fraction) || (arithmetic & 32)))
        lane_status |= 16;
    // SPR reports OE alone for an unmasked overflow, while an inexact
    // unmasked underflow retains UE|PE. Suppress only this lane's overflow
    // precision; flags from the other packed lanes still participate in OR.
    if ((lane_status & 8) && !(control & (1u << 10)))
        lane_status &= ~32;
    if (!(result & exponent) && (result & fraction) &&
        (control & (1u << 15)) && (control & (1u << 11))) {
        result &= sign;
        lane_status |= 0x30;
    }
    status |= lane_status;
    return result;
}

uint64_t
SSEMath::packedBinary(uint64_t left, uint64_t right, unsigned bytes,
                      SSEOperation operation)
{
    if (bytes == 8) return binary(left,right,bytes,operation);
    const uint64_t low = binary(uint32_t(left),uint32_t(right),4,operation);
    const uint64_t high = binary(left >> 32,right >> 32,4,operation);
    return low | (high << 32);
}

uint64_t
SSEMath::packedSqrt(uint64_t value, unsigned bytes)
{
    if (bytes == 8) return sqrt(value,8);
    const uint64_t low = sqrt(uint32_t(value),4);
    const uint64_t high = sqrt(value >> 32,4);
    return low | (high << 32);
}

Fault
SSEMath::finish(ExecContext *xc) const
{
    const uint8_t masks = (control >> 7) & 0x3f;
    // Packed operations test all elements for pre-computation exceptions
    // before any post-computation flags become architectural (11.5.3).
    const uint8_t reported = (status & 7 & ~masks) ? status & 7 : status;
    if (reported & ~masks) {
        CR4 cr4 = xc->readMiscReg(misc_reg::Cr4);
        return std::make_shared<SSEArithmeticFault>(reported, !cr4.osxmmexcpt);
    }
    xc->orMiscReg(misc_reg::Mxcsr, reported);
    return NoFault;
}

StaticInst::DivideAssist
X86StaticInst::maskedSSEDivideAssist64(ExecContext *xc) const
{
    const unsigned kind = sseArithmeticKind();
    // The native controls exercised only legacy scalar DIVSD, not DIVPD.
    if (opClass() != FloatDivOp || kind != 1 ||
        machInst.iclass != XED_ICLASS_DIVSD || numSrcRegs() != 3)
        return DivideAssist::None;
    const uint32_t control = xc->readMiscReg(misc_reg::Mxcsr);
    if ((control & 0x1f80) != 0x1f80)
        return DivideAssist::None;
    const auto finite_nonzero = [](uint64_t value) {
        return ((value >> 52) & 0x7ff) != 0x7ff &&
            (value & 0x7fffffffffffffffULL);
    };
    const auto denormal = [](uint64_t value) {
        return !(value & 0x7ff0000000000000ULL) &&
            (value & 0x000fffffffffffffULL);
    };
    const uint64_t numerator = xc->getRegOperand(this, 0);
    const uint64_t divisor = xc->getRegOperand(this, 2);
    // Only measured finite, nonzero input classes are admitted. Special
    // values and unmasked exceptions retain the functional fault path.
    if (!finite_nonzero(numerator) || !finite_nonzero(divisor))
        return DivideAssist::None;
    if (denormal(numerator) || denormal(divisor))
        return (control & (1u << 6)) ? DivideAssist::None :
                                       DivideAssist::Denormal;
    const unsigned numerator_exp = (numerator >> 52) & 0x7ff;
    const unsigned divisor_exp = (divisor >> 52) & 0x7ff;
    if (!(control & (1u << 15)) && numerator_exp && divisor_exp) {
        constexpr uint64_t fraction = 0x000fffffffffffffULL;
        // Normal significands have the same implicit leading bit. Their
        // ratio is below one exactly when the numerator fraction is less.
        const int result_exp = int(numerator_exp) - int(divisor_exp) +
            1023 - int((numerator & fraction) < (divisor & fraction));
        // The measured assist range uses the unrounded quotient exponent,
        // including values that round to zero. Below it, upward rounding
        // can still produce the smallest subnormal without an assist.
        if (result_exp >= -64 && result_exp <= 0)
            return DivideAssist::Underflow;
    }
    // This is a transient timing query. Do not publish sticky bits or faults.
    return DivideAssist::None;
}
}
