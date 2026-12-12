// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_TIMESTAMP_SERVICE_HH__
#define __CPU_O3_SML_TIMESTAMP_SERVICE_HH__

#include "base/sml/join.hh"

namespace gem5::o3
{

// The non-speculative read remains at the ROB head until both the clock
// service and its internal integer work have completed. The IQ owns the
// original instruction and grants ports. No synthetic register writes or
// separate retirement events are needed for the internal work.
class TimestampService
{
  private:
    struct Elapsed {};
    struct Executed {};
    sml::Join<Elapsed, Executed> completion;
    // 21 execution actions measured per sample, six functional members.
    unsigned remaining = 15;

  public:
    bool needsPort() const { return remaining != 0; }
    void
    grant()
    {
        panic_if(!remaining, "RDTSCP internal work granted twice");
        if (--remaining == 0)
            completion.arrive(Executed{});
    }

    bool
    ready(bool elapsed)
    {
        if (elapsed && !completion.has<Elapsed>())
            completion.arrive(Elapsed{});
        return completion.ready();
    }
};

} // namespace gem5::o3
#endif
