// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_SHA_HH__
#define __ARCH_X86_SHA_HH__

#include <array>
#include <cstdint>

namespace gem5::X86ISA::sha
{

using Words = std::array<uint32_t, 4>;

inline Words
words(uint64_t lo, uint64_t hi)
{
    return {uint32_t(lo), uint32_t(lo >> 32), uint32_t(hi), uint32_t(hi >> 32)};
}

inline uint64_t
pack(uint32_t lo, uint32_t hi)
{
    return (uint64_t(hi) << 32) | lo;
}

inline uint32_t
rotate(uint32_t value, unsigned count)
{
    return (value >> count) | (value << (32 - count));
}

inline Words
sha1msg1(Words a, Words b)
{
    return {a[0] ^ b[2], a[1] ^ b[3], a[2] ^ a[0], a[3] ^ a[1]};
}

inline Words
sha1msg2(Words a, Words b)
{
    const uint32_t w16 = rotate(a[3] ^ b[2], 31);
    return {rotate(a[0] ^ w16, 31), rotate(a[1] ^ b[0], 31),
            rotate(a[2] ^ b[1], 31), w16};
}

inline Words
sha1nexte(Words a, Words b)
{
    b[3] += rotate(a[3], 2);
    return b;
}

inline Words
sha1rnds4(Words state, Words message, unsigned function)
{
    constexpr Words k{0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
    uint32_t e = 0; // The first message word already includes E.
    for (unsigned i = 0; i < 4; ++i) {
        const auto [d, c, b, a] = state;
        uint32_t f = b ^ c ^ d;
        if (function == 0)
            f = (b & c) | (~b & d);
        if (function == 2)
            f = (b & c) | (b & d) | (c & d);
        state = {c, rotate(b, 2), a, rotate(a, 27) + f + e +
                 k[function] + message[3 - i]};
        e = d;
    }
    return state;
}

inline Words
sha256msg1(Words a, Words b)
{
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t x = i == 3 ? b[0] : a[i + 1];
        a[i] += rotate(x, 7) ^ rotate(x, 18) ^ (x >> 3);
    }
    return a;
}

inline Words
sha256msg2(Words a, Words b)
{
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t x = i < 2 ? b[i + 2] : a[i - 2];
        a[i] += rotate(x, 17) ^ rotate(x, 19) ^ (x >> 10);
    }
    return a;
}

inline Words
sha256rnds2(Words cdgh, Words abef, uint64_t wk)
{
    for (unsigned i = 0; i < 2; ++i) {
        const auto [f, e, b, a] = abef;
        const auto [h, g, d, c] = cdgh;
        const uint32_t t1 = h + (rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25))
            + ((e & f) ^ (~e & g)) + uint32_t(wk >> (32 * i));
        const uint32_t t2 = (rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22))
            + ((a & b) ^ (a & c) ^ (b & c));
        abef = {e, d + t1, a, t1 + t2};
        cdgh = {g, f, c, b};
    }
    return abef;
}

} // namespace gem5::X86ISA::sha

#endif
