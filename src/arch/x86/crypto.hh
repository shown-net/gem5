// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_CRYPTO_HH__
#define __ARCH_X86_CRYPTO_HH__

#include <array>
#include <cstdint>
#include <utility>

namespace gem5::X86ISA::crypto
{

using Block = std::array<uint8_t, 16>;
using Pair = std::pair<uint64_t, uint64_t>;

inline Block
unpack(uint64_t lo, uint64_t hi)
{
    Block out;
    for (int i = 0; i < 8; ++i) {
        out[i] = lo >> (8 * i);
        out[i + 8] = hi >> (8 * i);
    }
    return out;
}

inline Pair
pack(const Block &v)
{
    Pair out{};
    for (int i = 0; i < 8; ++i) {
        out.first |= uint64_t(v[i]) << (8 * i);
        out.second |= uint64_t(v[i + 8]) << (8 * i);
    }
    return out;
}

constexpr uint8_t
multiply(uint8_t a, uint8_t b)
{
    uint8_t result = 0;
    while (b) {
        if (b & 1)
            result ^= a;
        a = (a << 1) ^ (a & 0x80 ? 0x1b : 0);
        b >>= 1;
    }
    return result;
}

constexpr uint8_t
inverse(uint8_t a)
{
    // The nonzero group has order 255. Exponent 254 also maps zero to zero.
    uint8_t result = 1;
    for (unsigned exponent = 254; exponent; exponent >>= 1) {
        if (exponent & 1)
            result = multiply(result, a);
        a = multiply(a, a);
    }
    return result;
}

constexpr uint8_t
rol8(uint8_t a, unsigned n)
{
    return (a << n) | (a >> (8 - n));
}

constexpr auto
substitution(bool decrypt)
{
    std::array<uint8_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        const uint8_t a = inverse(i);
        const uint8_t b = a ^ rol8(a, 1) ^ rol8(a, 2) ^ rol8(a, 3) ^
                          rol8(a, 4) ^ 0x63;
        table[decrypt ? b : i] = decrypt ? i : b;
    }
    return table;
}
inline constexpr auto Sbox = substitution(false);
inline constexpr auto InvSbox = substitution(true);

inline void
mixColumns(Block &state, bool decrypt)
{
    const std::array<uint8_t, 4> coefficients = decrypt ?
        std::array<uint8_t, 4>{14, 11, 13, 9} :
        std::array<uint8_t, 4>{2, 3, 1, 1};
    const Block input = state;
    for (unsigned col = 0; col < 4; ++col) {
        for (unsigned row = 0; row < 4; ++row) {
            uint8_t value = 0;
            for (unsigned i = 0; i < 4; ++i)
                value ^= multiply(coefficients[i],
                                  input[4 * col + ((row + i) & 3)]);
            state[4 * col + row] = value;
        }
    }
}

inline Pair
aesRound(const Block &input, const Block &key, bool decrypt, bool last)
{
    const auto &sbox = decrypt ? InvSbox : Sbox;
    Block state;
    for (unsigned col = 0; col < 4; ++col) {
        for (unsigned row = 0; row < 4; ++row) {
            const unsigned source = (decrypt ? col - row : col + row) & 3;
            state[col * 4 + row] = sbox[input[source * 4 + row]];
        }
    }
    if (!last)
        mixColumns(state, decrypt);
    for (unsigned i = 0; i < state.size(); ++i)
        state[i] ^= key[i];
    return pack(state);
}

inline Pair
keyAssist(const Block &input, uint8_t rcon)
{
    Block state;
    for (unsigned half : {0U, 8U}) {
        for (unsigned i = 0; i < 4; ++i) {
            state[half + i] = Sbox[input[half + 4 + i]];
            state[half + 4 + i] = Sbox[input[half + 4 + ((i + 1) & 3)]];
        }
        state[half + 4] ^= rcon;
    }
    return pack(state);
}

inline Pair
carryless(uint64_t a, uint64_t b)
{
    __uint128_t result = 0;
    for (unsigned bit = 0; bit < 64; ++bit)
        if ((b >> bit) & 1)
            result ^= __uint128_t(a) << bit;
    return {uint64_t(result), uint64_t(result >> 64)};
}

inline Pair
gfAffine(const Block &input, const Block &matrix, uint8_t add, bool invert)
{
    Block result;
    for (unsigned lane = 0; lane < 16; ++lane) {
        const uint8_t x = invert ? inverse(input[lane]) : input[lane];
        result[lane] = add;
        for (unsigned bit = 0; bit < 8; ++bit)
            result[lane] ^= __builtin_parity(x & matrix[(lane & 8) + 7 - bit])
                            << bit;
    }
    return pack(result);
}

} // namespace gem5::X86ISA::crypto
#endif // __ARCH_X86_CRYPTO_HH__
