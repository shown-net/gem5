// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_CORE_EDGE_HH__
#define __CPU_O3_SML_CORE_EDGE_HH__

namespace gem5::o3
{

// Only the clock may open a round. In particular a reply or a zero-latency
// bypass cannot re-enter selection. Each owner consumes its own inbox.
template<class Core>
inline void
runCoreEdge(Core &c)
{
    c.begin();
    c.receive();
    c.predict();
    c.observeFetch();
    if (c.component())
        c.supply();
    c.fetch();
    if (!c.component())
        c.decode();
    c.allocate();
    c.memory();
    if (c.executionDue())
        c.deliver();
    c.dispatch();
    if (c.hasExecution())
        c.execute();
    c.loads();
    c.publish();
    if (c.canSelect())
        c.select();
    else
        c.noIssue();
    c.validate();
    c.stores();
    c.returnCredits();
    if (c.active()) {
        c.redirect();
        c.retire();
    }
    c.complete();
    c.settle();
    if (c.timed())
        c.arm();
}

} // namespace gem5::o3
#endif
