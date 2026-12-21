/*
 * Copyright (c) 2008 The Regents of The University of Michigan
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

#include "arch/x86/cpuid.hh"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <utility>

#include "base/bitfield.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "cpu/thread_context.hh"
#include "debug/X86.hh"
#include "sim/system.hh"

namespace gem5
{

namespace X86ISA
{

CpuidResult
guestTopology(uint32_t index, uint32_t cpus, uint32_t apic_id)
{
    if (index == 0)
        return CpuidResult(0, 1, apic_id, 1 << 8);
    if (index == 1) {
        unsigned shift = 0;
        while ((uint64_t(1) << shift) < cpus)
            ++shift;
        return CpuidResult(shift, cpus, apic_id, (2 << 8) | 1);
    }
    return CpuidResult(0, 0, apic_id, index & 0xff);
}

void
constrainXstateFeatures(uint32_t function, uint32_t index, uint64_t xstate,
                        CpuidResult &result)
{
    constexpr uint64_t avx_state = (uint64_t(1) << 1) | (uint64_t(1) << 2);
    constexpr uint64_t avx512_state = avx_state | (uint64_t(7) << 5);
    constexpr uint64_t amx_state = uint64_t(3) << 17;
    const bool avx = (xstate & avx_state) == avx_state;
    const bool avx512 = (xstate & avx512_state) == avx512_state;
    const bool amx = (xstate & amx_state) == amx_state;

    if (function == FamilyModelStepping && !avx) {
        // FMA, AVX and F16C need SSE and YMM state.
        result.rcx &= ~((1u << 12) | (1u << 28) | (1u << 29));
    } else if (function == ExtendedFeatures && index == 0) {
        if (!avx) {
            result.rbx &= ~(1u << 5); // AVX2
            result.rcx &= ~((1u << 9) | (1u << 10)); // VAES, VPCLMULQDQ
        }
        if (!avx512) {
            result.rbx &= ~((1u << 16) | (1u << 17) | (1u << 21) |
                            (1u << 26) | (1u << 27) | (1u << 28) |
                            (1u << 30) | (1u << 31));
            result.rcx &= ~((1u << 1) | (1u << 6) | (1u << 11) |
                            (1u << 12) | (1u << 14));
            result.rdx &= ~((1u << 2) | (1u << 3) | (1u << 8) |
                            (1u << 23));
        }
        if (!amx)
            result.rdx &= ~((1u << 22) | (1u << 24) | (1u << 25));
    } else if (function == ExtendedFeatures && index == 1) {
        if (!avx) {
            // SHA512, SM3, SM4, AVX-VNNI and AVX-IFMA use AVX state.
            result.rax &= ~((1u << 0) | (1u << 1) | (1u << 2) |
                            (1u << 4) | (1u << 23));
            result.rdx &= ~((1u << 4) | (1u << 5) | (1u << 10) |
                            (1u << 19)); // AVX10 also requires AVX state.
        }
        if (!avx512) {
            result.rax &= ~(1u << 5); // AVX512_BF16
        }
        if (!amx) {
            result.rax &= ~(1u << 21); // AMX_FP16
            result.rdx &= ~(1u << 8);  // AMX_COMPLEX
        }
    }
}

X86CPUID::X86CPUID(const std::string& vendor, const std::string& name)
    : vendorString(vendor), nameString(name)
{
    fatal_if(vendorString.size() != 12,
             "CPUID vendor string must be 12 characters\n");
}

void
X86CPUID::addStandardFunc(uint32_t func, std::vector<uint32_t> values)
{
    if (func == ExtendedFeatures) {
        // Leaf 7 EAX advertises the largest supported subleaf. Require a
        // complete four-register entry even for an empty intermediate one.
        const bool invalid = values.empty() || values.size() % 4 != 0 ||
                             values[0] >= values.size() / 4;
        fatal_if(invalid,
                 "CPUID leaf 7 must provide all advertised subleaves\n");
    }
    if ((func == FamilyModelStepping || func == ExtendedFeatures) &&
        capabilities.count(ExtendedState)) {
        // Resolve state dependencies once, before either execution engine
        // builds its instruction set from the guest feature words.
        const auto &state = capabilities.at(ExtendedState);
        const uint64_t mask = state.size() < 4 ? 0 :
            (uint64_t(state[2]) << 32) | state[0];
        for (size_t i = 0; i + 3 < values.size(); i += 4) {
            CpuidResult entry(values[i], values[i + 1],
                              values[i + 2], values[i + 3]);
            constrainXstateFeatures(func, i / 4, mask, entry);
            values[i] = entry.rax;
            values[i + 1] = entry.rbx;
            values[i + 2] = entry.rdx;
            values[i + 3] = entry.rcx;
        }
    }
    capabilities[func] = std::move(values);
}

void
X86CPUID::addExtendedFunc(uint32_t func, std::vector<uint32_t> values)
{
    // Extended functions begin with 8000_0000h, but the enum is based from
    // zero, so we need to add that to the function value.
    capabilities[func | 0x80000000] = values;
}

bool
X86CPUID::supportsShortString(bool copy, bool zero)
{
    // CPUID.7.0:EDX.FSRM covers nonempty MOVSB. FZRM and FSRS
    // are separate capabilities in CPUID.7.1:EAX.
    const bool fsrm = copy && !zero;
    CpuidResult features{};
    if (!doCpuid(nullptr, ExtendedFeatures, fsrm ? 0 : 1, features))
        return false;
    return fsrm ? (features.rdx & (1U << 4)) :
        (features.rax & (1U << (copy ? 10 : 11)));
}

bool
X86CPUID::doCpuid(ThreadContext * tc, uint32_t function, uint32_t index,
                  CpuidResult &result)
{
    constexpr uint32_t ext = 0x80000000;

    DPRINTF(X86, "Calling CPUID function %x with index %d\n", function, index);

    if (tc && (function == ExtendedTopology ||
               function == V2ExtendedTopology)) {
        result = guestTopology(index, tc->getSystemPtr()->threads.size(),
                               tc->contextId());
        return true;
    }

    // Handle the string-related CPUID functions specially
    if (function == VendorAndLargestStdFunc) {
        result = CpuidResult(NumStandardCpuidFuncs - 1,
                             stringToRegister(vendorString.c_str()),
                             stringToRegister(vendorString.c_str() + 4),
                             stringToRegister(vendorString.c_str() + 8));

        return true;
    } else if (function == (ext | VendorAndLargestExtFunc)) {
        result = CpuidResult(0x80000000 + NumExtendedCpuidFuncs - 1,
                             stringToRegister(vendorString.c_str()),
                             stringToRegister(vendorString.c_str() + 4),
                             stringToRegister(vendorString.c_str() + 8));

        return true;
    } else if ((function == (ext | NameString1)) ||
               (function == (ext | NameString2)) ||
               (function == (ext | NameString3))) {
        // Zero fill anything beyond the end of the string. This
        // should go away once the string is a vetted parameter.
        char cleanName[nameStringSize];
        memset(cleanName, '\0', nameStringSize);
        strncpy(cleanName, nameString.c_str(), nameStringSize-1);

        int funcNum = bits(function, 15, 0);
        int offset = (funcNum - NameString1) * 16;
        assert(nameStringSize >= offset + 16);
        result = CpuidResult(
                stringToRegister(cleanName + offset + 0),
                stringToRegister(cleanName + offset + 4),
                stringToRegister(cleanName + offset + 12),
                stringToRegister(cleanName + offset + 8));

        return true;
    }

    // Reserved leaves within the advertised ranges return zeros on both
    // simulated CPUs and KVM. String leaves are handled above.
    if (!capabilities.count(function)) {
        result = CpuidResult();
        return function < NumStandardCpuidFuncs ||
            (function >= ext && function < ext + NumExtendedCpuidFuncs);
    }

    // Unlike CPUID leaves with a zero terminator, leaf 7 uses subleaf 0 EAX
    // as its maximum. Empty intermediate subleaves do not end enumeration.
    if (function == ExtendedFeatures && index > capabilities[function][0]) {
        result = CpuidResult();
        return true;
    }

    size_t cap_offset = 0;

    // Ignore index values for functions that do not take index values.
    if (hasSignificantIndex(function)) {
        cap_offset = size_t(index) * 4;
    }

    // Ensure we have the offset and 4 dwords after it.
    if (cap_offset + 4 > capabilities[function].size()) {
        result = CpuidResult();
        return true;
    }

    auto &cap_vec = capabilities[function];
    result = CpuidResult(cap_vec[cap_offset + 0], cap_vec[cap_offset + 1],
                         cap_vec[cap_offset + 2], cap_vec[cap_offset + 3]);
    if (tc && function == FamilyModelStepping) {
        const unsigned cpus = tc->getSystemPtr()->threads.size();
        result.rbx = (result.rbx & 0xffff) |
                     (uint64_t(std::min(cpus, 255u)) << 16) |
                     (uint64_t(tc->contextId() & 0xff) << 24);
        result.rdx = cpus > 1 ? result.rdx | (uint64_t(1) << 28) :
                                result.rdx & ~(uint64_t(1) << 28);
    } else if (tc && function == CacheParams && (result.rax & 0x1f)) {
        const unsigned cpus = tc->getSystemPtr()->threads.size();
        const unsigned level = (result.rax >> 5) & 7;
        const unsigned sharing = level >= 3 ? cpus : 1;
        result.rax = (result.rax & 0x3fff) |
                     ((std::min(sharing, 4096u) - 1) << 14) |
                     ((std::min(cpus, 64u) - 1) << 26);
    }
    DPRINTF(X86, "CPUID function %x returning (%x, %x, %x, %x)\n",
            function, result.rax, result.rbx, result.rdx, result.rcx);

    return true;
}

uint64_t
X86CPUID::stringToRegister(const char *str)
{
    uint64_t reg = 0;
    for (int pos = 3; pos >=0; pos--) {
        reg <<= 8;
        reg |= str[pos];
    }
    return reg;
}

// Return true if the CPUID function takes ECX index as an input AND
// those multiple index values are supported in gem5.
bool
X86CPUID::hasSignificantIndex(uint32_t function)
{
    uint16_t family = bits(function, 31, 16);
    uint16_t funcNum = bits(function, 15, 0);

    if (family == 0x0000) {
        switch (funcNum) {
          case CacheParams:
          case ExtendedFeatures:
          case ExtendedTopology:
          case V2ExtendedTopology:
          case ExtendedState:
            return true;
          default:
            return false;
        }
    }

    return false;
}

} // namespace X86ISA
} // namespace gem5
