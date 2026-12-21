/*
 * Copyright (c) 2007 The Hewlett-Packard Development Company
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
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

#ifndef __ARCH_X86_INSTS_STATICINST_HH__
#define __ARCH_X86_INSTS_STATICINST_HH__

#include "arch/x86/pcstate.hh"
#include "arch/x86/regs/ccr.hh"
#include "arch/x86/regs/float.hh"
#include <xed/xed-category-enum.h>
#include <xed/xed-iclass-enum.h>
#include <xed/xed-iform-enum.h>

#include "arch/x86/regs/int.hh"
#include "arch/x86/types.hh"
#include "base/trace.hh"
#include "cpu/static_inst.hh"
#include "cpu/thread_context.hh"
#include "debug/X86.hh"

namespace gem5
{

namespace X86ISA
{

/**
 * Classes for register indices passed to instruction constructors. Using a
 * wrapper struct for these lets take advantage of the compiler's type
 * checking.
 */
struct GpRegIndex
{
    RegIndex index;
    explicit GpRegIndex(RegIndex idx) : index(idx) {}
};

struct FpRegIndex
{
    RegIndex index;
    explicit FpRegIndex(RegIndex idx) : index(idx) {}
};

struct CtrlRegIndex
{
    RegIndex index;
    explicit CtrlRegIndex(RegIndex idx) : index(idx) {}
};

struct CrRegIndex
{
    RegIndex index;
    explicit CrRegIndex(RegIndex idx) : index(idx) {}
};

struct DbgRegIndex
{
    RegIndex index;
    explicit DbgRegIndex(RegIndex idx) : index(idx) {}
};

struct SegRegIndex
{
    RegIndex index;
    explicit SegRegIndex(RegIndex idx) : index(idx) {}
};

/**
 * Base class for all X86 static instructions.
 */

class X86StaticInst : public StaticInst
{
  protected:
    bool
    hasFloatAliasDest(unsigned i) const
    {
        const auto reg = destRegIdx(i).index();
        return reg < NumMMXRegs ||
            (reg >= float_reg::FprBase && reg < float_reg::FprBase + NumMMXRegs) ||
            (reg >= float_reg::StackBase && reg < float_reg::MmxStackBase);
    }
    void addFloatAliasDest(unsigned i);
    void writeFloatAlias(ExecContext *xc, unsigned i, RegVal value) const;

