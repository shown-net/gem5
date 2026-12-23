// SPDX-License-Identifier: BSD-3-Clause
#ifndef __BASE_SML_PHASE_HH__
#define __BASE_SML_PHASE_HH__

#include <array>
#include <cstdint>
#include <type_traits>

#include "base/sml/machine.hh"

namespace gem5::sml
{

// For high-cardinality owners with one flat, data-free phase. Ask SML
// itself to execute each possible input at compile time. A row contains
// one byte per source phase. The owner stores only its current index.
// Never construct a shared mutable machine or depend on SML's state IDs.
template<class Table>
class Phase
{
    using Model = dsl::sm<Table, dsl::testing>;
    using Index = uint8_t;
    static constexpr Index Rejected = 255;

    template<template<class...> class List, class... Edges, class... Nested>
    static consteval bool
    plain(List<Edges...>, List<Nested...>)
    {
        return sizeof...(Nested) == 0 &&
               ((std::is_same_v<typename Edges::guard, dsl::front::always> &&
                 std::is_same_v<typename Edges::action, dsl::front::none> &&
                 std::is_empty_v<typename Edges::event>) && ...) &&
               (0 + ... + Edges::initial) == 1;
    }

    static_assert(plain(typename Model::transitions{},
                        typename Model::state_machines{}),
                  "Use Machine for nesting, guards, actions or event data");

    template<template<class...> class List, class... States>
    static consteval Index
    index(const Model &model, List<States...>)
    {
        static_assert(sizeof...(States) <= Rejected);
        const bool active[] = {model.is(dsl::state<States>)...};
        for (unsigned i = 0; i < sizeof...(States); ++i)
            if (active[i])
                return i;
        throw "Unknown SML phase";
    }

    static constexpr typename Model::states states{};

    template<class State>
    static consteval Model
    at()
    {
        Model model;
        model.set_current_states(dsl::state<State>);
        return model;
    }

    template<class Event, class State>
    static consteval Index
    step()
    {
        auto model = at<State>();
        return model.process_event(Event{}) ? index(model, states) : Rejected;
    }

    template<class Event, template<class...> class List, class... States>
    static consteval auto
    row(List<States...>)
    {
        return std::array{step<Event, States>()...};
    }

    Index current = index(Model{}, states);

  public:
    template<class State>
    bool is(State) const
    {
        return current == index(at<typename State::type>(), states);
    }

    template<class Event>
    bool process_event(const Event &)
    {
        static_assert(std::is_empty_v<Event>);
        static constexpr auto targets = row<Event>(states);
        const auto next = targets[current];
        if (next == Rejected)
            return false;
        current = next;
        return true;
    }
};

template<class Table>
using PhaseMachine = Machine<Table, Phase<Table>>;

} // namespace gem5::sml

#endif // __BASE_SML_PHASE_HH__
