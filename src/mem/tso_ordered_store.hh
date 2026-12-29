// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_TSO_ORDERED_STORE_HH__
#define __MEM_TSO_ORDERED_STORE_HH__

#include <algorithm>
#include <memory>

#include "base/extensible.hh"
#include "base/logging.hh"
#include "mem/request.hh"

namespace gem5
{
// The LSQ verified that this ordinary read has no overlapping older store.
// Ruby still checks every older packet, permission and the physical lookup.
class DisjointRead : public Extension<Request, DisjointRead>
{
  public:
    explicit DisjointRead(uint64_t seq) : sequence(seq) {}
    uint64_t sequence;
    std::unique_ptr<ExtensionBase> clone() const override
    { return std::make_unique<DisjointRead>(*this); }
};

// A home can release a combining credit before its downstream write
// completes. Keep a fence obligation across that early reply without
// retaining an LSQ entry, a packet, or a pointer to the issuing CPU.
class StreamingDrain
{
    uint64_t pending = 0;
    Tick latest = 0;

  public:
    void admit() { ++pending; }
    void acknowledge(Tick visible)
    {
        panic_if(!pending, "Unmatched streaming write acknowledgement");
        --pending;
        latest = std::max(latest, visible);
    }
    bool waiting(Tick now) const { return pending || now < latest; }
};

// A sealed NT group publishes at the home, including masked groups.
class StreamingStore : public Extension<Request, StreamingStore>
{
  public:
    StreamingStore(const std::shared_ptr<StreamingDrain> &owner, Tick delay)
        : drain(owner), returnDelay(delay)
    {}
    const std::shared_ptr<StreamingDrain> drain;
    const Tick returnDelay;
    bool acceptedBySequencer = false;
    std::unique_ptr<ExtensionBase> clone() const override
    { return std::make_unique<StreamingStore>(*this); }
};

/** A committed ordinary store whose visibility is ordered by Ruby L0. */
class TSOOrderedStore : public Extension<Request, TSOOrderedStore>
{
  public:
    // Number of retired stores represented by this request. This is metadata,
    // not an additional queue entry or a store-service budget.
    unsigned logicalStores = 1;
    // A split packet without the logical SQ credit still transfers data.
    // The aligned string engine can supply eight complete qwords as one
    // write. Ordinary XMM and scalar groups follow the number of stores,
    // even when repeated writes cover the very same bytes.
    unsigned ownershipUnits(bool fullStringLine) const
    {
        return std::max(logicalStores, fullStringLine ? 8u : 1u);
    }
    // Zero excludes special or stale requests from same-line read bypass.
    uint64_t lastProducer = 0;

    // Set synchronously only by a Sequencer using the supporting protocol.
    bool acceptedBySequencer = false;

    std::unique_ptr<ExtensionBase> clone() const override
    { return std::make_unique<TSOOrderedStore>(*this); }
};
}
#endif