  public:
    bool entersMmx = false;
    void writeMmxState(ExecContext *xc) const;
    static void bindMemberDemand(const StaticInstPtr &instruction,
                                 const StaticInst *macro);
    bool isMicrocodedHint() const
    {
        if (machInst.iform != XED_IFORM_NOP_GPRv_GPRv_0F1E ||
            machInst.length != 4)
            return false;
        const auto &b = machInst.bytes;
        return b[0] == 0xf3 && b[1] == 0x0f && b[2] == 0x1e && b[3] == 0xf9;
    }
    bool hasKnownMicrocodeIdentity() const override
    {
        return isMicrocodedHint() || machInst.iclass == XED_ICLASS_CPUID ||
            machInst.iclass == XED_ICLASS_CLD ||
            (machInst.iform == XED_IFORM_CMPXCHG_LOCK_MEMv_GPRv &&
             machInst.opSize == 4) ||
            ((machInst.repeatEqual || machInst.repeatNotEqual) &&
             machInst.category == XED_CATEGORY_STRINGOP);
    }
    bool usesMicrocodeService() const override
    { return hasKnownMicrocodeIdentity(); }
    unsigned microcodePrefixOps() const override
    {
        return machInst.iclass == XED_ICLASS_CLD ||
               macroopKind() == MacroopKind::RepCopy ||
               macroopKind() == MacroopKind::RepStore;
    }
    unsigned softwarePrefetchKind() const override
    {
        switch (machInst.iclass) {
          case XED_ICLASS_PREFETCHNTA: return 1;
          case XED_ICLASS_PREFETCHT0: return 2;
          case XED_ICLASS_PREFETCHT1:
          case XED_ICLASS_PREFETCHT2: return 3;
          case XED_ICLASS_PREFETCHW: return 4;
          default: return 0;
        }
    }
    unsigned sseArithmeticKind() const override
    {
        switch (machInst.iclass) {
          case XED_ICLASS_SQRTSD:
          case XED_ICLASS_ADDSD:
          case XED_ICLASS_SUBSD:
          case XED_ICLASS_MULSD:
          case XED_ICLASS_MINSD:
          case XED_ICLASS_MAXSD:
          case XED_ICLASS_DIVSD:
            return 1;
          case XED_ICLASS_SQRTSS:
          case XED_ICLASS_ADDSS:
          case XED_ICLASS_SUBSS:
          case XED_ICLASS_MULSS:
          case XED_ICLASS_MINSS:
          case XED_ICLASS_MAXSS:
          case XED_ICLASS_DIVSS:
          case XED_ICLASS_RCPSS:
            return 2;
          case XED_ICLASS_SQRTPD:
          case XED_ICLASS_ADDPD:
          case XED_ICLASS_SUBPD:
          case XED_ICLASS_MULPD:
          case XED_ICLASS_MINPD:
          case XED_ICLASS_MAXPD:
          case XED_ICLASS_DIVPD:
          case XED_ICLASS_HADDPD:
          case XED_ICLASS_HSUBPD:
          case XED_ICLASS_ADDSUBPD:
            return 3;
          case XED_ICLASS_SQRTPS:
          case XED_ICLASS_ADDPS:
          case XED_ICLASS_SUBPS:
          case XED_ICLASS_MULPS:
          case XED_ICLASS_MINPS:
          case XED_ICLASS_MAXPS:
          case XED_ICLASS_DIVPS:
          case XED_ICLASS_HADDPS:
          case XED_ICLASS_HSUBPS:
          case XED_ICLASS_ADDSUBPS:
            return 4;
          case XED_ICLASS_RCPPS: return 4;
          default: return 0;
        }
    }
    bool isSseIntegerAddSub128() const override
    {
        switch (machInst.iclass) {
          case XED_ICLASS_PHADDW:
          case XED_ICLASS_PHADDD:
          case XED_ICLASS_PHADDSW:
          case XED_ICLASS_PHSUBW:
          case XED_ICLASS_PHSUBD:
          case XED_ICLASS_PHSUBSW:
          case XED_ICLASS_PADDQ:
          case XED_ICLASS_PADDUSB:
          case XED_ICLASS_PADDUSW:
          case XED_ICLASS_PSUBUSB:
          case XED_ICLASS_PSUBUSW:
          case XED_ICLASS_PADDSB:
          case XED_ICLASS_PADDSW:
          case XED_ICLASS_PSUBSB:
          case XED_ICLASS_PSUBSW:
          case XED_ICLASS_PSUBB:
          case XED_ICLASS_PSUBW:
          case XED_ICLASS_PSUBD:
          case XED_ICLASS_PSUBQ:
          case XED_ICLASS_PADDB:
          case XED_ICLASS_PADDW:
          case XED_ICLASS_PADDD: {
            // A mandatory SIMD prefix need not set the XED OSZ bit.
            // The MMX and XMM forms share an iclass, not a destination.
            return machInst.xmmDestination;
          }
          default: return false;
        }
    }
    bool maskedSSEDivideAssist64(ExecContext *) const override;
    bool hasLengthChangingPrefix() const override
    {
        return machInst.operandSizeOverride && !machInst.hasVex &&
            !machInst.rexWide && machInst.variableImmediate;
    }
    bool isArchitecturalNop() const override
    {
        // Without CET the guest grammar decodes ENDBR as a 0F 1E hint.
        // Do not extend the measured FA/FB forms to adjacent hints.
        if (machInst.iform == XED_IFORM_NOP_GPRv_GPRv_0F1E) {
            const auto &d = machInst;
            const auto &b = d.bytes;
            return (d.length == 3 && b[2] == 0xfa) ||
                (d.length == 4 && b[0] == 0xf3 && (b[3] == 0xfa || b[3] == 0xfb));
        }
        return machInst.iclass == XED_ICLASS_ENDBR32 ||
            machInst.iclass == XED_ICLASS_ENDBR64 ||
            machInst.iform == XED_IFORM_NOP_90 ||
            machInst.iform == XED_IFORM_NOP_MEMv_0F1F ||
            machInst.iform == XED_IFORM_NOP_GPRv_0F1F;
    }
    bool isArchitecturalX87() const override { return machInst.x87; }
    bool isArchitecturalLfence() const override
    { return machInst.iclass == XED_ICLASS_LFENCE &&
             (!isMicroop() || isLastMicroop()); }
    bool isArchitecturalPause() const override
    { return machInst.iclass == XED_ICLASS_PAUSE; }
    bool opensInterruptShadow(ThreadContext *tc) const override;
    bool isArchitecturalBranch() const override
    {
        switch (machInst.category) {
          case XED_CATEGORY_CALL:
          case XED_CATEGORY_RET:
          case XED_CATEGORY_COND_BR:
          case XED_CATEGORY_UNCOND_BR:
          case XED_CATEGORY_SYSCALL:
          case XED_CATEGORY_SYSRET: return true;
          default: return false;
        }
    }
    bool isArchitecturalConditionalBranch() const override
    { return machInst.category == XED_CATEGORY_COND_BR; }
    bool isArchitecturalNearCall() const override
    { return machInst.iclass == XED_ICLASS_CALL_NEAR; }
    bool isDirectCallToNextInstruction() const override
    {
        return isArchitecturalNearCall() && !isArchitecturalNearIndirectBranch()
            && machInst.immediate == 0;
    }
    bool isArchitecturalNearReturn() const override
    { return machInst.iclass == XED_ICLASS_RET_NEAR; }
    bool isArchitecturalNearIndirectBranch() const override
    {
        switch (machInst.iform) {
          case XED_IFORM_CALL_NEAR_GPRv:
          case XED_IFORM_CALL_NEAR_MEMv:
          case XED_IFORM_JMP_GPRv:
          case XED_IFORM_JMP_MEMv: return true;
          default: return false;
        }
    }
    bool isArchitecturalFarBranch() const override
    {
        return machInst.iclass == XED_ICLASS_CALL_FAR ||
            machInst.iclass == XED_ICLASS_JMP_FAR ||
            (machInst.category == XED_CATEGORY_RET && !isArchitecturalNearReturn()) ||
            machInst.category == XED_CATEGORY_SYSCALL ||
            machInst.category == XED_CATEGORY_SYSRET;
    }
    bool isRasCall() const override
    { return isCall() && isArchitecturalNearCall() && !isDirectCallToNextInstruction(); }
    bool isRasReturn() const override
    { return isReturn() && isArchitecturalNearReturn(); }
    bool isArchitecturalPortIO() const override
    {
        return machInst.category == XED_CATEGORY_IO ||
            machInst.category == XED_CATEGORY_IOSTRINGOP;
    }
    bool isArchitecturalLockedMemory() const override
    {
        return machInst.locked || machInst.iform == XED_IFORM_XCHG_MEMb_GPR8 ||
            machInst.iform == XED_IFORM_XCHG_MEMv_GPRv;
    }
    bool registerMove() const
    {
        return (machInst.iform == XED_IFORM_MOV_GPRv_GPRv_89 ||
                machInst.iform == XED_IFORM_MOV_GPRv_GPRv_8B) &&
            machInst.mode.submode == SixtyFourBitMode;
    }
    bool isFullGprMove() const override
    { return registerMove() && machInst.opSize == 8; }
    bool isZeroExtendingGprMove() const override
    { return registerMove() && machInst.opSize == 4; }
    bool coreFusionFactsKnown() const override { return true; }
    unsigned coreFusionProducerFamily() const override
    {
        if (machInst.opSize == 1) return 0;
        switch (machInst.iclass) {
          case XED_ICLASS_ADD:
          case XED_ICLASS_SUB:
          case XED_ICLASS_CMP: return 1;
          case XED_ICLASS_AND: return 2;
          case XED_ICLASS_TEST:
            return machInst.iform != XED_IFORM_TEST_GPRv_IMMz_F7r1 &&
                machInst.iform != XED_IFORM_TEST_MEMv_IMMz_F7r1 ? 2 : 0;
          case XED_ICLASS_INC:
          case XED_ICLASS_DEC:
            return machInst.iform != XED_IFORM_INC_GPRv_40 &&
                machInst.iform != XED_IFORM_DEC_GPRv_48 ? 3 : 0;
          default: return 0;
        }
    }
    unsigned coreFusionAllowedJccMask() const override
    {
        constexpr unsigned masks[] = {0, 0xf0fc, 0xffff, 0xf030};
        return masks[coreFusionProducerFamily()];
    }
    unsigned coreFusionJccCondition() const override
    {
        switch (machInst.iclass) {
          case XED_ICLASS_JO: return 0;
          case XED_ICLASS_JNO: return 1;
          case XED_ICLASS_JB: return 2;
          case XED_ICLASS_JNB: return 3;
          case XED_ICLASS_JZ: return 4;
          case XED_ICLASS_JNZ: return 5;
          case XED_ICLASS_JBE: return 6;
          case XED_ICLASS_JNBE: return 7;
          case XED_ICLASS_JS: return 8;
          case XED_ICLASS_JNS: return 9;
          case XED_ICLASS_JP: return 10;
          case XED_ICLASS_JNP: return 11;
          case XED_ICLASS_JL: return 12;
          case XED_ICLASS_JNL: return 13;
          case XED_ICLASS_JLE: return 14;
          case XED_ICLASS_JNLE: return 15;
          default: return 255;
        }
    }
    bool isByteTestRegisterFusionCandidate() const
    {
        return machInst.iform == XED_IFORM_TEST_AL_IMMb ||
            machInst.iform == XED_IFORM_TEST_GPR8_GPR8 ||
            machInst.iform == XED_IFORM_TEST_GPR8_IMMb_F6r0;
    }
    bool canStartMacroFusion() const override
    {
        return StaticInst::canStartMacroFusion() ||
               isByteTestRegisterFusionCandidate();
    }
    bool canMacroFuseWith(const StaticInst &next) const override
    {
        const unsigned cc = next.coreFusionJccCondition();
        if (cc >= 16 || machInst.iform == XED_IFORM_CMP_MEMv_IMMb ||
            machInst.iform == XED_IFORM_CMP_MEMv_IMMz ||
            machInst.iform == XED_IFORM_TEST_MEMv_IMMz_F7r0)
            return false;
        return isByteTestRegisterFusionCandidate() ||
            ((coreFusionAllowedJccMask() >> cc) & 1);
    }
    bool isNearIndirectBranch() const override
    { return isIndirectCtrl() && !isReturn() && isArchitecturalNearIndirectBranch(); }

