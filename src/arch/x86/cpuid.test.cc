/*
 * Copyright (c) 2026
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

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <vector>

#include "arch/x86/cpuid.hh"
#include "base/gtest/logging.hh"

namespace gem5
{
namespace X86ISA
{
namespace
{

void
expectZero(const CpuidResult &result)
{
    EXPECT_EQ(result.rax, 0);
    EXPECT_EQ(result.rbx, 0);
    EXPECT_EQ(result.rcx, 0);
    EXPECT_EQ(result.rdx, 0);
}

TEST(X86CpuidTest, DefaultLeaf7DoesNotRepeatSubleafZero)
{
    X86CPUID cpuid("GenuineIntel", "test");
    cpuid.addStandardFunc(ExtendedFeatures, {0, 0x01880601, 0, 0});
    CpuidResult result;
    ASSERT_TRUE(cpuid.hasSignificantIndex(ExtendedFeatures));
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 0, result));
    EXPECT_EQ(result.rbx, 0x01880601);
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 1, result));
    expectZero(result);
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures,
                             std::numeric_limits<uint32_t>::max(), result));
    expectZero(result);
}

TEST(X86CpuidTest, Leaf7ReturnsConfiguredSubleafOne)
{
    X86CPUID cpuid("GenuineIntel", "test");
    // Vector register order is EAX, EBX, EDX, ECX.
    cpuid.addStandardFunc(ExtendedFeatures,
                          {1, 0x200, 0, 0, 0x1c00, 2, 3, 4});
    CpuidResult result;
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 1, result));
    EXPECT_EQ(result.rax, 0x1c00);
    EXPECT_EQ(result.rbx, 2);
    EXPECT_EQ(result.rdx, 3);
    EXPECT_EQ(result.rcx, 4);
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 2, result));
    expectZero(result);
}

TEST(X86CpuidTest, ShortStringFeaturesAreIndependent)
{
    X86CPUID cpuid("GenuineIntel", "test");
    // The vector uses EAX, EBX, EDX, ECX for each subleaf.
    cpuid.addStandardFunc(ExtendedFeatures, {0, 0, 1u << 4, 0});
    EXPECT_TRUE(cpuid.supportsShortString(true, false));
    EXPECT_FALSE(cpuid.supportsShortString(true, true));
    EXPECT_FALSE(cpuid.supportsShortString(false, false));

    cpuid.addStandardFunc(ExtendedFeatures, {1, 0, 0, 0, 1u << 10, 0, 0, 0});
    EXPECT_FALSE(cpuid.supportsShortString(true, false));
    EXPECT_TRUE(cpuid.supportsShortString(true, true));
    EXPECT_FALSE(cpuid.supportsShortString(false, true));

    cpuid.addStandardFunc(ExtendedFeatures, {1, 0, 0, 0, 1u << 11, 0, 0, 0});
    EXPECT_FALSE(cpuid.supportsShortString(true, true));
    EXPECT_TRUE(cpuid.supportsShortString(false, false));
    EXPECT_TRUE(cpuid.supportsShortString(false, true));
}

TEST(X86CpuidTest, EmptyIntermediateLeaf7DoesNotHideLaterSubleaf)
{
    X86CPUID cpuid("GenuineIntel", "test");
    cpuid.addStandardFunc(ExtendedFeatures,
                          {2, 0x200, 0, 0, 0, 0, 0, 0, 0, 0, 0x17, 0});
    CpuidResult result;
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 1, result));
    expectZero(result);
    ASSERT_TRUE(cpuid.doCpuid(nullptr, ExtendedFeatures, 2, result));
    EXPECT_EQ(result.rdx, 0x17);
}

TEST(X86CpuidTest, RejectsIncompleteLeaf7Configuration)
{
    X86CPUID cpuid("GenuineIntel", "test");
    const auto reject = [&](const std::vector<uint32_t> &values) {
        gtestLogOutput.str("");
        gtestLogOutput.clear();
        EXPECT_THROW(cpuid.addStandardFunc(ExtendedFeatures, values),
                     GTestException);
        EXPECT_NE(gtestLogOutput.str().find("CPUID leaf 7"), std::string::npos);
    };
    reject({});
    reject({1, 0, 0, 0});
    reject({0, 0, 0, 0, 0});
}

TEST(X86CpuidTest, GuestTopologyUsesGuestCpuCountAndApicId)
{
    auto smt = guestTopology(0, 3, 2);
    EXPECT_EQ(smt.rax, 0);
    EXPECT_EQ(smt.rbx, 1);
    EXPECT_EQ(smt.rcx, 1u << 8);
    EXPECT_EQ(smt.rdx, 2);

    auto cores = guestTopology(1, 3, 2);
    EXPECT_EQ(cores.rax, 2); // Three cores require two APIC ID bits.
    EXPECT_EQ(cores.rbx, 3);
    EXPECT_EQ(cores.rcx, (2u << 8) | 1);
    EXPECT_EQ(cores.rdx, 2);

    auto end = guestTopology(2, 3, 2);
    EXPECT_EQ(end.rax, 0);
    EXPECT_EQ(end.rbx, 0);
    EXPECT_EQ(end.rcx, 2);
    EXPECT_EQ(end.rdx, 2);
    EXPECT_EQ(guestTopology(1, 1, 0).rax, 0);
}

TEST(X86CpuidTest, InstructionFeaturesRequireAvailableXstate)
{
    constexpr uint64_t avx512_state = 0xe6;
    constexpr uint64_t amx_state = uint64_t(3) << 17;
    constexpr uint32_t amx_leaf0 = (1u << 22) | (1u << 24) | (1u << 25);
    CpuidResult leaf0(0, (1u << 5) | (1u << 16),
                      amx_leaf0 | (1u << 23) | (1u << 31), 0);
    constrainXstateFeatures(ExtendedFeatures, 0,
                            avx512_state | (uint64_t(1) << 17), leaf0);
    EXPECT_EQ(leaf0.rdx & amx_leaf0, 0);
    EXPECT_EQ(leaf0.rdx & ((1u << 23) | (1u << 31)),
              (1u << 23) | (1u << 31));
    EXPECT_EQ(leaf0.rbx, (1u << 5) | (1u << 16));

    CpuidResult leaf1((1u << 21) | (1u << 10), 0, 1u << 8, 0);
    constrainXstateFeatures(ExtendedFeatures, 1, avx512_state, leaf1);
    EXPECT_EQ(leaf1.rax, 1u << 10); // Keep unrelated fast REP capability.
    EXPECT_EQ(leaf1.rdx, 0);

    CpuidResult complete(0, (1u << 5) | (1u << 16), amx_leaf0, 0);
    constrainXstateFeatures(ExtendedFeatures, 0,
                            avx512_state | amx_state, complete);
    EXPECT_EQ(complete.rbx, (1u << 5) | (1u << 16));
    EXPECT_EQ(complete.rdx, amx_leaf0);

    CpuidResult legacy(0, (1u << 5) | (1u << 16), amx_leaf0, 0);
    constrainXstateFeatures(ExtendedFeatures, 0, 0x2, legacy);
    EXPECT_EQ(legacy.rbx, 0);
    EXPECT_EQ(legacy.rdx, 0);

    CpuidResult avx10(0, 0, 1u << 19, 0);
    constrainXstateFeatures(ExtendedFeatures, 1, 0x6, avx10);
    EXPECT_EQ(avx10.rdx, 1u << 19);
    constrainXstateFeatures(ExtendedFeatures, 1, 0x2, avx10);
    EXPECT_EQ(avx10.rdx, 0);
}

} // anonymous namespace
} // namespace X86ISA
} // namespace gem5
