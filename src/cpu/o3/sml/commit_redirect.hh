// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_COMMIT_REDIRECT_HH__
#define __CPU_O3_SML_COMMIT_REDIRECT_HH__

#include "base/sml/phase.hh"

namespace gem5::o3
{

// A thread-context write is immediately eligible. An accepted trap must
// wait for its own event, even when the ROB happens to be empty. Commit
// alone consumes these requests and arbitrates them against squash-after,
// branch resolution and speculative front-end corrections.
struct CommitRedirectTable
{
    struct Idle {};
    struct Delay {};
    struct TrapReady {};
    struct ContextReady {};
    struct Arm {};
    struct Expire {};
    struct WriteContext {};
    struct Apply {};
    struct Clear {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto idle = sm::state<Idle>;
        constexpr auto delay = sm::state<Delay>;
        constexpr auto trap = sm::state<TrapReady>;
        constexpr auto context = sm::state<ContextReady>;
        return sm::make_transition_table(
                    *idle + sm::event<Arm>          = delay,
                    delay + sm::event<Expire>       = trap,
                     idle + sm::event<WriteContext> = context,
                  context + sm::event<WriteContext>,
                  context + sm::event<Apply>        = idle,
                     trap + sm::event<Apply>        = idle,
         sm::state<sm::_> + sm::event<Clear>        = idle
        );
    }
};

class CommitRedirect : private sml::PhaseMachine<CommitRedirectTable>
{
  public:
    enum class Cause { None, Trap, Context };

    void arm() { advance<Arm>(); }
    void expire() { advance<Expire>(); }
    void writeContext() { advance<WriteContext>(); }

    bool pending() const { return !is<Idle>(); }
    void clear() { advance<Clear>(); }

    Cause
    consume()
    {
        if (!pending() || is<Delay>())
            return Cause::None;
        const auto cause = is<TrapReady>() ? Cause::Trap : Cause::Context;
        advance<Apply>();
        return cause;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_COMMIT_REDIRECT_HH__