    RegVal zeroIdiomResult(RegIndex destination) const override
    {
        const auto &reg = destRegIdx(destination);
        return reg.is(CCRegClass) && reg.index() == cc_reg::_ZapsIdx ?
            0x44 /* PF | ZF; the other arithmetic flags are clear. */ : 0;
    }

    IntResultRole intResultRole(RegIndex destination) const override
    {
        const auto &reg = destRegIdx(destination);
        if (reg.is(IntRegClass))
            return IntResultRole::GPR;
        if (reg.is(CCRegClass)) {
            if (reg.index() == cc_reg::_CfIdx)
                return IntResultRole::CF;
            if (reg.index() == cc_reg::_OfIdx)
                return IntResultRole::OF;
            return IntResultRole::Flags;
        }
        return IntResultRole::Other;
    }

    static void printMnemonic(std::ostream &os, const char *mnemonic);
    static void printMnemonic(std::ostream &os, const char *instMnemonic,
            const char *mnemonic);
    static void printMem(std::ostream &os, uint8_t segment,
            uint8_t scale, RegIndex index, RegIndex base,
            uint64_t disp, uint8_t addressSize, bool rip);

    static void printSegment(std::ostream &os, int segment);

    static void printReg(std::ostream &os, RegId reg, int size);

  protected:
    using ExtMachInst = X86ISA::ExtMachInst;

