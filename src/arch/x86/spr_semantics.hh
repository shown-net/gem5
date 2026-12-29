// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_SPR_SEMANTICS_HH__
#define __ARCH_X86_SPR_SEMANTICS_HH__

#include <cstdint>

#include "cpu/ordering.hh"

extern "C" {
#include <xed/xed-inst.h>
}

namespace gem5::X86ISA::spr
{

// Facts common to the architectural instruction and all of its members.
// No operand pointers, dynamic values, addresses or scheduling decisions.
enum class Operation : uint8_t
{
    Other, Add, Sub, Compare, Test, And, Increment, Decrement, Address,
    Jump, Nop, SaveMxcsr, ClearDirection, SetDirection, EndMmx, FpSign,
    FpMove, SystemCall, SystemReturn, InterruptReturn, SwapGs,
    DisableInterrupts, EnableInterrupts, PushFlags, PopFlags,
    ControlRegister, Msr, Invalidate, LoadFence, StoreFence, FullFence,
    Copy, Fill, Timestamp, OrderedTimestamp, CpuId, SetAc, ClearAc, Pause
};

enum class OperandKind : uint8_t { Other, Register, Memory, Immediate };

inline OperandKind
operandKind(xed_operand_enum_t name)
{
    if (xed_operand_is_register(name))
        return OperandKind::Register;
    switch (name) {
      case XED_OPERAND_MEM0:
      case XED_OPERAND_MEM1:
      case XED_OPERAND_AGEN: return OperandKind::Memory;
      case XED_OPERAND_IMM0:
      case XED_OPERAND_IMM1:
      case XED_OPERAND_RELBR:
      case XED_OPERAND_ABSBR:
      case XED_OPERAND_PTR: return OperandKind::Immediate;
      default: return OperandKind::Other;
    }
}

struct Semantics
{
    Operation op = Operation::Other;
    OperandKind first = OperandKind::Other;
    OperandKind second = OperandKind::Other;
    OrderingForm ordering = OrderingForm::None;
    uint8_t condition = 255;
    uint8_t stringBytes = 0;

    static bool complexAddress(unsigned bytes, bool indexed, unsigned scale)
    {
        return bytes >= 4 && indexed && scale > 1;
    }

    bool writesDirection() const
    {
        return op == Operation::ClearDirection || op == Operation::SetDirection;
    }

    bool separateMicrocodeEntry() const
    {
        return op == Operation::EndMmx || writesDirection();
    }

    bool memoryImmediate() const
    {
        return first == OperandKind::Memory && second == OperandKind::Immediate;
    }

    // The numerical families and condition masks are shared with FTC.
    // Narrow CMP/TEST produce flags without a partial GPR destination.
    // Do not extend their eligibility to narrow read-modify-write ALU ops.
    unsigned fusionFamily(unsigned bytes) const
    {
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8)
            return 0;
        if (op == Operation::Compare || op == Operation::Test) {
            using K = OperandKind;
            // Memory plus immediate is the measured negative control.
            const bool reg = first == K::Register &&
                (second == K::Register || second == K::Immediate ||
                 second == K::Memory);
            if (!reg && !(first == K::Memory && second == K::Register))
                return 0;
            return op == Operation::Compare ? 1 : 2;
        }
        if (bytes < 4)
            return 0;
        switch (op) {
          case Operation::Add:
          case Operation::Sub: return 1;
          case Operation::And: return 2;
          case Operation::Increment:
          case Operation::Decrement: return 3;
          default: return 0;
        }
    }

    unsigned fusionMask(unsigned bytes) const
    {
        constexpr unsigned masks[] = {0, 0xf0fc, 0xffff, 0xf030};
        return masks[fusionFamily(bytes)];
    }
};

