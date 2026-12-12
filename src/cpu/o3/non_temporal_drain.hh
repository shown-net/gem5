// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_NON_TEMPORAL_DRAIN_HH__
#define __CPU_O3_NON_TEMPORAL_DRAIN_HH__

#include <algorithm>
#include <cstdint>

#include "base/bitfield.hh"
#include "base/sml/service_slot.hh"

namespace gem5::o3
{

/**
 * Timing for adjacent, committed MOVNTI writes to 64-byte WB lines.
 * Only the newest run can still gain coverage. Sealed runs overlap,
 * so a store fence needs only their latest eligibility tick. Data,
 * faults and ordered visibility remain in the regular SQ/Ruby path.
 */
class NonTemporalDrain
{
    sml::ServiceSlot input;
    Addr line = 0;
    uint64_t covered = 0;
    Tick partialUntil = 0;
    Tick sealedUntil = 0;

  public:
    enum class Result { Blocked, Opened, Combined, Full };

    Tick
    seal()
    {
        if (covered) {
            sealedUntil = std::max(sealedUntil, partialUntil);
            covered = 0;
        }
        return sealedUntil;
    }

    Result
    write(Addr address, unsigned bytes, Tick now, Tick interval,
          Tick partial, Tick full)
    {
        const Addr base = address & ~Addr(63);
        const unsigned offset = address - base;
        panic_if(!bytes || bytes > 8 || offset + bytes > 64,
                 "Invalid scalar streaming store");
        const bool reuse = covered && base == line && now < partialUntil;
        if (!reuse) {
            if (!input.tryAcquire(now))
                return Result::Blocked;
            input.release(now + interval);
            seal();
            line = base;
        }
        covered |= mask(bytes) << offset;
        if (covered == UINT64_MAX) {
            // The last byte changes the class of this run. Its provisional
            // partial deadline must not survive into the full-line drain.
            sealedUntil = std::max(sealedUntil, now + full);
            covered = 0;
            return Result::Full;
        }
        partialUntil = now + partial;
        return reuse ? Result::Combined : Result::Opened;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_NON_TEMPORAL_DRAIN_HH__
