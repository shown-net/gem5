// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_SML_FETCH_PATH_HH__
#define __CPU_O3_SML_FETCH_PATH_HH__

#include "base/sml/phase.hh"

namespace gem5::o3
{

// A locked queue may finish its current target. Revocation blocks even
// that target until the owning BAC has repaired the speculative path.
struct FetchPathTable
{
    struct Open {};
    struct HeadOnly {};
    struct Revoked {};
    struct Lock {};
    struct Revoke {};
    struct Restart {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto open = sm::state<Open>;
        constexpr auto any = sm::state<sm::_>;
        return sm::make_transition_table(
            *open + sm::event<Lock>    = sm::state<HeadOnly>,
              any + sm::event<Revoke>  = sm::state<Revoked>,
              any + sm::event<Restart> = open
        );
    }
};

class FetchPath : private sml::PhaseMachine<FetchPathTable>
{
  public:
    void restart() { advance<Restart>(); }
    void revoke() { advance<Revoke>(); }
    bool lock() { return tryAdvance(Lock{}); }

    bool ready() const { return !is<Revoked>(); }
    bool locked() const { return is<HeadOnly>(); }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_FETCH_PATH_HH__
