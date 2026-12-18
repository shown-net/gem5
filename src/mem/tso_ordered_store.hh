// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_TSO_ORDERED_STORE_HH__
#define __MEM_TSO_ORDERED_STORE_HH__

#include "base/extensible.hh"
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

// A sealed NT group publishes at the home, including masked groups.
class StreamingStore : public Extension<Request, StreamingStore>
{
  public:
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
    // Zero excludes special or stale requests from same-line read bypass.
    uint64_t lastProducer = 0;

    // Set synchronously only by a Sequencer using the supporting protocol.
    bool acceptedBySequencer = false;

    std::unique_ptr<ExtensionBase> clone() const override
    { return std::make_unique<TSOOrderedStore>(*this); }
};
}
#endif
