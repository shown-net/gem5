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

#ifndef __ARCH_X86_INSTS_MACROOP_HH__
#define __ARCH_X86_INSTS_MACROOP_HH__

#include "arch/x86/insts/badmicroop.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/emulenv.hh"
#include "arch/x86/types.hh"

namespace gem5
{

namespace X86ISA
{
// Base class for combinationally generated macroops
class MacroopBase : public X86StaticInst
{
  protected:
    const char *macrocodeBlock;

    const uint32_t numMicroops;
    X86ISA::EmulEnv env;

    void
    setMicrocodeBlock(const char *block, MacroopKind kind)
    {
        macrocodeBlock = block;
        // Block identity is immutable after the generated constructor adjusts
        // env. Dynamic REP and Stack Engine eligibility remains with consumers.
        macroopInfo = kind;
        if (env.stackSize != 8 || env.dataSize != 8)
            return;
        switch (macroopInfo) {
          case MacroopKind::CallImmediate:
            nearStackInfo = NearStackControl::DirectCall;
            encodedDeliverySlots = 2;
            break;
          case MacroopKind::CallRegister:
            nearStackInfo = NearStackControl::RegisterCall;
            encodedDeliverySlots = 2;
            break;
          case MacroopKind::CallMemory:
          case MacroopKind::CallPcRelative:
            nearStackInfo = NearStackControl::MemoryCall;
            encodedDeliverySlots = 3;
            break;
          case MacroopKind::Return:
            nearStackInfo = NearStackControl::Return;
            encodedDeliverySlots = 1;
            break;
          case MacroopKind::ReturnImmediate:
            nearStackInfo = NearStackControl::ReturnImmediate;
            encodedDeliverySlots = 3;
            break;
          default:
            break;
        }
    }

    //Constructor.
    MacroopBase(const char *mnem, ExtMachInst _machInst,
            uint32_t _numMicroops, X86ISA::EmulEnv _env) :
                X86StaticInst(mnem, _machInst, No_OpClass),
                numMicroops(_numMicroops), env(_env)
    {
        assert(numMicroops);
        microops = new StaticInstPtr[numMicroops];
        flags[IsMacroop] = true;
        executionServiceInfo = ExecutionService::Functional;
    }

    ~MacroopBase()
    {
        delete [] microops;
    }

    StaticInstPtr * microops;

    StaticInstPtr
    fetchMicroop(MicroPC microPC) const override
    {
        if (microPC >= numMicroops)
            return badMicroop;
        else
            return microops[microPC];
    }

    std::string
    generateDisassembly(Addr pc,
                        const loader::SymbolTable *symtab) const override
    {
        return mnemonic;
    }

  public:
    uint64_t immediate() const { return machInst.immediate; }
    const ExtMachInst &getExtMachInst() const { return machInst; }
    int64_t displacement() const { return machInst.displacement; }

    X86ISA::EmulEnv
    getEmulEnv() const
    {
        return env;
    }

    const char *getMicrocodeBlock() const { return macrocodeBlock; }

    bool
    nonTemporalStore() const
    {
        switch (machInst.iclass) {
          case XED_ICLASS_MOVNTI:
          case XED_ICLASS_MOVNTQ:
          case XED_ICLASS_MOVNTPS:
          case XED_ICLASS_MOVNTPD:
          case XED_ICLASS_MOVNTDQ:
            return true;
          default:
            return false;
        }
    }

    bool usesMicrocodeService() const override
    {
        if (hasKnownMicrocodeIdentity()) return true;
        if (isArchitecturalBranch()) return false;
        for (uint32_t i = 0; i < numMicroops; ++i)
            if (microops[i]->isMicrocodeControl()) return true;
        return false;
    }

    unsigned functionalMicroops() const override { return numMicroops; }

    void size(size_t newSize) override
    {
        for (int i = 0; i < numMicroops; i++) {
            microops[i]->size(newSize);
        }
        _size = newSize;
    }
};

} // namespace X86ISA
} // namespace gem5

#endif //__ARCH_X86_INSTS_MACROOP_HH__