  public:
    const std::shared_ptr<const Encoding> encoding;
    const Encoding &machInst;
    uint8_t operandAccessOffset = 0;

  protected:
    // Constructor.
    X86StaticInst(const char *mnem, ExtMachInst _machInst, OpClass __opClass) :
        StaticInst(mnem, __opClass),
        encoding(_machInst.encoding ? _machInst.encoding :
                 std::make_shared<const Encoding>(_machInst)),
        machInst(*encoding)
    {
        executionServiceInfo = ExecutionService::Unbound;
    }

    std::string_view executionActionRole() const override
    {
        switch (executionServiceInfo) {
          case ExecutionService::Load: return "memory_read";
          case ExecutionService::Store: return "memory_store";
          case ExecutionService::StoreAddress: return "memory_store_address";
          case ExecutionService::StoreData: return "memory_store_data";
          default: return {};
        }
    }

    std::string generateDisassembly(
            Addr pc, const loader::SymbolTable *symtab) const override;

    static void divideStep(uint64_t divident, uint64_t divisor,
                           uint64_t &quotient, uint64_t &remainder,
                           Fault &fault);

    static void addCheckUnsignedOverflow(uint64_t &value, uint64_t addend,
                                         Fault &fault);

    static inline uint64_t
    merge(uint64_t into, RegIndex index, uint64_t val, int size)
    {
        X86IntReg reg = into;
        if (index & IntFoldBit) {
            reg.H = val;
            return reg;
        }
        switch(size) {
          case 1:
            reg.L = val;
            break;
          case 2:
            reg.X = val;
            break;
          case 4:
            //XXX Check if this should be zeroed or sign extended
            reg = 0;
            reg.E = val;
            break;
          case 8:
            reg.R = val;
            break;
          default:
            panic("Tried to merge with unrecognized size %d.\n", size);
        }
        return reg;
    }

