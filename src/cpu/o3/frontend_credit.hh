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

// Streaming MITE delivery leaves less time for the DSB write port. Track
// excess work across *contiguous* complete code lines. One entry absorbs
// bursts. The first line can also use the initially empty assembly buffer.
struct DsbFillBudget
{
    Addr next = MaxAddr;
    unsigned excess = 0;

    bool defer(Addr line, unsigned units, unsigned sustained,
               unsigned burst, bool backpressure)
    {
        const bool contiguous = line == next;
        next = line + 64;
        if (!sustained || backpressure || units <= sustained) {
            excess = 0;
            return false;
        }
        if (!contiguous)
            excess = 0;
        excess = std::min(burst + 1, excess + units - sustained);
        return units > 2 * sustained || (contiguous && excess > burst);
    }
};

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

/**
 * Physical IDQ credits. The component wire is zero delay and handshakes
 * one item at a time. Acknowledgement releases the physical slot, while
 * functional members live until allocation or squash.
 */
class IdqCredits
{
    const unsigned capacity;
    unsigned queuedUnits = 0;
    uint64_t pendingItem = 0;
    InstSeqNum pendingSequence = 0;

  public:
    explicit IdqCredits(unsigned slots) : capacity(slots) {}

    unsigned queued() const { return queuedUnits; }
    unsigned inFlight() const { return pendingItem != 0; }
    unsigned occupied() const { return queuedUnits + inFlight(); }
    unsigned free() const { return capacity - occupied(); }
    unsigned size() const { return capacity; }

    void
    enqueue()
    {
        panic_if(!free(), "No free IDQ slot");
        ++queuedUnits;
    }

    // Apply the visible cutoff before opening the next arbitration edge.
    unsigned
    cancel(InstSeqNum through, unsigned queued)
    {
        panic_if(queued > queuedUnits, "Over-release of queued IDQ slots");
        queuedUnits -= queued;
        if (pendingItem && pendingSequence > through) {
            pendingItem = 0;
            ++queued;
        }
        return queued;
    }

    class Edge
    {
        IdqCredits &queue;
        const unsigned opening;
        const unsigned width;
        unsigned confirmed = 0;
        unsigned admitted = 0;
        std::optional<unsigned> bypassLimit;

      public:
        Edge(IdqCredits &credits, unsigned budget)
            : queue(credits), opening(credits.free()), width(budget)
        {}

        bool
        maySend(bool positive)
        {
            if (!positive) return true;
            if (confirmed >= width) return false;
            return !bypassLimit || confirmed < *bypassLimit;
        }

        void
        send(uint64_t item, InstSeqNum sequence)
        {
            panic_if(!item || queue.pendingItem || !queue.queuedUnits ||
                     !maySend(true), "Invalid IDQ transfer");
            --queue.queuedUnits;
            queue.pendingItem = item;
            queue.pendingSequence = sequence;
        }

        void
        accept(uint64_t item)
        {
            panic_if(!item || queue.pendingItem != item,
                     "Stale IDQ acknowledgement");
            queue.pendingItem = 0;
            ++confirmed;
        }

        void
        refilled(unsigned units)
        {
            panic_if(bypassLimit || queue.pendingItem ||
                     units > opening + confirmed, "Invalid IDQ refill");
            // Only the prefix funded by opening vacancies can bypass.
            bypassLimit = confirmed + opening;
            admitted = units;
        }

        unsigned sent() const { return confirmed; }
        unsigned recycled() const
        { return admitted > opening ? admitted - opening : 0; }
        bool fullRefill() const { return !opening && admitted; }

        void
        finish() const
        {
            panic_if(queue.pendingItem || queue.occupied() > queue.capacity ||
                     opening + confirmed != queue.free() + admitted,
                     "IDQ credit mismatch open=%u admitted=%u sent=%u end=%u",
                     opening, admitted, confirmed, queue.free());
        }
    };
};

} // namespace gem5::o3

#endif // __CPU_O3_FRONTEND_CREDIT_HH__
