// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_RECOVERY_HH__
#define __CPU_O3_SML_RECOVERY_HH__

#include <algorithm>
#include <cstdint>

#include "base/sml/machine.hh"

namespace gem5::o3
{

// IEW acknowledgement releases wrong-path registers once. Allocation
// also needs the restored rename map. The two waits overlap. A newer
// redirect inherits any registers still held and replaces both cutoffs.
struct RecoveryTable
{
    struct Idle {};
    struct Waiting {};
    struct Restoring {};
    struct Allocating {};
    struct Start {};
    struct Observed { uint64_t latest, required; };
    struct Reached
    {
        bool operator()(const Observed &ack) const
        {
            return ack.latest >= ack.required;
        }
    };
    struct Visible {};
    struct Grant {};
    struct Clear {};

    auto operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto idle = sm::state<Idle>;
        constexpr auto wait = sm::state<Waiting>;
        constexpr auto restore = sm::state<Restoring>;
        constexpr auto allocating = sm::state<Allocating>;
        return sm::make_transition_table(
             *idle + sm::event<Start> = wait,
              wait + sm::event<Start> = wait,
           restore + sm::event<Start> = wait,
        allocating + sm::event<Start> = wait,
              wait + sm::event<Observed> [Reached{}] = restore,
           restore + sm::event<Visible> = allocating,
        allocating + sm::event<Grant> = idle,
        sm::state<sm::_> + sm::event<Clear> = idle
        );
    }
};

class RecoveryControl : private sml::Machine<RecoveryTable>
{
    uint64_t latest = 0;
    uint64_t required = 0;
    uint64_t visible = 0;

  public:
    bool active() const { return !is<Idle>(); }
    bool waiting() const { return is<Waiting>(); }
    bool restoring() const { return is<Restoring>(); }
    uint64_t readyAt() const { return visible; }

    void start(uint64_t epoch, uint64_t map_visible)
    {
        panic_if(!epoch, "Redirect without an epoch");
        advance<Start>();
        required = epoch;
        visible = map_visible;
    }
    void record(uint64_t epoch) { latest = std::max(latest, epoch); }

    // Only the first matching observation at Rename releases registers.
    [[nodiscard]] bool observe(uint64_t now)
    {
        const bool release =
            waiting() && tryAdvance(Observed{latest, required});
        if (restoring() && now >= visible)
            advance<Visible>();
        return release;
    }
    void granted() { advance<Grant>(); }
    void clear()
    {
        advance<Clear>();
        latest = required = visible = 0;
    }
};

} // namespace gem5::o3
#endif
