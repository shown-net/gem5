// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_JOIN_HH__
#define __BASE_SML_JOIN_HH__

#include "base/sml/phase.hh"

namespace gem5::sml
{

/**
 * Two independent prerequisites can arrive in either order. Repeated
 * notifications never offer the same work twice. The owning component
 * stores the address and data, or the list of remaining barriers.
 */
template<class Left, class Right>
struct JoinTable
{
    struct Empty {};

    constexpr auto
    operator()() const
    {
        namespace sm = dsl;
        constexpr auto empty = sm::state<Empty>;
        constexpr auto left = sm::state<Left>;
        constexpr auto right = sm::state<Right>;
        return sm::make_transition_table(
            *empty + sm::event<Left>  = left,
             empty + sm::event<Right> = right,
              left + sm::event<Right> = sm::X,
             right + sm::event<Left>  = sm::X
        );
    }
};

template<class Left, class Right>
class Join : private PhaseMachine<JoinTable<Left, Right>>
{
  public:
    bool ready() const { return this->finished(); }

    template<class Input>
    bool
    has() const
    {
        return this->template is<Input>() || ready();
    }

    template<class Input>
    bool
    arrive(Input input)
    {
        return this->tryAdvance(input) && ready();
    }
};

} // namespace gem5::sml

#endif // __BASE_SML_JOIN_HH__
