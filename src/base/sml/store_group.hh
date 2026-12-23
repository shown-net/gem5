// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_STORE_GROUP_HH__
#define __BASE_SML_STORE_GROUP_HH__

#include "base/sml/phase.hh"

namespace gem5::sml
{

// A committed group never translates, squashes or changes its identity.
// The LSQ owns byte provenance, resource counts and scheduling.
struct StoreGroupTable
{
    struct Fresh {};
    struct Combining {};
    struct Ready {};
    struct Retry {};
    struct InFlight {};

    struct Ordinary {};
    struct OpenLine {};
    struct SealLine {};
    struct Reject {};
    struct Sent {};
    struct Received {};

    constexpr auto
    operator()() const
    {
        using namespace dsl;
        return make_transition_table(
            *state<Fresh>     + event<Ordinary> = state<Ready>,
             state<Fresh>     + event<OpenLine> = state<Combining>,
             state<Combining> + event<SealLine> = state<Ready>,
             state<Ready>     + event<Reject>   = state<Retry>,
             state<Retry>     + event<Reject>,
             state<Ready>     + event<Sent>     = state<InFlight>,
             state<Retry>     + event<Sent>     = state<InFlight>,
             state<InFlight>  + event<Received> = X
        );
    }
};

class StoreGroup : private PhaseMachine<StoreGroupTable>
{
  public:
    void ordinary() { advance<Ordinary>(); }
    void openLine() { advance<OpenLine>(); }
    void sealLine() { advance<SealLine>(); }
    void reject() { advance<Reject>(); }
    void sent() { advance<Sent>(); }
    void received() { advance<Received>(); }

    bool combining() const { return is<Combining>(); }
    bool maySend() const { return is<Ready>() || is<Retry>(); }
    bool issued() const { return is<InFlight>(); }
    bool returned() const { return finished(); }
};

} // namespace gem5::sml

#endif // __BASE_SML_STORE_GROUP_HH__
