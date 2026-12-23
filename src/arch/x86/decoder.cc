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
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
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
    FamilyBuilder build = nullptr;
    std::vector<std::string> shapes;
};

std::string
operandShape(const xed_inst_t *inst)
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
                return width == XED_OPERAND_WIDTH_MEM32REAL ? "F32" :
                       width == XED_OPERAND_WIDTH_M64REAL ? "F64" : "";
            }
            if (xed_operand_nonterminal_name(op) == XED_NONTERMINAL_X87) {
                x87_register = true;
                first_explicit_x87 = first_visible;
            }
            first_visible = false;
        }
        return x87_register ? (x87_pop ? "FPop" : first_explicit_x87 ? "FReg" : "FTop") : "";
    }
    std::string shape;
    for (unsigned i = 0; i < xed_inst_noperands(inst); ++i) {
        const auto *op = xed_inst_operand(inst, i);
        const auto visibility = xed_operand_operand_visibility(op);
        if (visibility != XED_OPVIS_EXPLICIT && visibility != XED_OPVIS_IMPLICIT)
            continue;
        const auto name = xed_operand_name(op);
        if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
            name == XED_OPERAND_AGEN) {
            shape += "M";
        } else if (name == XED_OPERAND_IMM0 || name == XED_OPERAND_IMM1 ||
                   name == XED_OPERAND_RELBR) {
            shape += visibility == XED_OPVIS_IMPLICIT ? "ONE" : "I";
        } else if (xed_operand_is_register(name)) {
            const auto nt = xed_operand_nonterminal_name(op);
            const auto reg = xed_operand_reg(op);
            if (nt == XED_NONTERMINAL_MMX_R || nt == XED_NONTERMINAL_MMX_B ||
                (reg >= XED_REG_MMX0 && reg <= XED_REG_MMX7))
                shape += "MMX";
            else if (nt == XED_NONTERMINAL_XMM_R || nt == XED_NONTERMINAL_XMM_B ||
                     (reg >= XED_REG_XMM0 && reg <= XED_REG_XMM15))
                shape += "XMM";
            else
                shape += "R";
        }
    }
    return shape;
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
            auto &entry = forms[form];
            entry.build = familyBuilder(entry.iclass);
            auto shape = operandShape(inst);
            if (form == XED_IFORM_MOV_AL_MEMb || form == XED_IFORM_MOV_OrAX_MEMv)
                shape = "Rmoffs";
            if (form == XED_IFORM_MOV_MEMb_AL || form == XED_IFORM_MOV_MEMv_OrAX)
                shape = "moffsR";
            if (!shape.empty())
                entry.shapes.push_back(std::move(shape));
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
        return context.taskSwitched || context.emulateFpu ?
            deviceNotAvailable : static_cast<uint16_t>(form);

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
bindOperands(const xed_decoded_inst_t &x, OperandBindings &bindings,
             HandyM5Reg mode)
{
    ExtMachInst m{};
    m.rawIform = xed_decoded_inst_get_iform_enum(&x);
    m.iform = legacySimdForm(x, mode);
    m.iclass = xed_decoded_inst_get_iclass(&x);
    m.dispatchClass = m.iform == m.rawIform ? m.iclass : 0;
    m.category = xed_decoded_inst_get_category(&x);
    if (const auto *flags = xed_decoded_inst_get_rflags_info(&x)) {
        constexpr unsigned arithmetic = CcFlagMask | CfofMask;
        m.readFlags = arithmetic &
            xed_flag_set_mask(xed_simple_flag_get_read_flag_set(flags));
        if (xed_simple_flag_get_must_write(flags))
            m.replacedFlags = arithmetic &
                xed_flag_set_mask(xed_simple_flag_get_written_flag_set(flags));
    }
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
        const auto visibility = xed_operand_operand_visibility(op);
        if (visibility == XED_OPVIS_SUPPRESSED &&
            m.iclass == XED_ICLASS_MULX && xed_operand_is_register(name)) {
            const auto reg = xed_decoded_inst_get_reg(&x, name);
            if (reg == XED_REG_EDX || reg == XED_REG_RDX)
                bindings.implicitRdx = registerIndex(reg);
        }
        if (visibility != XED_OPVIS_EXPLICIT && visibility != XED_OPVIS_IMPLICIT)
            continue;
        const auto index = bindings.count++;
        if (index >= bindings.ordered.size())
            continue;
        using Kind = DecodedOperand::Kind;
        Kind kind = Kind::Other;
        auto reg = XED_REG_INVALID;
        if (xed_operand_is_register(name)) {
            kind = Kind::Register;
            reg = xed_decoded_inst_get_reg(&x, name);
        } else if (name == XED_OPERAND_MEM0 || name == XED_OPERAND_MEM1 ||
                   name == XED_OPERAND_AGEN) {
            kind = Kind::Memory;
        } else if (name == XED_OPERAND_IMM0 || name == XED_OPERAND_IMM1 ||
                   name == XED_OPERAND_RELBR || name == XED_OPERAND_ABSBR ||
                   name == XED_OPERAND_PTR) {
            kind = Kind::Immediate;
        }
        bindings.ordered[index] = DecodedOperand{kind, xed_decoded_inst_operand_length_bits(&x, i),
            unsigned(visibility), unsigned(reg), reg == XED_REG_INVALID ?
            ExtMachInst::NoRegister : registerIndex(reg)};
    }
    panic_if(m.dispatchClass == XED_ICLASS_MULX &&
             (bindings.count != 3 || bindings.implicitRdx == ExtMachInst::NoRegister),
             "MULX requires two destinations, an explicit source and EDX/RDX");
    m.operands = &bindings;
    if (auto dst = bindings.at(0))
        m.xmmDestination = dst->kind == DecodedOperand::Kind::Register &&
                           dst->width == 128;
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
        const auto dst = bindings.at(0);
        const auto src = bindings.at(1);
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
        if (bindings.at(2) ||
            !((gpr(dst) && (gpr(src) || memory(src) || immediate(src))) ||
              (memory(dst) && (gpr(src) || immediate(src)))))
            m.dispatchClass = 0;
    }
    // These XED-recognized FSTP aliases have no functional binding in the
    // existing guest. Keep them on the unknown-form path.
    if (m.dispatchClass == XED_ICLASS_FSTP &&
        (m.iform == XED_IFORM_FSTP_X87_ST0_DFD0 ||
         m.iform == XED_IFORM_FSTP_X87_ST0_DFD1))
        m.dispatchClass = 0;
    return m;
}

} // anonymous namespace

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