inline Semantics
classify(unsigned iclass, OperandKind first, OperandKind second)
{
    Semantics facts{Operation::Other, first, second};
    switch (iclass) {
      case XED_ICLASS_ADD: facts.op = Operation::Add; break;
      case XED_ICLASS_SUB: facts.op = Operation::Sub; break;
      case XED_ICLASS_CMP: facts.op = Operation::Compare; break;
      case XED_ICLASS_TEST: facts.op = Operation::Test; break;
      case XED_ICLASS_AND: facts.op = Operation::And; break;
      case XED_ICLASS_CLFLUSH:
        facts.ordering = OrderingForm::Flush;
        break;
      case XED_ICLASS_CMPXCHG_LOCK:
        facts.ordering = OrderingForm::LockedCompareExchange;
        break;
      case XED_ICLASS_XADD_LOCK:
        facts.ordering = OrderingForm::LockedAdd;
        break;
      case XED_ICLASS_XCHG:
        if (first == OperandKind::Memory || second == OperandKind::Memory)
            facts.ordering = OrderingForm::Exchange;
        break;
      case XED_ICLASS_INC_LOCK: case XED_ICLASS_DEC_LOCK:
      case XED_ICLASS_ADD_LOCK: case XED_ICLASS_SUB_LOCK:
      case XED_ICLASS_AND_LOCK: case XED_ICLASS_OR_LOCK:
      case XED_ICLASS_XOR_LOCK: case XED_ICLASS_ADC_LOCK:
      case XED_ICLASS_SBB_LOCK: case XED_ICLASS_NEG_LOCK:
      case XED_ICLASS_NOT_LOCK:
        facts.ordering = OrderingForm::LockedArithmetic;
        break;
      case XED_ICLASS_INC: facts.op = Operation::Increment; break;
      case XED_ICLASS_DEC: facts.op = Operation::Decrement; break;
      case XED_ICLASS_LEA: facts.op = Operation::Address; break;
      case XED_ICLASS_JMP: facts.op = Operation::Jump; break;
      case XED_ICLASS_NOP: facts.op = Operation::Nop; break;
      case XED_ICLASS_STMXCSR: facts.op = Operation::SaveMxcsr; break;
      case XED_ICLASS_CLD: facts.op = Operation::ClearDirection; break;
      case XED_ICLASS_STD: facts.op = Operation::SetDirection; break;
      case XED_ICLASS_EMMS: facts.op = Operation::EndMmx; break;
      case XED_ICLASS_FCHS:
      case XED_ICLASS_FABS: facts.op = Operation::FpSign; break;
      case XED_ICLASS_FLD:
      case XED_ICLASS_FLD1:
      case XED_ICLASS_FLDZ:
      case XED_ICLASS_FST:
      case XED_ICLASS_FSTP: facts.op = Operation::FpMove; break;
      case XED_ICLASS_SYSCALL:
      case XED_ICLASS_SYSCALL_AMD: facts.op = Operation::SystemCall; break;
      case XED_ICLASS_SYSRET:
      case XED_ICLASS_SYSRET64:
      case XED_ICLASS_SYSRET_AMD: facts.op = Operation::SystemReturn; break;
      case XED_ICLASS_IRET:
      case XED_ICLASS_IRETD:
      case XED_ICLASS_IRETQ: facts.op = Operation::InterruptReturn; break;
      case XED_ICLASS_SWAPGS: facts.op = Operation::SwapGs; break;
      case XED_ICLASS_CLI: facts.op = Operation::DisableInterrupts; break;
      case XED_ICLASS_STI: facts.op = Operation::EnableInterrupts; break;
      case XED_ICLASS_PUSHFQ: facts.op = Operation::PushFlags; break;
      case XED_ICLASS_POPFQ: facts.op = Operation::PopFlags; break;
      case XED_ICLASS_MOV_CR: facts.op = Operation::ControlRegister; break;
      case XED_ICLASS_RDMSR:
      case XED_ICLASS_WRMSR: facts.op = Operation::Msr; break;
      case XED_ICLASS_INVLPG:
      case XED_ICLASS_INVPCID: facts.op = Operation::Invalidate; break;
      case XED_ICLASS_LFENCE:
        facts.op = Operation::LoadFence;
        facts.ordering = OrderingForm::LoadFence;
        break;
      case XED_ICLASS_SFENCE:
        facts.op = Operation::StoreFence;
        facts.ordering = OrderingForm::StoreFence;
        break;
      case XED_ICLASS_MFENCE:
        facts.op = Operation::FullFence;
        facts.ordering = OrderingForm::FullFence;
        break;
      case XED_ICLASS_REP_MOVSB:
      case XED_ICLASS_REP_MOVSQ: facts.op = Operation::Copy; break;
      case XED_ICLASS_REP_STOSB:
      case XED_ICLASS_REP_STOSQ: facts.op = Operation::Fill; break;
      case XED_ICLASS_RDTSC:
        facts.op = Operation::Timestamp;
        facts.ordering = OrderingForm::TimestampRead;
        break;
      case XED_ICLASS_RDTSCP:
        facts.op = Operation::OrderedTimestamp;
        facts.ordering = OrderingForm::Timestamp;
        break;
      case XED_ICLASS_CPUID: facts.op = Operation::CpuId; break;
      case XED_ICLASS_STAC: facts.op = Operation::SetAc; break;
      case XED_ICLASS_CLAC: facts.op = Operation::ClearAc; break;
      case XED_ICLASS_PAUSE:
        facts.op = Operation::Pause;
        facts.ordering = OrderingForm::Pause;
        break;
      case XED_ICLASS_JO: facts.condition = 0; break;
      case XED_ICLASS_JNO: facts.condition = 1; break;
      case XED_ICLASS_JB: facts.condition = 2; break;
      case XED_ICLASS_JNB: facts.condition = 3; break;
      case XED_ICLASS_JZ: facts.condition = 4; break;
      case XED_ICLASS_JNZ: facts.condition = 5; break;
      case XED_ICLASS_JBE: facts.condition = 6; break;
      case XED_ICLASS_JNBE: facts.condition = 7; break;
      case XED_ICLASS_JS: facts.condition = 8; break;
      case XED_ICLASS_JNS: facts.condition = 9; break;
      case XED_ICLASS_JP: facts.condition = 10; break;
      case XED_ICLASS_JNP: facts.condition = 11; break;
      case XED_ICLASS_JL: facts.condition = 12; break;
      case XED_ICLASS_JNL: facts.condition = 13; break;
      case XED_ICLASS_JLE: facts.condition = 14; break;
      case XED_ICLASS_JNLE: facts.condition = 15; break;
      default: break;
    }
    if (facts.op == Operation::Copy || facts.op == Operation::Fill)
        facts.stringBytes = iclass == XED_ICLASS_REP_MOVSQ ||
                            iclass == XED_ICLASS_REP_STOSQ ? 8 : 1;
    return facts;
}

} // namespace gem5::X86ISA::spr

#endif // __ARCH_X86_SPR_SEMANTICS_HH__
