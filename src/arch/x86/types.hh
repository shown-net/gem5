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

#ifndef __ARCH_X86_TYPES_HH__
#define __ARCH_X86_TYPES_HH__

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>

extern "C" {
#include <xed/xed-build-defines.h>
#include <xed/xed-decoded-inst.h>
}

#include "arch/x86/pcstate.hh"
#include "arch/x86/spr_semantics.hh"
#include "base/bitunion.hh"
#include "base/cprintf.hh"

namespace gem5
{

namespace X86ISA
{

//This really determines how many bytes are passed to the decoder.
typedef uint64_t MachInst;

BitUnion8(OperatingMode)
    Bitfield<3> mode;
    Bitfield<2,0> submode;
EndBitUnion(OperatingMode)

BitUnion8(OperatingModeAndCPL)
    Bitfield<5,4> cpl;
    Bitfield<3> mode;
    Bitfield<2,0> submode;
EndBitUnion(OperatingModeAndCPL)

enum X86Mode
{
    LongMode,
    LegacyMode
};

enum X86SubMode
{
    SixtyFourBitMode,
    CompatabilityMode,
    ProtectedMode,
    Virtual8086Mode,
    RealMode
};

// A transient view of one XED operand for the functional templates.
struct DecodedOperand
{
    using Kind = spr::OperandKind;
    Kind kind;
    unsigned width;
    unsigned visibility;
    unsigned reg;
    uint8_t regIndex;
};

// Scratch for a single constructor call. XED exposes explicit and implicit
// operands in assembly order. Suppressed operands have no assembly ordinal.
struct OperandBindings
{
    std::array<DecodedOperand, 4> ordered{};
    unsigned count = 0;
    uint8_t implicitRdx = 0xff;
    uint8_t highDestination() const { return ordered[0].regIndex; }
    uint8_t lowDestination() const { return ordered[1].regIndex; }
    std::optional<DecodedOperand> at(unsigned i) const
    {
        if (i >= count || i >= ordered.size())
            return std::nullopt;
        return ordered[i];
    }
};

// Immutable encoding shared by a macro and its functional members.
struct Encoding
{
    std::array<uint8_t, 15> bytes{};
    uint8_t length = 0;
    bool xmmDestination = false;
    static constexpr uint8_t NoRegister = 0xff;

    // Actual XED form and the dispatch selected for the current control
    // state may differ when an otherwise recognized instruction faults.
    // Zero rawIform denotes no XED form (including old checkpoints).
    uint16_t rawIform;
    uint16_t iform;
    uint16_t iclass;
    // Fault substitutions must bypass class-family dispatch.
    uint16_t dispatchClass;
    uint8_t category;
    bool x87;
    bool variableImmediate;
    bool alignedMemory128;

    // Resolved address expression used by memory microcode.
    uint8_t addressBase = NoRegister;
    uint8_t addressIndex = NoRegister;
    uint8_t addressSegment = NoRegister;
    uint8_t addressScale = 0;
    bool explicitAddress = false;
    bool ipRelative = false;

    uint8_t segmentOverride;
    bool repeatEqual;
    bool repeatNotEqual;
    bool locked;
    bool operandSizeOverride;
    bool hasRex;
    bool rexWide;
    bool rexRegExtension;
    bool hasVex;

    //Immediate fields
    uint64_t immediate;
    uint64_t displacement;

    //The effective operand size.
    uint8_t opSize;
    //The effective address size.
    uint8_t addrSize;
    //The effective stack size.
    uint8_t stackSize;

    //Mode information
    OperatingModeAndCPL mode;

    spr::Semantics semantics;

    // XED's arithmetic RFLAGS masks, shared by every dynamic instance.
    // A definite write includes undefined flags and excludes may-writes.
    uint16_t readFlags = 0;
    uint16_t replacedFlags = 0;
};

// Only the constructor sees transient bindings. ROM and fault handlers
// can also construct instructions from a saved encoding.
struct ExtMachInst : Encoding
{
    const OperandBindings *operands = nullptr;
    std::shared_ptr<const Encoding> encoding;
    ExtMachInst() : Encoding{} {}
    ExtMachInst(const Encoding &e) : Encoding(e) {}
};

inline static std::ostream &
operator << (std::ostream &os, const Encoding &emi)
{
    ccprintf(os, "X86 instruction iform=%u, immediate=%#x, disp=%#x",
             emi.rawIform, emi.immediate, emi.displacement);
    return os;
}

} // namespace X86ISA

} // namespace gem5

#endif // __ARCH_X86_TYPES_HH__
