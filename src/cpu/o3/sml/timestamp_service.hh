// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_TIMESTAMP_SERVICE_HH__
#define __CPU_O3_SML_TIMESTAMP_SERVICE_HH__

#include <boost/sml.hpp>

#include "base/logging.hh"

namespace gem5::o3
{

// The non-speculative read remains at the ROB head until both the clock
// service and its internal integer work have completed. The IQ owns the
// original instruction and grants ports. No synthetic register writes or
// separate retirement events are needed for the internal work.
struct TimestampStates
{
    struct Elapsed {};
    struct Grant { unsigned left; };
    struct Service
    {
        struct Clock {};
        struct Ports {};

        auto operator()() const
        {
            using namespace boost::sml;
            auto last = [](const Grant &g) { return g.left == 0; };
            return make_transition_table(
                *state<Clock> + event<Elapsed> = X,
                *state<Ports> + event<Grant> [last] = X,
                 state<Ports> + event<Grant> / [] {}
            );
        }
    };
    struct Join
    {
        auto operator()() const
        {
            using namespace boost::sml;
            // The outer transition fires only after both regions terminate.
            return make_transition_table(*state<Service> = X);
        }
    };
};

class TimestampService : private TimestampStates
{
    boost::sml::sm<Join> completion;
    // 21 execution actions measured per sample, six functional members.
    unsigned remaining = 15;

  public:
    bool needsPort() const { return remaining != 0; }
    void
    grant()
    {
        panic_if(!remaining, "RDTSCP internal work granted twice");
        panic_if(!completion.process_event(Grant{--remaining}),
                 "RDTSCP internal grant outside service");
    }

    bool
    ready(bool elapsed)
    {
        if (elapsed)
            completion.process_event(Elapsed{});
        return completion.is(boost::sml::X);
    }
};

} // namespace gem5::o3
#endif
