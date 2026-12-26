// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/slicc_interface/MemoryCommandScheduler.hh"

#include <algorithm>

#include "base/logging.hh"
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "params/RubyController.hh"

namespace gem5::ruby
{

MemoryCommandScheduler::MemoryCommandScheduler(const Params &p)
    : ClockedObject(p), interval(p.interval),
      order(p.channels), ports(p.channels),
      // Collect same-edge directory offers and retries first. This
      // priority is local to the command interface, before CPU ticks.
      selection([this] { select(); }, name() + ".select", false,
                Event::Default_Pri + 1),
      stats(*this)
{
    fatal_if(!p.channels, "Command interface needs at least one port");
    fatal_if(!p.response_cycles, "Directory responses need a positive delay");
    fatal_if(!interval, "Shared command interval must be positive");
}

void
MemoryCommandScheduler::attach(AbstractController &port, unsigned channel)
{
    auto &lane = ports[channel % ports.size()];
    fatal_if(lane, "Duplicate memory command lane for channel %u", channel);
    fatal_if(port.params().clk_domain != params().clk_domain,
             "Directory and command interface require the same clock");
    lane = &port;
}

void
MemoryCommandScheduler::offer(unsigned channel, CommandOrder::Kind kind)
{
    if (order.offer(channel % ports.size(), kind, clockEdge()))
        arm();
}

void
MemoryCommandScheduler::arm()
{
    // A parked lane is offered again only on a real port retry.
    const Tick due = order.next();
    if (due == MaxTick)
        return;
    const Tick edge = std::max(clockEdge(), due);
    if (!selection.scheduled() || selection.when() > edge)
        reschedule(selection, edge, true);
}

void
MemoryCommandScheduler::select()
{
    assert(curTick() == clockEdge());
    order.arbitrate(curTick(), clockEdge(Cycles(1)), clockEdge(interval),
        [&](unsigned lane, CommandOrder::Kind kind, Tick waited) {
            if (!ports[lane]->sendMemoryHead()) {
                ++stats.rejected;
                return false;
            }
            if (kind == CommandOrder::Read)
                ++stats.reads;
            else
                ++stats.writes;
            if (order.queued() > 1)
                ++stats.contested;
            stats.waitTicks += waited;
            return true;
        });
    arm();
}

void
MemoryCommandScheduler::complete(CommandOrder::Kind kind)
{
    order.complete(kind);
    if (drainState() == DrainState::Draining && order.empty())
        signalDrainDone();
}

DrainState
MemoryCommandScheduler::drain()
{
    return order.empty() ? DrainState::Drained : DrainState::Draining;
}

MemoryCommandScheduler::Stats::Stats(MemoryCommandScheduler &owner)
    : statistics::Group(&owner),
      ADD_STAT(reads, statistics::units::Count::get(),
               "Read commands accepted at the shared interface"),
      ADD_STAT(writes, statistics::units::Count::get(),
               "Writes accepted at the shared interface"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "Refused port attempts awaiting a retry"),
      ADD_STAT(waitTicks, statistics::units::Tick::get(),
               "Head visibility to command transfer, including port retries"),
      ADD_STAT(contested, statistics::units::Count::get(),
               "Transfers with at least one other lane pending")
{}

} // namespace gem5::ruby
