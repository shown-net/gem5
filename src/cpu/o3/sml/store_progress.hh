// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_SML_STORE_PROGRESS_HH__
#define __CPU_O3_SML_STORE_PROGRESS_HH__

#include <algorithm>

#include "base/sml/phase.hh"

namespace gem5::o3
{

// A sealed group has already promised to free its slot. A partial write
// keeps that slot through publication, even after Ruby accepts the packet.
class NtWcBank
{
    static constexpr unsigned MaxPressureReleases = 2;
    unsigned occupied = 0;
    unsigned combining = 0;

    void
    release()
    {
        panic_if(occupied <= combining, "No sealed NT slot to release");
        --occupied;
    }

  public:
    unsigned used() const { return occupied; }
    void
    allocate(unsigned capacity)
    {
        panic_if(occupied >= capacity, "NT bank overcommitted");
        ++occupied;
        ++combining;
    }
    void
    seal()
    {
        panic_if(!combining, "No open NT slot to seal");
        --combining;
    }
    void
    admit(bool full)
    {
        if (full)
            release();
    }

    void
    reply(bool full)
    {
        if (!full)
            release();
    }

    unsigned
    toSeal(unsigned capacity, unsigned demand) const
    {
        const unsigned free = capacity - occupied;
        if (demand <= free)
            return 0;
        // Ready, retry and partial in-flight groups each promise one
        // slot. The limit applies only to starting pressure releases.
        const unsigned promised = occupied - combining;
        const auto needed = std::min(demand - free, MaxPressureReleases);
        return needed > promised ? std::min(combining, needed - promised) : 0;
    }
};

/**
 * Publication permission and TSO ownership belong to the SQ. Permission
 * arrives at retirement, or at non-speculative execution for SC/atomic.
 * A line-buffer transfer finishes this SQ entry immediately. A direct
 * store keeps its TSO reservation through any maintenance delay.
 */
struct StoreProgressTable
{
    struct Speculative {};
    struct Eligible {};
    struct Sending {};
    struct Published {};
    struct Permit {};
    struct Start {};
    struct Accept {};
    struct Finish {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto eligible = sm::state<Eligible>;
        constexpr auto sending = sm::state<Sending>;
        constexpr auto published = sm::state<Published>;
        return sm::make_transition_table(
            *sm::state<Speculative> + sm::event<Permit> = eligible,
                           eligible + sm::event<Start>  = sending,
                            sending + sm::event<Accept> = published,
                           eligible + sm::event<Finish> = sm::X,
                            sending + sm::event<Finish> = sm::X,
                          published + sm::event<Finish> = sm::X
        );
    }
};

class StoreProgress : private sml::PhaseMachine<StoreProgressTable>
{
  public:
    bool authorized() const { return !is<Speculative>(); }
    bool eligible() const { return is<Eligible>(); }
    bool started() const { return authorized() && !eligible(); }
    bool completed() const { return finished(); }

    void permit() { advance<Permit>(); }
    void start() { advance<Start>(); }
    void accept() { advance<Accept>(); }

    // Exactly one accepted direct store releases a TSO reservation.
    bool
    finish()
    {
        const bool release = is<Published>();
        advance<Finish>();
        return release;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_STORE_PROGRESS_HH__
