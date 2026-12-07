/*
 * Copyright (c) 2011 Google
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "arch/x86/decoder.hh"

#include <algorithm>
#include <cstring>

extern "C" {
#include <xed/xed-interface.h>
#include <xed/xed-gen-table-defs.h>
}

#include "arch/x86/isa.hh"
#include "arch/x86/instruction_action.hh"
#include "arch/x86/insts/decode_fault.hh"
#include "arch/x86/regs/int.hh"
#include "base/bitfield.hh"
#include "base/logging.hh"
#include "debug/Decode.hh"

namespace gem5::X86ISA
{

namespace
{

// Match operands()'s explicit address classification. An iform with more
// than one table entry retains the union of all address alternatives.
struct FormInfo
{
    uint8_t addressKinds = 0;
    unsigned iclass = 0;
    unsigned signatures = 0;
};

unsigned
orderedSignature(const xed_inst_t *inst)
{
    const auto iclass = xed_inst_iclass(inst);
    const bool x87_binary = iclass == XED_ICLASS_FADD || iclass == XED_ICLASS_FMUL ||
        iclass == XED_ICLASS_FSUB || iclass == XED_ICLASS_FDIV;
    const bool x87_pop = iclass == XED_ICLASS_FADDP || iclass == XED_ICLASS_FMULP ||
        iclass == XED_ICLASS_FSUBP || iclass == XED_ICLASS_FSUBRP ||
        iclass == XED_ICLASS_FDIVP;
    if (x87_binary || x87_pop) {
        bool first_visible = true;
        bool first_explicit_x87 = false;
        bool x87_register = false;
        for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
            const auto *op = xed_inst_operand(inst, i);
            const auto visibility = xed_operand_operand_visibility(op);
            if (visibility != XED_OPVIS_EXPLICIT && visibility != XED_OPVIS_IMPLICIT)
                continue;
            const auto name = xed_operand_name(op);
            if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1) {
                const auto width = xed_operand_width(op);
                return width == XED_OPERAND_WIDTH_MEM32REAL ? 27 :
                       width == XED_OPERAND_WIDTH_M64REAL ? 28 : 0;
            }
            if (xed_operand_nonterminal_name(op) == XED_NONTERMINAL_X87) {
                x87_register = true;
                first_explicit_x87 = first_visible;
            }
            first_visible = false;
        }
        return x87_register ? (x87_pop ? 29 : first_explicit_x87 ? 26 : 25) : 0;
    }
    enum Kind { Other, Gpr, Mmx, Xmm, Mem, Imm };
    std::array<Kind, 3> operands{};
    unsigned count = 0;
    bool implicit_immediate = false;
    for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
        const auto *op = xed_inst_operand(inst, i);
        const auto visibility = xed_operand_operand_visibility(op);
        if (visibility != XED_OPVIS_EXPLICIT && visibility != XED_OPVIS_IMPLICIT)
            continue;
        if (count == operands.size()) return 0;
        const auto name = xed_operand_name(op);
        Kind kind = Other;
        if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
            name == XED_OPERAND_AGEN) {
            kind = Mem;
        } else if (name == XED_OPERAND_IMM0 || name == XED_OPERAND_IMM1 ||
                   name == XED_OPERAND_RELBR) {
            kind = Imm;
            implicit_immediate |= visibility == XED_OPVIS_IMPLICIT;
        } else if (xed_operand_is_register(name)) {
            const auto nt = xed_operand_nonterminal_name(op);
            const auto reg = xed_operand_reg(op);
            if (nt == XED_NONTERMINAL_MMX_R || nt == XED_NONTERMINAL_MMX_B ||
                (reg >= XED_REG_MMX0 && reg <= XED_REG_MMX7))
                kind = Mmx;
            else if (nt == XED_NONTERMINAL_XMM_R || nt == XED_NONTERMINAL_XMM_B ||
                     (reg >= XED_REG_XMM0 && reg <= XED_REG_XMM15))
                kind = Xmm;
            else
                kind = Gpr;
        }
        operands[count++] = kind;
    }
    if (count == 1) return operands[0] == Gpr ? 1 : operands[0] == Mem ? 2 :
                           operands[0] == Imm ? 14 : 0;
    if (count == 3) {
        if (operands[2] != Imm) return 0;
        const auto a = operands[0], b = operands[1];
        if (a == Mmx) return b == Mmx ? 15 : b == Mem ? 16 : 0;
        if (a == Xmm) return b == Xmm ? 17 : b == Mem ? 18 : 0;
        return 0;
    }
    if (count != 2) return 0;
    const auto a = operands[0], b = operands[1];
    if (a == Gpr) return b == Gpr ? 3 : b == Mem ? 4 :
                         b == Imm ? (implicit_immediate ? 19 : 6) :
                         b == Mmx ? 30 : b == Xmm ? 31 : 0;
    if (a == Mem) return b == Gpr ? 5 : b == Imm ? (implicit_immediate ? 20 : 7) :
                         b == Mmx ? 12 : b == Xmm ? 13 : 0;
    if (a == Mmx) return b == Mmx ? 8 : b == Mem ? 9 : b == Imm ? 23 : 0;
    if (a == Xmm) return b == Xmm ? 10 : b == Mem ? 11 : b == Imm ? 24 : 0;
    return 0;
}

const std::vector<FormInfo> &
xedFormInfo()
{
    static const auto result = [] {
        std::vector<FormInfo> forms(XED_IFORM_LAST);
        const xed_inst_t *table = xed_inst_table_base();
        for (unsigned i = 0; i < XED_MAX_INST_TABLE_NODES; ++i) {
            const auto *inst = table + i;
            const unsigned form = xed_inst_iform_enum(inst);
            if (!form || form >= forms.size()) continue;
            bool memory = false;
            for (unsigned j = 0; j < xed_inst_noperands(inst); ++j) {
                const auto *operand = xed_inst_operand(inst, j);
                if (xed_operand_operand_visibility(operand) != XED_OPVIS_EXPLICIT)
                    continue;
                const auto name = xed_operand_name(operand);
                memory |= name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
                          name == XED_OPERAND_AGEN;
            }
            forms[form].addressKinds |= memory ? 2 : 1;
            forms[form].iclass = xed_inst_iclass(inst);
            const auto signature =
                form == XED_IFORM_MOV_AL_MEMb || form == XED_IFORM_MOV_OrAX_MEMv ? 21 :
                form == XED_IFORM_MOV_MEMb_AL || form == XED_IFORM_MOV_MEMv_OrAX ? 22 :
                orderedSignature(inst);
            if (signature) forms[form].signatures |= 1u << signature;
        }
        return forms;
    }();
    return result;
}

bool
guestHas(X86CPUID &cpuid, xed_isa_set_enum_t isa_set)
{
    for (unsigned i = 0; i < XED_MAX_CPUID_GROUPS_PER_ISA_SET; ++i) {
        const auto group = xed_get_cpuid_group_enum_for_isa_set(isa_set, i);
        if (group == XED_CPUID_GROUP_INVALID)
            return i == 0; // No feature bit gates the base ISA set.
        bool matches = true;
        for (unsigned j = 0; j < XED_MAX_CPUID_RECS_PER_GROUP; ++j) {
            const auto id = xed_get_cpuid_rec_enum_for_group(group, j);
            if (id == XED_CPUID_REC_INVALID)
                break;
            xed_cpuid_rec_t rec;
            CpuidResult values;
            if (!xed_get_cpuid_rec(id, &rec) ||
                !cpuid.doCpuid(nullptr, rec.leaf, rec.subleaf, values)) {
                matches = false;
                break;
            }
            uint64_t value;
            switch (rec.reg) {
              case XED_REG_EAX: value = values.rax; break;
              case XED_REG_EBX: value = values.rbx; break;
              case XED_REG_ECX: value = values.rcx; break;
              case XED_REG_EDX: value = values.rdx; break;
              default: panic("Unexpected XED CPUID register %u", rec.reg);
            }
            if (bits(value, rec.bit_end, rec.bit_start) != rec.value) {
                matches = false;
                break;
            }
        }
        if (matches)
            return true;
    }
    return false;
}

xed_machine_mode_enum_t
machineMode(HandyM5Reg context)
{
    switch (unsigned(context.submode)) {
      case SixtyFourBitMode: return XED_MACHINE_MODE_LONG_64;
      case RealMode: return XED_MACHINE_MODE_REAL_16;
      case Virtual8086Mode: return XED_MACHINE_MODE_REAL_16;
      case CompatabilityMode:
        return context.defOp == 2 ? XED_MACHINE_MODE_LONG_COMPAT_32 :
                                    XED_MACHINE_MODE_LONG_COMPAT_16;
      default:
        return context.defOp == 2 ? XED_MACHINE_MODE_LEGACY_32 :
                                    XED_MACHINE_MODE_LEGACY_16;
    }
}

// CPUID has already admitted this form. A disabled execution state raises
// its exception before address generation, MXCSR changes, or MMX tag writes.
uint16_t
legacySimdForm(const xed_decoded_inst_t &x, HandyM5Reg context)
{
    const auto form = xed_decoded_inst_get_iform_enum(&x);
    if ((!context.taskSwitched && !context.emulateFpu && context.osfxsr) ||
        xed3_operand_get_vexvalid(&x))
        return form;

    constexpr uint16_t deviceNotAvailable = 65533;
    const auto set = xed_decoded_inst_get_isa_set(&x);
    if (set == XED_ISA_SET_FXSAVE || set == XED_ISA_SET_FXSAVE64)
        return context.taskSwitched || context.emulateFpu ? deviceNotAvailable : form;

    const auto *inst = xed_decoded_inst_inst(&x);
    bool xmm = false;
    bool mmx = xed_decoded_inst_get_iclass(&x) == XED_ICLASS_EMMS;
    for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
        const auto name = xed_operand_name(xed_inst_operand(inst, i));
        if (!xed_operand_is_register(name))
            continue;
        const auto cls = xed_reg_class(xed_decoded_inst_get_reg(&x, name));
        xmm |= cls == XED_REG_CLASS_XMM || cls == XED_REG_CLASS_MXCSR;
        mmx |= cls == XED_REG_CLASS_MMX;
    }
    // Integer-only SSE extensions such as CRC32, MFENCE, and MOVNTI are
    // usable with the SIMD state disabled. MMX-only forms ignore OSFXSR.
    if ((xmm || mmx) && (context.emulateFpu || (xmm && !context.osfxsr)))
        return XED_IFORM_UD2;
    if ((xmm || mmx) && context.taskSwitched)
        return deviceNotAvailable;
    return form;
}

uint8_t
registerIndex(xed_reg_enum_t reg)
{
    if (reg >= XED_REG_AH && reg <= XED_REG_BH)
        return IntFoldBit | (reg - XED_REG_AH);
    const auto full = xed_get_largest_enclosing_register(reg);
    if (full >= XED_REG_RAX && full <= XED_REG_R15)
        return full - XED_REG_RAX;
    if (reg >= XED_REG_XMM0 && reg <= XED_REG_XMM15)
        return reg - XED_REG_XMM0;
    if (reg >= XED_REG_MMX0 && reg <= XED_REG_MMX7)
        return reg - XED_REG_MMX0;
    if (reg >= XED_REG_ST0 && reg <= XED_REG_ST7)
        return reg - XED_REG_ST0;
    if (reg >= XED_REG_ES && reg <= XED_REG_GS)
        return reg - XED_REG_ES;
    if (reg >= XED_REG_CR0 && reg <= XED_REG_CR15)
        return reg - XED_REG_CR0;
    if (reg >= XED_REG_DR0 && reg <= XED_REG_DR7)
        return reg - XED_REG_DR0;
    return ExtMachInst::NoRegister;
}

void
bindAddress(const xed_decoded_inst_t &x, unsigned operand, ExtMachInst &m)
{
    const auto base = xed_decoded_inst_get_base_reg(&x, operand);
    m.explicitAddress = true;
    m.ipRelative = base == XED_REG_RIP || base == XED_REG_EIP;
    m.addressBase = registerIndex(base);
    m.addressIndex = registerIndex(xed_decoded_inst_get_index_reg(&x, operand));
    m.addressSegment = registerIndex(xed_decoded_inst_get_seg_reg(&x, operand));
    m.addressScale = m.addressIndex != ExtMachInst::NoRegister ?
        xed_decoded_inst_get_scale(&x, operand) : 0;
    m.displacement = xed_decoded_inst_get_memory_displacement(&x, operand);
}

ExtMachInst
bindOperands(const std::shared_ptr<DecodedInstruction> &decoded, HandyM5Reg mode)
{
    ExtMachInst m{};
    const auto &x = decoded->xed;
    m.rawIform = xed_decoded_inst_get_iform_enum(&x);
    m.iform = legacySimdForm(x, mode);
    m.iclass = xed_decoded_inst_get_iclass(&x);
    m.dispatchClass = m.iform == m.rawIform ? m.iclass : 0;
    m.category = xed_decoded_inst_get_category(&x);
    m.x87 = xed_decoded_inst_get_extension(&x) == XED_EXTENSION_X87;
    m.alignedMemory128 = xed_decoded_inst_get_attribute(&x, XED_ATTRIBUTE_REQUIRES_ALIGNMENT) &&
        xed_decoded_inst_number_of_memory_operands(&x) &&
        xed_decoded_inst_get_memory_operand_length(&x, 0) == 16;
    const auto *inst = xed_decoded_inst_inst(&x);
    for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
        const auto *op = xed_inst_operand(inst, i);
        const auto name = xed_operand_name(op);
        if (name == XED_OPERAND_IMM0) {
            const auto width = xed_operand_width(op);
            m.variableImmediate = width == XED_OPERAND_WIDTH_Z ||
                                  width == XED_OPERAND_WIDTH_V;
        } else if (xed_operand_operand_visibility(op) == XED_OPVIS_EXPLICIT) {
            if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
                name == XED_OPERAND_AGEN) {
                bindAddress(x, name == XED_OPERAND_MEM1 ? 1 : 0, m);
            }
        }
    }
    m.mode.mode = mode.mode;
    m.mode.submode = mode.submode;
    m.mode.cpl = mode.cpl;
    m.opSize = xed_decoded_inst_get_operand_width(&x) / 8;
    m.addrSize = 1 << xed3_operand_get_easz(&x);
    m.stackSize = 1 << mode.stack;
    m.repeatEqual = xed3_operand_get_rep(&x) == 3;
    m.repeatNotEqual = xed3_operand_get_rep(&x) == 2;
    m.operandSizeOverride = xed3_operand_get_osz(&x);
    // XED numbers overrides as CS, DS, ES, FS, GS, SS.
    constexpr uint8_t segments[] = {0, segment_idx::Cs + 1,
        segment_idx::Ds + 1, segment_idx::Es + 1, segment_idx::Fs + 1,
        segment_idx::Gs + 1, segment_idx::Ss + 1};
    m.segmentOverride = segments[xed3_operand_get_seg_ovd(&x)];
    m.locked = xed3_operand_get_lock(&x);
    m.hasRex = xed3_operand_get_rex(&x);
    m.rexWide = xed3_operand_get_rexw(&x);
    m.rexRegExtension = xed3_operand_get_rexr(&x);
    m.hasVex = xed3_operand_get_vexvalid(&x) == 1;
    if (xed_decoded_inst_get_branch_displacement_width(&x)) {
        m.immediate = xed_decoded_inst_get_branch_displacement(&x);
    } else if (xed_decoded_inst_get_immediate_is_signed(&x)) {
        m.immediate = xed_decoded_inst_get_signed_immediate(&x);
    } else {
        m.immediate = xed_decoded_inst_get_unsigned_immediate(&x);
    }
    if (xed3_operand_get_imm1_bytes(&x))
        m.immediate |= uint64_t(xed3_operand_get_uimm1(&x)) <<
            xed_decoded_inst_get_immediate_width_bits(&x);
    if (m.iform == XED_IFORM_MOV_AL_MEMb || m.iform == XED_IFORM_MOV_MEMb_AL ||
        m.iform == XED_IFORM_MOV_OrAX_MEMv || m.iform == XED_IFORM_MOV_MEMv_OrAX)
        m.immediate = m.displacement; // The moffs template takes an offset.
    if (m.dispatchClass == XED_ICLASS_MOV) {
        // Segment moves retain their architectural checks; ordinary GPR,
        // memory and moffs moves use the ordered binary template.
        const auto dst = decoded->visibleOperand(0);
        const auto src = decoded->visibleOperand(1);
        const auto gpr = [](const std::optional<DecodedOperand> &operand) {
            if (!operand || operand->kind != DecodedOperand::Kind::Register)
                return false;
            const auto reg = xed_get_largest_enclosing_register(
                static_cast<xed_reg_enum_t>(operand->reg));
            return reg >= XED_REG_RAX && reg <= XED_REG_R15;
        };
        const auto memory = [](const std::optional<DecodedOperand> &operand) {
            return operand && operand->kind == DecodedOperand::Kind::Memory;
        };
        const auto immediate = [](const std::optional<DecodedOperand> &operand) {
            return operand && operand->kind == DecodedOperand::Kind::Immediate;
        };
        if (decoded->visibleOperand(2) ||
            !((gpr(dst) && (gpr(src) || memory(src) || immediate(src))) ||
              (memory(dst) && (gpr(src) || immediate(src)))))
            m.dispatchClass = 0;
    }
    m.decoded = decoded;
    // These XED-recognized FSTP aliases have no functional binding in the
    // existing guest. Keep them on the unknown-form path.
    if (m.dispatchClass == XED_ICLASS_FSTP &&
        (m.iform == XED_IFORM_FSTP_X87_ST0_DFD0 ||
         m.iform == XED_IFORM_FSTP_X87_ST0_DFD1))
        m.dispatchClass = 0;
    return m;
}

} // anonymous namespace

std::optional<DecodedOperand>
DecodedInstruction::visibleOperand(unsigned ordinal) const
{
    const auto *inst = xed_decoded_inst_inst(&xed);
    if (!inst) return std::nullopt;
    for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
        const auto *operand = xed_inst_operand(inst, i);
        const auto visibility = xed_operand_operand_visibility(operand);
        if (visibility != XED_OPVIS_EXPLICIT && visibility != XED_OPVIS_IMPLICIT)
            continue;
        if (ordinal--) continue;
        const auto name = xed_operand_name(operand);
        using Kind = DecodedOperand::Kind;
        Kind kind = Kind::Other;
        auto reg = XED_REG_INVALID;
        if (xed_operand_is_register(name)) {
            kind = Kind::Register;
            reg = xed_decoded_inst_get_reg(&xed, name);
        } else if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
                   name == XED_OPERAND_AGEN) {
            kind = Kind::Memory;
        } else if (name == XED_OPERAND_IMM0 || name == XED_OPERAND_IMM1 ||
                   name == XED_OPERAND_RELBR || name == XED_OPERAND_ABSBR ||
                   name == XED_OPERAND_PTR) {
            kind = Kind::Immediate;
        }
        return DecodedOperand{kind, xed_decoded_inst_operand_length_bits(&xed, i),
            unsigned(visibility), unsigned(reg), reg == XED_REG_INVALID ?
            ExtMachInst::NoRegister : registerIndex(reg)};
    }
    return std::nullopt;
}

class Decoder::Features
{
  public:
    xed_chip_features_t guest;
    xed_chip_features_t grammar;

    bool admits(xed_isa_set_enum_t set) const
    {
        return (guest.f[set / 64] & (uint64_t(1) << (set % 64))) != 0;
    }
    explicit Features(ISA *isa)
    {
        static const bool initialized = [] { xed_tables_init(); return true; }();
        (void)initialized;
        xed_get_chip_features(&guest, XED_CHIP_SAPPHIRE_RAPIDS);
        if (isa) {
            for (unsigned i = 1; i < XED_ISA_SET_LAST; ++i) {
                auto set = static_cast<xed_isa_set_enum_t>(i);
                if (admits(set) && !guestHas(*isa->cpuid, set))
                    xed_modify_chip_features(&guest, set, 0);
            }
            // XED has no CPUID record for AMD 3DNow. Preserve the legacy
            // executable templates for guests that explicitly advertise it.
            CpuidResult extended, vendor;
            if (isa->cpuid->doCpuid(nullptr, VendorAndLargestStdFunc, 0, vendor) &&
                vendor.rbx == 0x68747541 && vendor.rdx == 0x69746e65 &&
                vendor.rcx == 0x444d4163 &&  // "AuthenticAMD"
                isa->cpuid->doCpuid(nullptr,
                    0x80000000u | FamilyModelSteppingBrandFeatures, 0, extended))
                xed_modify_chip_features(&guest, XED_ISA_SET_3DNOW,
                                         (extended.rdx >> 31) & 1);
        }
        grammar = guest;
        // XED gates recognition of the entire VEX prefix on the AVX bit.
        // Scalar BMI uses that grammar even with no guest YMM state.
        if (admits(XED_ISA_SET_BMI1) || admits(XED_ISA_SET_BMI2))
            xed_modify_chip_features(&grammar, XED_ISA_SET_AVX, 1);
    }
};

InstructionAction::InstructionAction(const Params &p)
    : SimObject(p), form(str2xed_iform_enum_t(p.form.c_str())),
      action(p.action), width(p.operandBytes), nativeService(p.nativeService)
{
    fatal_if(!form || p.ports.empty() ||
             (!nativeService && (!p.interval ||
                (p.publishAt.empty() && p.computations.empty() &&
                 p.edgeInputs.empty()))) ||
             (p.edgeInputs.size() != p.edgeOutputs.size() ||
              p.edgeInputs.size() != p.edgeLatencies.size()) ||
             (!p.edgeInputs.empty() && (nativeService || !p.readAt.empty() ||
                !p.publishAt.empty() || !p.computations.empty() ||
                !p.grantPorts.empty())) ||
             (nativeService && (!p.readAt.empty() || p.publishAt.size() > 1 ||
                                !p.computations.empty())) ||
             (!p.computations.empty() &&
                (!p.readAt.empty() || !p.publishAt.empty())) ||
             (p.computations.empty() &&
                (!p.computationReadAt.empty() || !p.computationPublishAt.empty())),
             "Invalid instruction action %s.%s", p.form, action);
    timing.unit = p.unit;
    timing.shared = p.shared;
    timing.interval = p.interval;
    timing.executionCycles = p.executionCycles;
    timing.readAt = p.readAt;
    timing.publishAt = p.publishAt;
    timing.edgeInputs = p.edgeInputs;
    timing.edgeOutputs = p.edgeOutputs;
    timing.edgeLatencies = p.edgeLatencies;
    timing.computations = p.computations;
    timing.computationReadAt = p.computationReadAt;
    timing.computationPublishAt = p.computationPublishAt;
    timing.computationGrant = p.computationGrant;
    fatal_if(p.grantPorts.size() != p.grantUnits.size() ||
             p.grantPorts.size() != p.grantShared.size() ||
             p.grantPorts.size() != p.grantIntervals.size() ||
             (!p.grantUops.empty() &&
              p.grantUops.size() != p.grantPorts.size()) ||
             (!p.grantPorts.empty() && p.computationGrant.size() != p.computations.size()),
             "Invalid grant groups for %s.%s", p.form, action);
    for (unsigned i = 0; i < p.grantPorts.size(); ++i) {
        const auto uop = p.grantUops.empty() ? i : p.grantUops[i];
        fatal_if(!p.grantPorts[i] || (p.grantPorts[i] & ~0xfffu) ||
                 !p.grantIntervals[i] || uop >= p.grantPorts.size(),
                 "Invalid grant for %s.%s", p.form, action);
        timing.grants.push_back({static_cast<uint16_t>(p.grantPorts[i]),
                                 p.grantUnits[i], p.grantShared[i],
                                 p.grantIntervals[i], uop});
    }
    for (unsigned port : p.ports) {
        fatal_if(port >= 12, "Invalid instruction port %u", port);
        timing.ports |= 1u << port;
    }
    const unsigned last = timing.readAt.empty() ? 0 :
        *std::max_element(timing.readAt.begin(), timing.readAt.end());
    for (unsigned cycle : timing.publishAt)
        fatal_if(cycle <= last, "%s.%s publishes before computation", p.form, action);
}

void
Decoder::bindActions(const StaticInstPtr &si, const ExtMachInst &mach_inst)
{
    const auto *rules = mach_inst.iform < actions.size() ?
        &actions[mach_inst.iform] : nullptr;
    const unsigned count = si->functionalMicroops();
    const auto first_op = count && si->isMacroop() ? si->fetchMicroop(0) : si;
    const bool fault_only = si->isInvalid() ||
        dynamic_cast<const DecodeFaultInst *>(si.get()) ||
        si->getName() == "ud2" ||
        (count == 1 && first_op->getName() == "fault");
    for (unsigned i = 0; i < count; ++i) {
        auto op = si->isMacroop() ? si->fetchMicroop(i) : si;
        fatal_if(op->executionService() == ExecutionService::Unbound,
                 "X86 action %s has no execution service", op->getName());
        if (!rules || fault_only)
            continue;
        const InstructionAction *selected = nullptr;
        for (const auto *rule : *rules) {
            if ((op->executionActionRole() == rule->action ||
                 op->getName() == rule->action) &&
                (!rule->width || rule->width == mach_inst.opSize) &&
                (!selected || rule->width))
                selected = rule;
        }
        if (!selected)
            continue;
        const auto &t = selected->timing;
        // Rename produces zero-idiom outputs without reading operands or
        // issuing an execution action, so ordinary input edges do not apply.
        if (op->isZeroIdiom() && !t.edgeInputs.empty())
            continue;
        if (selected->nativeService) {
            op->nativeServiceTiming = &t;
            continue;
        }
        fatal_if(op->numSrcRegs() > 64 || t.readAt.size() > op->numSrcRegs() ||
                 (t.computations.empty() && t.edgeInputs.empty() &&
                  t.publishAt.size() != 1 &&
                  t.publishAt.size() != op->numDestRegs()) || op->isMemRef() ||
                 op->isControl() || op->isNonSpeculative(),
                 "Invalid operand timing for %s", selected->action);
        auto bound = std::make_unique<BoundInstructionAction>(
            t, op->numSrcRegs(), op->numDestRegs(),
            op->functionalComputations(), op->functionalOperandRoles());
        op->actionTiming = std::move(bound);
    }
}

static bool
localLoadResult(const StaticInstPtr &load, const StaticInstPtr &consumer)
{
    if (!load->isLoad() || load->isDataPrefetch() || load->numDestRegs() != 1)
        return false;
    const auto &result = load->destRegIdx(0);
    if ((!result.is(IntRegClass) && !result.is(FloatRegClass)) ||
        !result.regClass().isInstructionTemporary(result) ||
        result.getNumPinnedWrites() || load->destBitMask(0) != ~uint64_t(0))
        return false;
    for (unsigned src = 0; src < load->numSrcRegs(); ++src)
        if (load->srcRegIdx(src) == result)
            return false;
    for (unsigned src = 0; src < consumer->numSrcRegs(); ++src)
        if (consumer->srcRegIdx(src) == result)
            return true;
    return false;
}

static void
bindInternalLoadValue(const StaticInstPtr &inst)
{
    if (!inst->isMacroop())
        return;

    // REP's scalar path loads one value for its following store. The
    // allocation belongs to each dynamically expanded load. The block-copy
    // paths use functional fragments to carry the cache-line data.
    if (inst->macroopKind() == MacroopKind::RepCopy) {
        for (unsigned i = 0; i + 1 < inst->functionalMicroops(); ++i) {
            const auto load = inst->fetchMicroop(i);
            const auto store = inst->fetchMicroop(i + 1);
            if (!store->isStore() || !localLoadResult(load, store))
                continue;
            load->temporaryDemand = std::make_unique<StaticTemporaryDemand>(
                StaticTemporaryDemand{0, std::nullopt});
            store->temporaryDemand = std::make_unique<StaticTemporaryDemand>(
                StaticTemporaryDemand{std::nullopt, load->destRegIdx(0)});
        }
        return;
    }

    // The load result of a fused scalar operation remains private to the
    // allocation group. Other functional scratch values carry no PRF charge.
    if (!inst->isMicroFusedMemory() || inst->functionalMicroops() != 2)
        return;
    const auto load = inst->fetchMicroop(0);
    const auto alu = inst->fetchMicroop(1);
    if ((alu->opClass() != IntAluOp && !alu->isFloating()) ||
        alu->isMemRef() || alu->isControl() || alu->isNonSpeculative() ||
        !localLoadResult(load, alu))
        return;
    inst->internalLoadValue = std::make_unique<StaticInternalLoadValue>(
        StaticInternalLoadValue{load->destRegIdx(0), 0});
}

Decoder::Decoder(const X86DecoderParams &p)
    : InstDecoder(p, &fetchChunk), features(new Features(dynamic_cast<ISA *>(p.isa)))
{
    context.submode = SixtyFourBitMode;
    context.defOp = 2;
    context.defAddr = context.stack = 3;
    for (auto rule : p.actions) {
        const auto &forms = xedFormInfo();
        const auto info = rule->form < forms.size() ? forms[rule->form] : FormInfo{};
        const int membership = generatedActionMembership(
            rule->form, info.iclass, info.addressKinds, info.signatures,
            rule->width, rule->action);
        fatal_if(membership == 0, "Unknown action %s for %s", rule->action,
                 xed_iform_enum_t2str(static_cast<xed_iform_enum_t>(rule->form)));
        if (actions.size() <= rule->form)
            actions.resize(rule->form + 1);
        auto &rules = actions[rule->form];
        fatal_if(std::any_of(rules.begin(), rules.end(), [rule](auto existing) {
            return existing->action == rule->action &&
                existing->width == rule->width;
        }), "Duplicate action timing for %s.%s at width %u",
            xed_iform_enum_t2str(static_cast<xed_iform_enum_t>(rule->form)),
            rule->action, rule->width);
        rules.push_back(rule);
    }
}

Decoder::~Decoder() = default;

void
Decoder::reset()
{
    InstDecoder::reset();
    buffered = length = 0;
    instructionWitness.clear();
    instructionChunk.reset();
    instructionObservation = false;
}

void
Decoder::takeOverFrom(InstDecoder *old)
{
    reset();
    context = old->as<Decoder>().context;
}

void
Decoder::moreBytes(const PCStateBase &pc, Addr fetch_pc)
{
    assert(!instDone);
    auto &bytes = pendingDecode->bytes;
    const Addr next = pc.instAddr() + buffered;
    assert(next >= fetch_pc && next - fetch_pc < sizeof(fetchChunk));
    const unsigned offset = next - fetch_pc;
    const unsigned count = std::min<unsigned>(sizeof(fetchChunk) - offset,
                                               bytes.size() - buffered);
    if (!buffered && instructionObservation)
        instructionWitness.begin_observed(pc.instAddr(), instructionAddressSpace);
    if (instructionChunk)
        instructionWitness.observe(*instructionChunk);
    instructionChunk.reset();
    // The fetch interface supplies address-ordered bytes, including on big
    // endian hosts. Only bytes accepted by gem5 fetch/translation reach XED.
    std::memcpy(bytes.data() + buffered,
        reinterpret_cast<const uint8_t *>(&fetchChunk) + offset, count);
    buffered += count;
    outOfBytes = true;
    emi = {};
    standardForm = false;
    if (buffered >= 2 && bytes[0] == 0x0f && bytes[1] == 0x04) {
        if (buffered < 4)
            return;
        pendingDecode->xed = {};
        length = 4;
        emi.iform = 65534; // gem5 simulator opcode, outside XED's namespace.
        emi.immediate = bytes[2] | (unsigned(bytes[3]) << 8);
    } else {
        xed_state_t state;
        const auto width = context.stack == 3 ? XED_ADDRESS_WIDTH_64b :
            context.stack == 2 ? XED_ADDRESS_WIDTH_32b : XED_ADDRESS_WIDTH_16b;
        xed_state_init2(&state, machineMode(context), width);
        auto &x = pendingDecode->xed;
        xed_decoded_inst_zero_set_mode(&x, &state);
        xed_decoded_inst_set_input_chip(&x, XED_CHIP_SAPPHIRE_RAPIDS);
        auto err = xed_decode_with_features(&x, bytes.data(), buffered,
                                            &features->grammar);
        if (err == XED_ERROR_NONE)
            emi.rawIform = xed_decoded_inst_get_iform_enum(&x);
        if (err == XED_ERROR_NONE &&
            !features->admits(xed_decoded_inst_get_isa_set(&x)))
            err = XED_ERROR_INVALID_FOR_CHIP;
        if (err == XED_ERROR_BUFFER_TOO_SHORT && buffered < bytes.size())
            return;
        length = xed_decoded_inst_get_length(&x);
        if (err == XED_ERROR_NONE) {
            standardForm = true;
        } else if (err == XED_ERROR_INSTR_TOO_LONG ||
                   err == XED_ERROR_BUFFER_TOO_SHORT) {
            emi.iform = 65535;
            length = bytes.size();
        } else if (!length || length > buffered) {
            length = buffered;
        }
    }
    emi.mode.submode = context.submode;
    emi.mode.mode = context.mode;
    emi.mode.cpl = context.cpl;
    instDone = true;
    outOfBytes = length == buffered && offset + count == sizeof(fetchChunk);
}

StaticInstPtr
Decoder::decode(PCStateBase &next_pc)
{
    if (!instDone)
        return nullptr;
    auto &pc = next_pc.as<PCState>();
    if (!pc.size()) {
        pc.size(length);
        pc.npc(pc.pc() + length);
    }
    auto &bytes = pendingDecode->bytes;
    std::fill(bytes.begin() + length, bytes.end(), 0);
    pc.functionalBytes(bytes, length, frontendContext());
    if (instructionObservation)
        pc.instructionTranslation(instructionWitness.snapshot(length));

    auto &cache = instructions[frontendContext()];
    auto &si = cache[std::string(reinterpret_cast<const char *>(bytes.data()),
                                 length)];
    if (!si) {
        pendingDecode->length = length;
        if (standardForm)
            emi = bindOperands(pendingDecode, context);
        else
            emi.decoded = pendingDecode;
        si = decodeInst(emi);
        if (standardForm && emi.iform == emi.rawIform) {
            if (emi.iclass == XED_ICLASS_MFENCE)
                si->timingTrait = StaticInst::TimingTrait::ArchitecturalFullFence;
            else if (emi.iclass == XED_ICLASS_CLFLUSH)
                si->timingTrait = StaticInst::TimingTrait::CacheLineFlush;
        }
        pendingDecode = std::make_shared<DecodedInstruction>();
        if (!si->isMacroop())
            X86StaticInst::bindMemberDemand(si, nullptr);
        bindActions(si, emi);
        bindInternalLoadValue(si);
        si->size(length);
    }
    buffered = length = 0;
    instDone = false;
    return si;
}

StaticInstPtr
Decoder::fetchRomMicroop(MicroPC micropc, StaticInstPtr curMacroop)
{
    // The decoupled front-end and return address predictor require
    // the instruction size to be set. '4' is of no particular reason and
    // may require a better method. However, since the microop addresses
    // are anyway not used in the branch predictor and rom instructions
    // are rare it should not make a large difference.
    auto si = microcodeRom.fetchMicroop(micropc, curMacroop);
    X86StaticInst::bindMemberDemand(si, curMacroop.get());
    fatal_if(si->executionService() == ExecutionService::Unbound,
             "X86 ROM action %s has no execution service", si->getName());
    si->size(4);
    return si;
}

} // namespace gem5::X86ISA
