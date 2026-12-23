// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_SERVICE_SLOT_HH__
#define __BASE_SML_SERVICE_SLOT_HH__

#include "base/sml/phase.hh"
#include "base/types.hh"

namespace gem5::sml
{

struct ServiceSlotTable
{
    struct Idle {};
    struct Busy {};
    struct Recovering {};
    struct Acquire {};
    struct Release {};
    struct Mature {};

    constexpr auto
    operator()() const
    {
        constexpr auto idle = dsl::state<Idle>;
        constexpr auto busy = dsl::state<Busy>;
        constexpr auto gap = dsl::state<Recovering>;
        return dsl::make_transition_table(
            *idle + dsl::event<Acquire> = busy,
             busy + dsl::event<Release> = gap,
              gap + dsl::event<Mature>  = idle
        );
    }
};

/**
 * A non-pipelined position with a reuse delay after service. The arbiter
 * supplies ticks and chooses the next client. Recovery is evaluated lazily
 * so a quiescent resource needs neither an event nor a per-cycle scan.
 */
class ServiceSlot : private PhaseMachine<ServiceSlotTable>
{
  private:
    Tick reuseAt = 0;

  public:
    [[nodiscard]] bool
    tryAcquire(Tick now)
    {
        if (is<Recovering>() && now >= reuseAt)
            advance<Mature>();
        return tryAdvance(Acquire{});
    }

    void
    release(Tick eligible)
    {
        advance<Release>();
        reuseAt = eligible;
    }

    // A busy slot needs an external completion, not a timed wakeup.
    Tick nextReady() const { return is<Busy>() ? MaxTick : reuseAt; }
};

} // namespace gem5::sml

#endif // __BASE_SML_SERVICE_SLOT_HH__
