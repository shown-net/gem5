// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_RENAME_VALUE_HH__
#define __CPU_O3_SML_RENAME_VALUE_HH__

#include <cstdint>

#include "base/sml/phase.hh"

namespace gem5::o3
{

// A signed field includes its negative extreme. Test the encoded operand
// before negating SUB, and the resulting displacement after combining.
// A first displacement has its own encoding and needs no merge.
constexpr bool
fitsSignedOffset(int64_t displacement, int64_t limit)
{
    return displacement >= -limit && displacement < limit;
}

constexpr bool
canMergeOffset(int64_t previous, int64_t next, int64_t limit)
{
    return !previous || !limit || fitsSignedOffset(next, limit);
}

// Rename may compute a new physical value immediately, or wait for the
// producer without charging a second execution service. Admission can
// stall. Only the provisional choice can be revised at the next attempt.
// A queued value must not be evaluated recursively or offered twice.
struct RenameValueTable
{
    struct Ordinary {};
    struct AtRename {};
    struct Deferred {};
    struct Queued {};
    struct Published {};
    // The projected integer destination and the port-served flags
    // belong to the same instruction. Only the former is ready early.
    struct OffsetWaiting {};
    struct OffsetQueued {};
    struct FlagsOnly {};
    struct Split {};
    struct Compute {};
    struct Wait {};
    struct Reconsider {};
    struct Wake {};
    struct Publish {};
    struct Cancel {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto ordinary = sm::state<Ordinary>;
        constexpr auto direct = sm::state<AtRename>;
        constexpr auto deferred = sm::state<Deferred>;
        constexpr auto queued = sm::state<Queued>;
        constexpr auto published = sm::state<Published>;
        constexpr auto offset = sm::state<OffsetWaiting>;
        constexpr auto queuedOffset = sm::state<OffsetQueued>;
        constexpr auto flags = sm::state<FlagsOnly>;
        return sm::make_transition_table(
            *ordinary + sm::event<Compute>   = direct,
             ordinary + sm::event<Wait>      = deferred,
             ordinary + sm::event<Split>     = offset,
               direct + sm::event<Reconsider> = ordinary,
             deferred + sm::event<Reconsider> = ordinary,
               offset + sm::event<Reconsider> = ordinary,
             deferred + sm::event<Wake>       = queued,
               offset + sm::event<Wake>       = queuedOffset,
               direct + sm::event<Publish>    = published,
               queued + sm::event<Publish>    = published,
         queuedOffset + sm::event<Publish>    = flags,
               offset + sm::event<Cancel>     = sm::X,
         queuedOffset + sm::event<Cancel>     = sm::X,
                flags + sm::event<Cancel>     = sm::X,
               direct + sm::event<Cancel>     = sm::X,
             deferred + sm::event<Cancel>     = sm::X,
               queued + sm::event<Cancel>     = sm::X
        );
    }
};

class RenameValue : private sml::PhaseMachine<RenameValueTable>
{
  public:
    bool active() const { return !is<Ordinary>(); }
    bool direct() const { return is<AtRename>(); }
    bool deferred() const { return is<Deferred>(); }
    bool published() const { return is<Published>(); }
    bool cancelled() const { return finished(); }
    bool offsetWaiting() const { return is<OffsetWaiting>(); }
    bool offsetQueued() const { return is<OffsetQueued>(); }
    bool flagsOnly() const { return is<FlagsOnly>(); }

    bool bypassesIQ() const
    {
        return direct() || deferred() || is<Queued>() || published();
    }

    void split()
    {
        if (active())
            advance<Reconsider>();
        advance<Split>();
    }

    void
    select(bool eligible, bool ready)
    {
        if (active())
            advance<Reconsider>();
        if (!eligible)
            return;
        if (ready)
            advance<Compute>();
        else
            advance<Wait>();
    }

    void wake() { advance<Wake>(); }
    void publish() { advance<Publish>(); }

    void
    squash()
    {
        if (active() && !published() && !cancelled())
            advance<Cancel>();
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_RENAME_VALUE_HH__
