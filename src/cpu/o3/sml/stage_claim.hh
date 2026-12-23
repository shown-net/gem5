// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_STAGE_CLAIM_HH__
#define __CPU_O3_SML_STAGE_CLAIM_HH__

#include <cassert>
#include <cstddef>
#include <utility>
#include <vector>

#include "base/sml/phase.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

// Admission and arrival are different edges. A squash can withdraw only
// an in-flight reservation. The stage releases resident work explicitly,
// including the IQ's suspension and later re-admission of a replay.
struct StageClaimTable
{
    struct Vacant {};
    struct Reserved {};
    struct Resident {};
    struct Reserve {};
    struct Arrive {};
    struct Withdraw {};
    struct Release {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto vacant = sm::state<Vacant>;
        constexpr auto reserved = sm::state<Reserved>;
        constexpr auto resident = sm::state<Resident>;
        return sm::make_transition_table(
            *vacant   + sm::event<Reserve>  = reserved,
             reserved + sm::event<Arrive>   = resident,
             reserved + sm::event<Withdraw> = vacant,
             resident + sm::event<Release>  = vacant
        );
    }
};

/** Each stage owns its own claim. Freeze the charge at admission, even if
 * a later Rename visit revises the instruction's provisional demand. */
class StageClaim : private sml::PhaseMachine<StageClaimTable>
{
    template<class Ptr> friend class PendingClaims;
    unsigned position = 0;
    unsigned charge = 0;

  public:
    bool reserved() const { return is<Reserved>(); }
    bool resident() const { return is<Resident>(); }
    bool held() const { return !is<Vacant>(); }
    unsigned slots() const { return charge; }

    void release() { advance<Release>(); }

    // A compound operation releases one physical slot per action.
    unsigned
    releaseOne()
    {
        assert(resident() && charge);
        return --charge;
    }
};

/** Only members in transit need a squash index. Arrival and withdrawal
 * unlink in constant time. Enumeration order has no timing significance:
 * the owner checks the complete suffix before the next admission.
 */
template<class Ptr>
class PendingClaims
{
    struct Entry
    {
        Ptr inst;
        StageClaim *claim;
    };
    std::vector<Entry> pending;

    void
    unlink(StageClaim &claim)
    {
        const auto i = claim.position;
        assert(i < pending.size() && pending[i].claim == &claim);
        if (i + 1 != pending.size()) {
            pending[i] = std::move(pending.back());
            pending[i].claim->position = i;
        }
        pending.pop_back();
    }

  public:
    bool empty() const { return pending.empty(); }

    void
    reserve(const Ptr &inst, StageClaim &claim, unsigned slots)
    {
        claim.advance<StageClaimTable::Reserve>();
        claim.position = pending.size();
        claim.charge = slots;
        pending.push_back({inst, &claim});
    }

    void
    arrive(StageClaim &claim)
    {
        claim.advance<StageClaimTable::Arrive>();
        unlink(claim);
    }

    void
    withdraw(StageClaim &claim)
    {
        claim.advance<StageClaimTable::Withdraw>();
        unlink(claim);
    }

    template<class Cancel>
    void
    cancelAfter(ThreadID tid, InstSeqNum through, Cancel cancel)
    {
        for (size_t i = pending.size(); i != 0; --i) {
            const auto &inst = pending[i - 1].inst;
            if (inst->threadNumber == tid && inst->seqNum > through) {
                // Keep the argument valid while cancel unlinks its entry.
                Ptr member = inst;
                [[maybe_unused]] const auto count = pending.size();
                cancel(member);
                assert(pending.size() + 1 == count);
            }
        }
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_STAGE_CLAIM_HH__
