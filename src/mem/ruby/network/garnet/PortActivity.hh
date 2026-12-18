// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_RUBY_NETWORK_GARNET_PORT_ACTIVITY_HH__
#define __MEM_RUBY_NETWORK_GARNET_PORT_ACTIVITY_HH__

#include <cstdint>
#include <vector>

#include "base/bitfield.hh"

namespace gem5::ruby::garnet
{

// The mask tracks occupancy. Link arrival time and pipeline stage are
// still checked by the port. Visit occupied ports in topology order.
class PortActivity
{
  public:
    void init(unsigned ports) { words.assign((ports + 63) / 64, 0); }

    void mark(unsigned port) { words[port / 64] |= bit(port); }
    void clear(unsigned port) { words[port / 64] &= ~bit(port); }

    int
    next(unsigned start = 0) const
    {
        unsigned index = start / 64;
        if (index >= words.size())
            return -1;
        uint64_t active = words[index] & ~(bit(start) - 1);
        while (!active) {
            if (++index == words.size())
                return -1;
            active = words[index];
        }
        return 64 * index + findLsbSet(active);
    }

  private:
    static uint64_t bit(unsigned port) { return uint64_t{1} << (port % 64); }

    std::vector<uint64_t> words;
};

} // namespace gem5::ruby::garnet

#endif
