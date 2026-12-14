// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_RECOVERY_HH__
#define __CPU_O3_SML_RECOVERY_HH__

#include <boost/sml.hpp>
#include <cstdint>
#include <deque>
#include <queue>

#include "base/logging.hh"

namespace gem5::o3
{

// Each thread owns a pending register release. A later redirect inherits
// the held references, superseding the old release notification. Only an
// actual IEW acknowledgement can enable reuse.
template<class Port>
struct RecoveryTable
{
    struct Idle {};
    struct Waiting {};
    struct Confirmed {};
    struct Allocating {};
    struct Start { uint64_t epoch; };
    struct Observed { uint64_t epoch; };
    struct Reclaim {};
    struct Grant {};
    struct Clear {};

    auto operator()() const
    {
        namespace sm = boost::sml;
        using sm::operator,;
        auto subscribe = [](const Start &s, Port &p) { p.expected = s.epoch; };
        auto unsubscribe = [](Port &p) { p.expected = 0; };
        auto reached = [](const Observed &ack, Port &p) {
            return ack.epoch >= p.expected;
        };
        auto release = sm::make_action<Port &>([](auto &p) { p.release(); });
        constexpr auto idle = sm::state<Idle>;
        constexpr auto wait = sm::state<Waiting>;
        constexpr auto confirmed = sm::state<Confirmed>;
        constexpr auto allocating = sm::state<Allocating>;
        return sm::make_transition_table(
             *idle + sm::event<Start> = wait,
              wait + sm::event<Start> / sm::clear_defer = wait,
        allocating + sm::event<Start> = wait,
              wait + sm::on_entry<Start> / (subscribe, sm::process(Reclaim{})),
              wait + sm::on_exit<sm::_> / unsubscribe,
              wait + sm::event<Reclaim> / sm::defer,
              wait + sm::event<Observed> [reached] = confirmed,
         confirmed + sm::event<Reclaim> / release = allocating,
        allocating + sm::event<Grant> = idle,
        sm::state<sm::_> + sm::event<Clear> / sm::clear_defer = idle
        );
    }
};

template<class Port>
class RecoveryControl
{
    using Table = RecoveryTable<Port>;
    boost::sml::sm<Table, boost::sml::process_queue<std::queue>,
        boost::sml::defer_queue<std::deque>> machine;
    uint64_t latest = 0;

  public:
    explicit RecoveryControl(Port &port) : machine(port) {}
    bool active() const { return !machine.is(boost::sml::state<typename Table::Idle>); }
    bool waiting() const { return machine.is(boost::sml::state<typename Table::Waiting>); }

    void start(uint64_t epoch)
    {
        panic_if(!epoch, "Redirect without an epoch");
        machine.process_event(typename Table::Start{epoch});
    }
    void record(uint64_t epoch)
    {
        if (epoch > latest)
            latest = epoch;
    }
    bool canAllocate()
    {
        if (waiting())
            machine.process_event(typename Table::Observed{latest});
        return !waiting();
    }
    void granted()
    {
        panic_if(!machine.process_event(typename Table::Grant{}),
                 "Register allocation preceded redirect confirmation");
    }
    void clear()
    {
        machine.process_event(typename Table::Clear{});
        latest = 0;
    }
};

} // namespace gem5::o3
#endif
