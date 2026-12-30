// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_FRONTEND_CREDIT_HH__
#define __CPU_O3_FRONTEND_CREDIT_HH__

#include <algorithm>
#include <optional>

#include "base/logging.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

// The endpoints for all still-live waits are the current accounting edge.
// Clip each prefix to the measurement interval before taking their union.
struct InstructionTagInterval
{
    const uint64_t from, now;
    uint64_t translation = 0, buffer = 0;

    void translating(uint64_t start, unsigned overlap)
    {
        if (now > start && now - start > overlap)
            translation = std::max(translation,
                now - std::max(from, start + overlap));
    }
    void blocked(uint64_t start, uint64_t miss)
    {
        const auto begin = std::max({from, start, miss});
        if (begin < now)
            buffer = std::max(buffer, now - begin);
    }
    uint64_t stalled() const { return std::max(translation, buffer); }
};

// Byte service is aligned. The first byte handed to the decoder is not.
// InstructionBytes requires each resident block to contain whole services.
struct InstructionByteSpan
{
    Addr address;
    unsigned count;
    bool endsService;
};

constexpr InstructionByteSpan
instructionByteSpan(Addr pc, unsigned buffered, unsigned limit, unsigned budget)
{
    const Addr address = pc + buffered;
    const unsigned available = budget - address % budget;
    return {address, std::min(limit, available), available <= limit};
}

// The current decoder input can outlive its transfer. Reading the
// unconsumed tail does not consume a second byte-array port. Keep only
// the service identity here. Every access still checks the live bytes,
// translation, ready cycle and code-write ordering in InstructionBytes.
class DecodeBlockService
{
    uint64_t transfer = ~uint64_t(0);
    uint64_t touched = ~uint64_t(0);
    Addr block = 0;
    bool valid = false;

  public:
    enum Result { Busy, Reused, Read };

    void invalidate() { valid = false; }

    Result
    take(Addr address, uint64_t now, uint64_t ready, bool withinLine = true)
    {
        if (valid && block == address && transfer >= ready &&
            (touched == now || (withinLine && touched + 1 == now))) {
            touched = now;
            return Reused;
        }
        if (transfer == now)
            return Busy;
        block = address;
        touched = transfer = now;
        valid = true;
        return Read;
    }
};

// A visible member still occupies the IDQ. Only Rename acceptance or
// cancellation can release its units. The source runs at most once per
// edge, so a slot recycled after allocation cannot bypass a second time.
class IdqCredits
{
    const unsigned capacity;
    unsigned used = 0;

  public:
    explicit IdqCredits(unsigned slots) : capacity(slots) {}
    unsigned occupied() const { return used; }
    unsigned free() const { return capacity - used; }

    void enqueue()
    {
        panic_if(!free(), "No free IDQ slot");
        ++used;
    }
    void release(unsigned units)
    {
        panic_if(units > used, "Over-release of IDQ slots");
        used -= units;
    }

    class Edge
    {
        const unsigned width;
        unsigned offered = 0;
      public:
        explicit Edge(unsigned budget) : width(budget) {}
        bool maySend(bool positive) const { return !positive || offered < width; }
        void send()
        {
            panic_if(!maySend(true), "IDQ output width exceeded");
            ++offered;
        }
        unsigned sent() const { return offered; }
    };
};

} // namespace gem5::o3

#endif // __CPU_O3_FRONTEND_CREDIT_HH__
