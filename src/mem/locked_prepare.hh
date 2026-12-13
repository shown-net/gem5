// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_LOCKED_PREPARE_HH__
#define __MEM_LOCKED_PREPARE_HH__

#include <memory>

#include "base/extensible.hh"
#include "mem/request.hh"

namespace gem5
{

// Shared by one detached prepare and its own retranslated, ordered
// load. A credit allocation is evidence for a retired-source candidate.
// It conveys neither permission nor data and never controls timing.
struct LockedPrepareObservation :
    public Extension<Request, LockedPrepareObservation>
{
    explicit LockedPrepareObservation(Addr address) : physical(address) {}

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<LockedPrepareObservation>(*this);
    }

    const Addr physical;
    bool allocated = false;
};

} // namespace gem5
#endif
