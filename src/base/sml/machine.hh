// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_MACHINE_HH__
#define __BASE_SML_MACHINE_HH__

#include <boost/sml.hpp>
#include <type_traits>

#include "base/logging.hh"

namespace gem5::sml
{

namespace dsl = ::boost::sml;

/**
 * Synchronous, per-owner state. Tables describe transitions only. Time,
 * arbitration and the lifetime of requests stay with the gem5 component.
 * The default SML switch dispatch needs no queue, lock or shared instance.
 *
 * Keep the interface protected. The owner exposes operations such as grant()
 * or cancel(), not a way to inject an arbitrary event into the pipeline.
 */
template<class Table, class State = dsl::sm<Table>>
class Machine : protected Table
{
  private:
    static_assert(std::is_empty_v<Table>,
                  "Keep timing data and resource ownership outside the SML table");
    State state;

  protected:
    template<class Phase>
    bool is() const { return state.is(dsl::state<Phase>); }

    bool finished() const { return state.is(dsl::X); }

    // Use only when a repeated or ineligible notification is expected.
    template<class Event>
    [[nodiscard]] bool
    tryAdvance(const Event &event)
    {
        return state.process_event(event);
    }

    // Required transitions must still execute and be checked in gem5.fast.
    template<class Event>
    void
    advance(const Event &event = {})
    {
        panic_if(!tryAdvance(event), "Invalid SML transition in %s",
                 __PRETTY_FUNCTION__);
    }
};

} // namespace gem5::sml

#endif // __BASE_SML_MACHINE_HH__
