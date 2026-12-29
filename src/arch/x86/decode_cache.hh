// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_DECODE_CACHE_HH__
#define __ARCH_X86_DECODE_CACHE_HH__

#include <array>
#include <cstdint>
#include <cstring>

namespace gem5::X86ISA
{

// Host reuse only. PC selects a candidate, never authorizes fetching bytes.
// A short fragment must go through XED: new code can be shorter than old.
template<class Inst>
class DecodeCache
{
    struct Entry
    {
        uint64_t pc, context;
        std::array<uint8_t, 15> bytes;
        uint8_t length = 0;
        Inst instruction{};
    };
    std::array<Entry, 4096> entries;

    Entry &at(uint64_t pc)
    {
        return entries[(pc ^ (pc >> 12)) & (entries.size() - 1)];
    }

  public:
    Inst lookup(uint64_t pc, uint64_t context, const uint8_t *data,
                unsigned count, unsigned &length)
    {
        const auto &e = at(pc);
        if (!e.length || count < e.length || pc != e.pc || context != e.context ||
            std::memcmp(data, e.bytes.data(), e.length))
            return {};
        length = e.length;
        return e.instruction;
    }

    void insert(uint64_t pc, uint64_t context,
                const std::array<uint8_t, 15> &bytes, unsigned length,
                const Inst &inst)
    {
        at(pc) = {pc, context, bytes, uint8_t(length), inst};
    }
};

} // namespace gem5::X86ISA
#endif
