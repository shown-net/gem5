// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_CORE_EDGE_HH__
#define __CPU_O3_SML_CORE_EDGE_HH__

#include <boost/sml.hpp>
#include <tuple>

namespace gem5::o3
{

// One external event, one return to Idle. Dependencies belong to the
// receiving core. No stage can re-enter selection from a response handler.
struct ClockEdge {};

template<class Core>
struct CoreEdge
{
    struct Idle {};
    struct Supply {};
    struct Allocate {};
    struct Memory {};
    struct Dispatch {};
    struct Execute {};
    struct Publish {};
    struct Select {};
    struct Validate {};
    struct Retire {};
    struct Settle {};
    struct Schedule {};

    // Optional phases always have a fall-through row, including when
    // no internal deadline exists and the core waits for a response.
    template<class From, class To, class Guard, class Action>
    static auto phase(Guard guard, Action action)
    {
        using namespace boost::sml;
        return std::tuple{state<From> [guard] / action = state<To>,
                          state<From> = state<To>};
    }

    auto operator()() const
    {
        using namespace boost::sml;
        auto memory = [](Core &c) { c.memory(); };
        auto due = [](Core &c) { return c.executionDue(); };
        auto deliver = [](Core &c) { c.deliver(); };
        auto dispatch = [](Core &c) { c.dispatch(); };
        auto active = [](Core &c) { return c.canExecute(); };
        auto ready = [](Core &c) { return c.canSelect(); };
        auto work = [](Core &c) { return c.hasExecution(); };
        auto timed = [](Core &c) { return c.timed(); };
        auto rows = std::tuple_cat(
            std::tuple{
                *state<Idle> + event<ClockEdge> /
                    [](Core &c) { c.begin(); } = state<Supply>,
                state<Supply> /
                    [](Core &c) { c.supply(); } = state<Allocate>,
                state<Allocate> /
                    [](Core &c) { c.allocate(); } = state<Memory>,
                state<Memory> /
                    (memory, eval [due] / deliver, dispatch) = state<Dispatch>,
                state<Dispatch> [active] = state<Execute>,
                state<Dispatch> = state<Validate>},
            phase<Execute, Publish>(work, [](Core &c) { c.execute(); }),
            std::tuple{
                state<Publish> /
                    [](Core &c) { c.publish(); } = state<Select>,
                state<Select> [ready] /
                    [](Core &c) { c.select(); } = state<Validate>,
                state<Select> /
                    [](Core &c) { c.noIssue(); } = state<Validate>,
                state<Validate> /
                    [](Core &c) { c.validate(); } = state<Retire>,
                state<Retire> /
                    [](Core &c) { c.retire(); } = state<Settle>,
                state<Settle> /
                    [](Core &c) { c.settle(); } = state<Schedule>},
            phase<Schedule, Idle>(timed, [](Core &c) { c.arm(); }));
        return std::apply([](auto... row) {
            return make_transition_table(row...);
        }, rows);
    }
};

} // namespace gem5::o3
#endif
