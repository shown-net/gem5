// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_TIMESTAMP_SERVICE_HH__
#define __CPU_O3_TIMESTAMP_SERVICE_HH__

#include "base/types.hh"

#include "base/logging.hh"

namespace gem5::o3
{

// The IQ grants the internal integer work against actual ALU ports. An
// ordered read checks it at the ROB head, a speculative one at its result
// event. Neither path can publish its value before both conditions hold.
class TimestampService
{
    unsigned remaining;

  public:
    explicit TimestampService(unsigned actions) : remaining(actions) {}
    bool needsPort() const { return remaining != 0; }
    void
    grant()
    {
        panic_if(!remaining, "Timestamp internal work granted twice");
        --remaining;
    }

    bool ready(Tick now, Tick deadline) const
    {
        return !remaining && now >= deadline;
    }
};

} // namespace gem5::o3
#endif
