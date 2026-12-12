// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_SML_STORE_PROGRESS_HH__
#define __CPU_O3_SML_STORE_PROGRESS_HH__

#include "base/sml/machine.hh"

namespace gem5::o3
{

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

    auto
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

class StoreProgress : private sml::Machine<StoreProgressTable>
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