Decoder::Decoder(const X86DecoderParams &p)
    : InstDecoder(p, &fetchChunk), features(new Features(dynamic_cast<ISA *>(p.isa)))
{
    context.submode = SixtyFourBitMode;
    context.defOp = 2;
    context.defAddr = context.stack = 3;
    const auto &forms = xedFormInfo();
    for (const auto *rule : p.actions) {
        for (const auto &name : rule->params().form) {
            const auto form = str2xed_iform_enum_t(name.c_str());
            fatal_if(!form, "Unknown XED form %s for %s", name, rule->action);
            const auto &info = forms.at(form);
            const int membership = generatedActionMembership(
                form, info.iclass, info.addressKinds, info.shapes,
                rule->width, rule->action);
            fatal_if(membership == 0, "Unknown action %s for %s",
                     rule->action, name);
            if (actions.size() <= form)
                actions.resize(form + 1);
            auto &rules = actions[form];
            for (auto *existing : rules) {
                fatal_if(existing->action == rule->action &&
                         existing->width == rule->width,
                         "Duplicate action timing for %s.%s at width %u",
                         name, rule->action, rule->width);
            }
            rules.push_back(rule);
        }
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
    const Addr next = pc.instAddr() + buffered;
    assert(next >= fetch_pc && next - fetch_pc < sizeof(fetchChunk));
    const unsigned offset = next - fetch_pc;
    const unsigned count = std::min<unsigned>(sizeof(fetchChunk) - offset,
                                               bytes.size() - buffered);
    supplyBytes(pc, reinterpret_cast<const uint8_t *>(&fetchChunk) + offset,
                count, offset + count == sizeof(fetchChunk));
}

void
Decoder::supplyBytes(const PCStateBase &pc, const uint8_t *data,
                     unsigned count, bool consumed)
{
    assert(!instDone && count && count <= remainingBytes());
    if (!buffered && instructionObservation)
        instructionWitness.begin_observed(pc.instAddr(), instructionAddressSpace);
    if (instructionChunk)
        instructionWitness.observe(*instructionChunk);
    instructionChunk.reset();
    // The fetch interface supplies address-ordered bytes, including on big
    // endian hosts. Only bytes accepted by gem5 fetch/translation reach XED.
    std::memcpy(bytes.data() + buffered, data, count);
    buffered += count;
    outOfBytes = true;
    emi = {};
    standardForm = false;
    if (buffered >= 2 && bytes[0] == 0x0f && bytes[1] == 0x04) {
        if (buffered < 4)
            return;
        xed = {};
        length = 4;
        emi.iform = 65534; // gem5 simulator opcode, outside XED's namespace.
        emi.immediate = bytes[2] | (unsigned(bytes[3]) << 8);
    } else {
        xed_state_t state;
        const auto width = context.stack == 3 ? XED_ADDRESS_WIDTH_64b :
            context.stack == 2 ? XED_ADDRESS_WIDTH_32b : XED_ADDRESS_WIDTH_16b;
        xed_state_init2(&state, machineMode(context), width);
        auto &x = xed;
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
    outOfBytes = length == buffered && consumed;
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
    std::fill(bytes.begin() + length, bytes.end(), 0);
    pc.functionalBytes(bytes, length, frontendContext());
    if (instructionObservation)
        pc.instructionTranslation(instructionWitness.snapshot(length));

    auto &cache = instructions[frontendContext()];
    auto &si = cache[std::string(reinterpret_cast<const char *>(bytes.data()),
                                 length)];
    if (!si) {
        OperandBindings bindings;
        if (standardForm)
            emi = bindOperands(xed, bindings, context);
        emi.length = length;
        emi.bytes = bytes;
        emi.encoding = std::make_shared<const Encoding>(emi);
        const auto build = emi.dispatchClass ?
            xedFormInfo()[emi.iform].build : nullptr;
        si = build ? build(emi) : decodeInst(emi);
        emi.operands = nullptr;
        spr::bind(si, emi, standardForm,
                  emi.iform < actions.size() ? &actions[emi.iform] : nullptr);
        si->size(length);
    }
    emi = {};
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
