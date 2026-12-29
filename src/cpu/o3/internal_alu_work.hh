// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_INTERNAL_ALU_WORK_HH__
#define __CPU_O3_INTERNAL_ALU_WORK_HH__

#include "base/types.hh"

#include "base/logging.hh"

namespace gem5::o3
{

// Timestamp reads and string setup use the same integer ports as
// ordinary instructions. A denial delays completion past the nominal
// latency. The IQ discards unfinished work on a squash.
class InternalAluWork
{
    unsigned remaining;

  public:
    const unsigned width;
    explicit InternalAluWork(unsigned actions, unsigned lanes = 1)
        : remaining(actions), width(lanes) {}
    bool needsPort() const { return remaining != 0; }
    // A descending string's startup has a direction-control action
    // per pair of ordinary setup actions. A denied grant leaves this
    // cursor in place, including when several lanes issue together.
    uint16_t descendingPorts() const
    {
        return remaining % 3 == 0 ? 1u << 6 :
            (1u << 0) | (1u << 1) | (1u << 5) | (1u << 11);
    }
    void
    grant()
    {
        panic_if(!remaining, "Internal work granted twice");
        --remaining;
    }

    bool ready(Tick now, Tick deadline) const
    {
        return !remaining && now >= deadline;
    }
};

} // namespace gem5::o3
#endif
