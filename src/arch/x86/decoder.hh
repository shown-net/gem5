/*
 * Copyright (c) 2012 Google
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

#ifndef __ARCH_X86_DECODER_HH__
#define __ARCH_X86_DECODER_HH__

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "arch/generic/decoder.hh"
#include "arch/x86/microcode_rom.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/types.hh"
#include "cpu/static_inst.hh"
#include "fst_instruction_fetch.hh"
#include "params/X86Decoder.hh"

namespace gem5::X86ISA
{

// -1 means semantic role declarations are incomplete for this iform.
int generatedActionMembership(unsigned iform, unsigned iclass,
                              unsigned addressKinds, unsigned signatures,
                              unsigned width,
                              std::string_view action);

class InstructionAction;

class Decoder : public InstDecoder
{
  private:
    // Each decoder owns its feature policy. The fetch address never forms
    // part of the functional instruction key.
    class Features;
    std::unique_ptr<Features> features;
    using InstMap = std::unordered_map<std::string, StaticInstPtr>;
    std::unordered_map<RegVal, InstMap> instructions;
    std::vector<std::vector<InstructionAction *>> actions;
    void bindActions(const StaticInstPtr &si, const ExtMachInst &mach_inst);
    X86ISAInst::MicrocodeRom microcodeRom;

    HandyM5Reg context = 0;
    uint64_t fetchChunk = 0;
    std::shared_ptr<DecodedInstruction> pendingDecode =
        std::make_shared<DecodedInstruction>();
    unsigned buffered = 0;
    unsigned length = 0;
    ExtMachInst emi{};
    bool standardForm = false;

    fastsim::fst::InstructionByteWitness instructionWitness;
    std::optional<fastsim::fst::TranslationFragment> instructionChunk;
    uint64_t instructionAddressSpace = 0;
    bool instructionObservation = false;

    StaticInstPtr decodeInst(ExtMachInst mach_inst);

  public:
    Decoder(const X86DecoderParams &p);
    ~Decoder() override;

    uint64_t frontendContext() const { return context; }
    void setM5Reg(HandyM5Reg value) { context = value; }
    void reset() override;
    void takeOverFrom(InstDecoder *old) override;

    void
    observeInstructionChunk(const fastsim::fst::TranslationFragment &fragment,
                            uint64_t asid)
    {
        instructionChunk = fragment;
        instructionAddressSpace = asid;
        instructionObservation = true;
    }

    void moreBytes(const PCStateBase &pc, Addr fetch_pc) override;
    StaticInstPtr decode(PCStateBase &pc) override;
    StaticInstPtr fetchRomMicroop(MicroPC micropc,
                                  StaticInstPtr cur_macroop) override;
};

} // namespace gem5::X86ISA

#endif // __ARCH_X86_DECODER_HH__
