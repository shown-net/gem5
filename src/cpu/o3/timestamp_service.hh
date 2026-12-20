// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_TIMESTAMP_SERVICE_HH__
#define __CPU_O3_TIMESTAMP_SERVICE_HH__

#include "base/types.hh"

#include "base/logging.hh"

namespace gem5::o3
{

// The non-speculative read remains at the ROB head until both the clock
// service and its internal integer work have completed. The IQ owns the
// original instruction and grants ports. No synthetic register writes or
// separate retirement events are needed for the internal work.
class TimestampService
{
    // 21 execution actions measured per sample, six functional members.
    unsigned remaining = 15;

  public:
    bool needsPort() const { return remaining != 0; }
    void
    grant()
    {
        panic_if(!remaining, "RDTSCP internal work granted twice");
        --remaining;
    }

    bool ready(Tick now, Tick deadline) const
    {
        return !remaining && now >= deadline;
    }
};

} // namespace gem5::o3
#endif
