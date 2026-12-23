// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_SERVICE_WAIT_HH__
#define __BASE_SML_SERVICE_WAIT_HH__

#include "base/sml/phase.hh"

namespace gem5::sml
{

/**
 * One outstanding wait. The owner retains the request, dependency versions,
 * candidate queue and timing. Notifications can change eligibility but never
 * consume a port. Only an accepted service may trigger Granted.
 */
struct ServiceWaitTable
{
    struct Waiting {};
    struct Contending {};
    struct StillBlocked {};
    struct Resumed {};
    struct MustIssue {};
    struct Invalidated {};
    struct Granted {};
    struct Cancel {};

    constexpr auto
    operator()() const
    {
        namespace sm = dsl;
        constexpr auto wait = sm::state<Waiting>;
        constexpr auto ready = sm::state<Contending>;
        return sm::make_transition_table(
            *wait + sm::event<StillBlocked>,
             wait + sm::event<Resumed>     = sm::X,
             wait + sm::event<MustIssue>   = ready,
            ready + sm::event<Invalidated> = wait,
            ready + sm::event<Granted>     = sm::X,
             wait + sm::event<Cancel>      = sm::X,
            ready + sm::event<Cancel>      = sm::X
        );
    }
};

class ServiceWait : private PhaseMachine<ServiceWaitTable>
{
  public:
    bool waiting() const { return is<Waiting>(); }
    bool contending() const { return is<Contending>(); }
    bool done() const { return finished(); }

    void stillBlocked() { advance<StillBlocked>(); }
    void resumed() { advance<Resumed>(); }
    void mustIssue() { advance<MustIssue>(); }
    void invalidated() { advance<Invalidated>(); }
    void granted() { advance<Granted>(); }
    void cancel() { advance<Cancel>(); }
};

} // namespace gem5::sml

#endif // __BASE_SML_SERVICE_WAIT_HH__
