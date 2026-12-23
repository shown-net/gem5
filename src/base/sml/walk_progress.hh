// SPDX-License-Identifier: BSD-3-Clause
#ifndef __BASE_SML_WALK_PROGRESS_HH__
#define __BASE_SML_WALK_PROGRESS_HH__

#include "base/sml/phase.hh"

namespace gem5::sml
{

struct WalkProgressTable
{
    struct Queued {};
    struct Following {};
    struct Serving {};
    struct Merge {};
    struct Separate {};
    struct Start {};
    struct Reply {};
    struct Cancel {};

    constexpr auto operator()() const
    {
        constexpr auto queued = dsl::state<Queued>;
        constexpr auto follower = dsl::state<Following>;
        constexpr auto active = dsl::state<Serving>;
        return dsl::make_transition_table(
            *queued + dsl::event<Merge> = follower,
           follower + dsl::event<Separate> = queued,
             queued + dsl::event<Start> = active,
             active + dsl::event<Reply> = dsl::X,
           follower + dsl::event<Reply> = dsl::X,
             queued + dsl::event<Cancel> = dsl::X,
           follower + dsl::event<Cancel> = dsl::X,
             active + dsl::event<Cancel> = dsl::X
        );
    }
};

// One per timing translation. Only the owner borrows a service slot.
// The owner waits for accepted packets before ending a cancelled walk.
class WalkProgress : private PhaseMachine<WalkProgressTable>
{
  public:
    bool queued() const { return is<Queued>(); }
    bool serving() const { return is<Serving>(); }
    void merge() { advance<Merge>(); }
    void separate() { advance<Separate>(); }
    void start() { advance<Start>(); }
    void reply() { advance<Reply>(); }
    void cancel() { advance<Cancel>(); }
};

} // namespace gem5::sml

#endif // __BASE_SML_WALK_PROGRESS_HH__
