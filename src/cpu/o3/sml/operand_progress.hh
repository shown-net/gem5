// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_OPERAND_PROGRESS_HH__
#define __CPU_O3_SML_OPERAND_PROGRESS_HH__

#include "base/sml/machine.hh"

namespace gem5::o3
{

// A successful grant is distinct from the read it authorizes. A producer
// hint may bypass the normal offer, but it may do so only once. A later
// miss must compete again using the real dependencies. Partial named
// actions keep already latched inputs and effects in the action itself.
struct OperandProgressTable
{
    struct Fresh {};
    struct Waiting {};
    struct Candidate {};
    struct Reading {};
    struct Latched {};
    struct Predict {};
    struct Offer {};
    struct Invalidate {};
    struct Grant {};
    struct Miss {};
    struct Capture {};
    struct Cancel {};

    auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto fresh = sm::state<Fresh>;
        constexpr auto wait = sm::state<Waiting>;
        constexpr auto candidate = sm::state<Candidate>;
        constexpr auto read = sm::state<Reading>;
        constexpr auto latched = sm::state<Latched>;
        return sm::make_transition_table(
               *fresh + sm::event<Predict>    = read,
                fresh + sm::event<Offer>      = candidate,
                 wait + sm::event<Offer>      = candidate,
            candidate + sm::event<Invalidate> = wait,
            candidate + sm::event<Grant>      = read,
                 read + sm::event<Miss>       = wait,
                 read + sm::event<Capture>    = latched,
                fresh + sm::event<Cancel>     = sm::X,
                 wait + sm::event<Cancel>     = sm::X,
            candidate + sm::event<Cancel>     = sm::X,
                 read + sm::event<Cancel>     = sm::X,
              latched + sm::event<Cancel>     = sm::X
        );
    }
};

class OperandProgress : private sml::Machine<OperandProgressTable>
{
  public:
    bool fresh() const { return is<Fresh>(); }
    bool waiting() const { return is<Waiting>(); }
    bool candidate() const { return is<Candidate>(); }
    bool reading() const { return is<Reading>(); }
    bool latched() const { return is<Latched>(); }
    bool cancelled() const { return finished(); }

    // One decision immediately before insertion in the ready heap.
    // Ordinary dispatch stays Fresh until a prediction or a missed read.
    bool
    admit(bool timed)
    {
        if (!fresh() && !waiting())
            return false;
        if (timed || waiting())
            offer();
        return true;
    }

    void predict() { advance<Predict>(); }
    void offer() { advance<Offer>(); }
    void invalidate() { advance<Invalidate>(); }
    void grant() { advance<Grant>(); }
    void miss() { advance<Miss>(); }
    void capture() { advance<Capture>(); }
    void cancel() { advance<Cancel>(); }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_OPERAND_PROGRESS_HH__
