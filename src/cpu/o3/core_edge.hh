// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_CORE_EDGE_HH__
#define __CPU_O3_CORE_EDGE_HH__

#include <cstddef>

#include "base/types.hh"

namespace gem5::o3
{

// Only the clock can open a round. Each call names the actual service
// and sees earlier changes unless a stage link delays their visibility.
template<class Core>
inline void
runCoreEdge(Core &cpu, Tick now)
{
    auto &iew = cpu.iew;
    auto &iq = iew.instQueue;
    auto &lsq = iew.ldstQueue;

    cpu.beginEdge();
    cpu.commit.receiveTraps();
    iew.receiveRedirects();
    lsq.openPorts();

    cpu.bac.offerTargets();
    cpu.fetch.receiveSignals();
    if (cpu.frontend)
        cpu.fetch.supplyRename();
    cpu.fetch.requestBytes();
    if (!cpu.frontend)
        cpu.decode.offerDecoded();
    cpu.rename.allocate();

    lsq.serviceReturns();
    if (iq.nextExecutionDeadline() <= now)
        iq.deliver();
    iew.dispatchFromRename();
    if (iq.readyCount())
        iew.executeInsts();
    lsq.serviceLoads();

    // One arbitration per edge. A late value can still satisfy a
    // reservation, but cannot change the set of selected operations.
    std::size_t published = 0;
    iew.publishResults(published);
    if (iq.selectionReady())
        iq.scheduleReadyInsts();
    else
        iq.noIssue();
    cpu.iqSelectionFinishedAt = now;
    iew.publishResults(published);
    iq.validateReads();
    iew.publishResults(published);
    lsq.writebackStores();
    iew.finishCycle();

    if (!cpu.activeThreads.empty()) {
        cpu.commit.resolveRedirects();
        cpu.commit.retire();
    }
    cpu.commit.publish();
    const Tick next = cpu.settleEdge();
    if (next != MaxTick)
        cpu.arrangeEdge(next);
}

} // namespace gem5::o3

#endif // __CPU_O3_CORE_EDGE_HH__
