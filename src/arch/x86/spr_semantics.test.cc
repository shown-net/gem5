// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include <array>
#include <initializer_list>

extern "C" {
#include <xed/xed-interface.h>
}

#include "arch/x86/decode_cache.hh"
#include "arch/x86/spr_semantics.hh"

namespace gem5::X86ISA::spr
{
namespace
{

using Bytes = std::initializer_list<uint8_t>;

xed_error_enum_t
decodeBytes(Bytes code, xed_decoded_inst_t &x, bool long_mode = true)
{
    static const bool initialized = [] { xed_tables_init(); return true; }();
    (void)initialized;
    xed_state_t mode;
    xed_state_init2(&mode,
        long_mode ? XED_MACHINE_MODE_LONG_64 : XED_MACHINE_MODE_LEGACY_32,
        long_mode ? XED_ADDRESS_WIDTH_64b : XED_ADDRESS_WIDTH_32b);
    xed_decoded_inst_zero_set_mode(&x, &mode);
    return xed_decode(&x, code.begin(), code.size());
}

TEST(XedDispatch, ModeSelectsLegacyAliases)
{
    xed_decoded_inst_t x;
    ASSERT_EQ(decodeBytes({0x63, 0xc0}, x), XED_ERROR_NONE);
    EXPECT_EQ(xed_decoded_inst_get_iclass(&x), XED_ICLASS_MOVSXD);
    ASSERT_EQ(decodeBytes({0x63, 0xc0}, x, false), XED_ERROR_NONE);
    EXPECT_EQ(xed_decoded_inst_get_iclass(&x), XED_ICLASS_ARPL);
    EXPECT_NE(decodeBytes({0x82, 0xc0, 1}, x), XED_ERROR_NONE);
    ASSERT_EQ(decodeBytes({0x82, 0xc0, 1}, x, false), XED_ERROR_NONE);
    EXPECT_EQ(xed_decoded_inst_get_iclass(&x), XED_ICLASS_ADD);
}

struct Decoded
{
    Semantics facts;
    unsigned width = 0;

    explicit Decoded(Bytes code)
    {
        xed_decoded_inst_t x;
        const auto err = decodeBytes(code, x);
        EXPECT_EQ(err, XED_ERROR_NONE);
        if (err != XED_ERROR_NONE)
            return;
        EXPECT_EQ(xed_decoded_inst_get_length(&x), code.size());
        const auto *inst = xed_decoded_inst_inst(&x);
        std::array<OperandKind, 2> kinds{};
        unsigned used = 0;
        for (unsigned i = 0; i < xed_inst_noperands(inst) && used < 2; ++i) {
            const auto *arg = xed_inst_operand(inst, i);
            const auto visibility = xed_operand_operand_visibility(arg);
            if (visibility == XED_OPVIS_EXPLICIT || visibility == XED_OPVIS_IMPLICIT)
                kinds[used++] = operandKind(xed_operand_name(arg));
        }
        facts = classify(xed_decoded_inst_get_iclass(&x), kinds[0], kinds[1]);
        width = xed_decoded_inst_get_operand_width(&x) / 8;
    }

    bool pairsWith(Bytes branch) const
    {
        const auto cc = Decoded(branch).facts.condition;
        return cc < 16 && (facts.fusionMask(width) & (1u << cc));
    }
};

TEST(DecodeCache, ValidateWholeInstructionAndContext)
{
    DecodeCache<unsigned> cache;
    std::array<uint8_t, 15> bytes{0x48, 0x83, 0xc0, 1};
    unsigned length = 0;
    cache.insert(0x1000, 7, bytes, 4, 42);
    EXPECT_EQ(cache.lookup(0x1000, 7, bytes.data(), 3, length), 0);
    EXPECT_EQ(cache.lookup(0x1000, 8, bytes.data(), 4, length), 0);
    bytes[4] = 0xcc;
    EXPECT_EQ(cache.lookup(0x1000, 7, bytes.data(), 5, length), 42);
    EXPECT_EQ(length, 4);
    bytes[3] = 2;
    EXPECT_EQ(cache.lookup(0x1000, 7, bytes.data(), 5, length), 0);
    cache.insert(1, 7, bytes, 4, 43);
    EXPECT_EQ(cache.lookup(0x1000, 7, bytes.data(), 4, length), 0);
}

TEST(SprSemantics, AtomicFamilyIgnoresAddressConstruction)
{
    EXPECT_EQ(Decoded({0xf0, 0x01, 0x07}).facts.ordering, OrderingForm::LockedArithmetic);
    EXPECT_EQ(Decoded({0xf0, 0x83, 0x05, 0, 0, 0, 0, 1}).facts.ordering,
              OrderingForm::LockedArithmetic);
    EXPECT_EQ(Decoded({0xf0, 0x0f, 0xb1, 0x07}).facts.ordering,
              OrderingForm::LockedCompareExchange);
    EXPECT_EQ(Decoded({0x87, 0x07}).facts.ordering, OrderingForm::Exchange);
    EXPECT_EQ(Decoded({0x87, 0xc7}).facts.ordering, OrderingForm::None);
}

TEST(SprSemantics, FusionOperands)
{
    const Bytes jne = {0x75, 0}, jle = {0x7e, 0};
    // Same order as the 15 register, immediate and memory controls.
    EXPECT_TRUE(Decoded({0x39, 0xf2}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x66, 0x39, 0xf2}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x66, 0x83, 0xfa, 1}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x66, 0x85, 0xd2}).pairsWith(jle));
    EXPECT_TRUE(Decoded({0x40, 0x38, 0xf2}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x80, 0xfa, 1}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x84, 0xd2}).pairsWith(jle));
    EXPECT_TRUE(Decoded({0x48, 0x39, 0x07}).pairsWith({0x7c, 0}));
    EXPECT_TRUE(Decoded({0x48, 0x3b, 0x14, 0xc7}).pairsWith(jle));
    EXPECT_FALSE(Decoded({0x66, 0x83, 0x3f, 0}).pairsWith(jne));
    EXPECT_FALSE(Decoded({0x48, 0x83, 0x3f, 0}).pairsWith(jne));
    EXPECT_FALSE(Decoded({0x48, 0x2b, 0x17}).pairsWith({0x78, 0}));
    EXPECT_FALSE(Decoded({0x80, 0x3f, 0}).pairsWith(jne));
    EXPECT_FALSE(Decoded({0xf6, 0x07, 1}).pairsWith(jne));
    EXPECT_TRUE(Decoded({0x66, 0x3b, 0x17}).pairsWith(jle));
}