    static inline uint64_t
    pick(uint64_t from, RegIndex index, int size)
    {
        X86IntReg reg = from;
        DPRINTF(X86, "Picking with size %d\n", size);
        if (index & IntFoldBit)
            return reg.H;
        switch(size) {
          case 1:
            return reg.L;
          case 2:
            return reg.X;
          case 4:
            return reg.E;
          case 8:
            return reg.R;
          default:
            panic("Tried to pick with unrecognized size %d.\n", size);
        }
    }

    static inline int64_t
    signedPick(uint64_t from, RegIndex index, int size)
    {
        X86IntReg reg = from;
        DPRINTF(X86, "Picking with size %d\n", size);
        if (index & IntFoldBit)
            return reg.SH;
        switch(size) {
          case 1:
            return reg.SL;
          case 2:
            return reg.SX;
          case 4:
            return reg.SE;
          case 8:
            return reg.SR;
          default:
            panic("Tried to pick with unrecognized size %d.\n", size);
        }
    }

    void
    advancePC(PCStateBase &pcState) const override
    {
        pcState.as<PCState>().advance();
    }

    void
    advancePC(ThreadContext *tc) const override
    {
        PCState pc = tc->pcState().as<PCState>();
        pc.advance();
        tc->pcState(pc);
    }

    std::unique_ptr<PCStateBase>
    buildRetPC(const PCStateBase &cur_pc,
            const PCStateBase &call_pc) const override
    {
        PCStateBase *ret_pc_ptr = call_pc.clone();
        ret_pc_ptr->as<PCState>().uEnd();
        ret_pc_ptr->set(call_pc.instAddr() + size());
        return std::unique_ptr<PCStateBase>{ret_pc_ptr};
    }
};

} // namespace X86ISA
} // namespace gem5

#endif //__ARCH_X86_INSTS_STATICINST_HH__
