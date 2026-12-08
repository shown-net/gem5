// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_PACKED_STRING_HH__
#define __ARCH_X86_PACKED_STRING_HH__

#include <algorithm>
#include <array>
#include <cstdint>

#include "base/bitfield.hh"

namespace gem5::X86ISA
{

class PackedString
{
    std::array<int, 16> values{};
  public:
    const unsigned size;

    PackedString(uint64_t lo, uint64_t hi, unsigned control)
        : size(control & 1 ? 8 : 16)
    {
        const unsigned width = 128 / size;
        for (unsigned i = 0; i < size; ++i) {
            const auto word = i < size / 2 ? lo : hi;
            const unsigned offset = (i % (size / 2)) * width;
            const unsigned value = (word >> offset) & mask(width);
            values[i] = control & 2 ? int(sext(value, width)) : int(value);
        }
    }

    unsigned
    implicitLength() const
    {
        return std::find(values.begin(), values.begin() + size, 0) -
               values.begin();
    }

    unsigned
    explicitLength(uint64_t length, bool wide) const
    {
        const unsigned width = wide ? 64 : 32;
        if (bits(length, width - 1))
            length = -length;
        return std::min<uint64_t>(length & mask(width), size);
    }

    unsigned
    compare(const PackedString &rhs, unsigned left_len, unsigned right_len,
            unsigned control) const
    {
        unsigned result = 0;
        for (unsigned j = 0; j < size; ++j) {
            bool match = false;
            switch ((control >> 2) & 3) {
              case 0: // Equal any
                for (unsigned i = 0; i < left_len && j < right_len; ++i)
                    match |= values[i] == rhs.values[j];
                break;
              case 1: // Inclusive range pairs
                for (unsigned i = 1; i < left_len && j < right_len; i += 2)
                    match |= values[i - 1] <= rhs.values[j] &&
                             rhs.values[j] <= values[i];
                break;
              case 2: // Equal each, including two invalid elements
                if (j < left_len && j < right_len)
                    match = values[j] == rhs.values[j];
                else
                    match = j >= left_len && j >= right_len;
                break;
              case 3: // Equal ordered: a match can continue past the vector.
                match = true;
                for (unsigned i = 0; i < left_len && i + j < size; ++i)
                    match &= i + j < right_len && values[i] == rhs.values[i + j];
                break;
            }
            result |= unsigned(match) << j;
        }
        const unsigned polarity = (control >> 4) & 3;
        if (polarity == 1)
            result ^= mask(size);
        if (polarity == 3)
            result ^= mask(right_len);
        return result;
    }

    uint64_t
    unitMask(unsigned matches, unsigned first) const
    {
        uint64_t result = 0;
        const unsigned width = 128 / size;
        for (unsigned i = 0; i < size / 2; ++i) {
            if (matches & (1U << (first + i)))
                result |= mask(width) << (i * width);
        }
        return result;
    }
};

} // namespace gem5::X86ISA

#endif