TEST(SprSemantics, AllBranchConditionCodes)
{
    for (uint8_t cc = 0; cc < 16; ++cc) {
        const Decoded shortJcc({uint8_t(0x70 + cc), 0});
        const Decoded nearJcc({0x0f, uint8_t(0x80 + cc), 0, 0, 0, 0});
        EXPECT_EQ(shortJcc.facts.condition, cc);
        EXPECT_EQ(nearJcc.facts.condition, cc);
    }
}

TEST(SprSemantics, EquivalentEncodingsAndConditions)
{
    for (const Decoded cmp : {Decoded({0x38, 0xca}), Decoded({0x3a, 0xd1}),
                              Decoded({0x66, 0x39, 0xca}),
                              Decoded({0x66, 0x3b, 0xd1})}) {
        EXPECT_EQ(cmp.facts.fusionFamily(cmp.width), 1);
        EXPECT_TRUE(cmp.pairsWith({0x75, 0}));
        EXPECT_FALSE(cmp.pairsWith({0x78, 0}));
        EXPECT_FALSE(cmp.pairsWith({0xeb, 0}));
    }
    EXPECT_TRUE(Decoded({0xa8, 1}).pairsWith({0x78, 0}));
    EXPECT_FALSE(Decoded({0x66, 0x83, 0x3f, 1}).pairsWith({0x75, 0}));
    EXPECT_FALSE(Decoded({0x66, 0x01, 0xca}).pairsWith({0x75, 0}));
    EXPECT_EQ(Semantics{}.fusionMask(4), 0);
    EXPECT_EQ(Decoded({0xff, 0xc1}).facts.fusionMask(4), 0xf030);
}

TEST(SprSemantics, StringWidthDirectionAndEntry)
{
    const Decoded copy({0xf3, 0xa4}), wide({0xf3, 0x48, 0xa5});
    EXPECT_EQ(copy.facts.op, Operation::Copy);
    EXPECT_EQ(copy.facts.stringBytes, 1);
    EXPECT_EQ(wide.facts.op, Operation::Copy);
    EXPECT_EQ(wide.facts.stringBytes, 8);
    EXPECT_EQ(Decoded({0xf3, 0xaa}).facts.op, Operation::Fill);
    EXPECT_EQ(Decoded({0xf3, 0x48, 0xab}).facts.stringBytes, 8);
    EXPECT_EQ(Decoded({0xa4}).facts.stringBytes, 0);
    EXPECT_EQ(Decoded({0xf3, 0xa5}).facts.stringBytes, 0);
    EXPECT_TRUE(Decoded({0xfc}).facts.writesDirection());
    EXPECT_EQ(Decoded({0xfd}).facts.op, Operation::SetDirection);
    EXPECT_TRUE(Decoded({0x0f, 0x77}).facts.separateMicrocodeEntry());
    EXPECT_FALSE(Decoded({0x0f, 0x77}).facts.writesDirection());
}

TEST(SprSemantics, SystemAndFloatingPoint)
{
    EXPECT_EQ(Decoded({0x0f, 0x05}).facts.op, Operation::SystemCall);
    EXPECT_EQ(Decoded({0x48, 0x0f, 0x07}).facts.op, Operation::SystemReturn);
    EXPECT_EQ(Decoded({0x48, 0xcf}).facts.op, Operation::InterruptReturn);
    EXPECT_EQ(Decoded({0xcf}).facts.op, Operation::InterruptReturn);
    EXPECT_EQ(Decoded({0x0f, 0xae, 0xf0}).facts.op, Operation::FullFence);
    EXPECT_EQ(Decoded({0x0f, 0xae, 0x1f}).facts.op, Operation::SaveMxcsr);
    EXPECT_EQ(Decoded({0xd9, 0xe0}).facts.op, Operation::FpSign);
    EXPECT_EQ(Decoded({0xd9, 0xe8}).facts.op, Operation::FpMove);
}

TEST(SprSemantics, AddressComputation)
{
    EXPECT_EQ(Decoded({0x48, 0x8d, 0x04, 0x8b}).facts.op, Operation::Address);
    EXPECT_FALSE(Semantics::complexAddress(2, true, 4));
    EXPECT_FALSE(Semantics::complexAddress(8, false, 4));
    EXPECT_FALSE(Semantics::complexAddress(8, true, 1));
    for (unsigned scale : {2, 4, 8})
        EXPECT_TRUE(Semantics::complexAddress(4, true, scale));
}

} // anonymous namespace
} // namespace gem5::X86ISA::spr
