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
            bool whole_line;
            if (!ports[lane]->sendMemoryHead(&whole_line)) {
                ++stats.rejected;
                return false;
            }
            // Two subchannels per iMC channel, two channels per M2M.
            // Classify the bytes accepted at the iMC interface. Merges
            // with a resident home or owner copy already have a full line.
            const auto channel = lane / 2;
            if (kind == CommandOrder::Read)
                stats.reads.accept(channel);
            else
                stats.writes.accept(channel, whole_line);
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

MemoryCommandScheduler::Commands::Commands(statistics::Group *parent,
                                           const char *name)
    : statistics::Group(parent, name),
      ADD_STAT(ALL, statistics::units::Count::get(),
               "Commands issued to either iMC channel"),
      ADD_STAT(CH0_ALL, statistics::units::Count::get(),
               "Commands issued to the first iMC channel"),
      ADD_STAT(CH1_ALL, statistics::units::Count::get(),
               "Commands issued to the second iMC channel")
{}

void
MemoryCommandScheduler::Commands::accept(unsigned channel)
{
    ++ALL;
    if (channel == 0) ++CH0_ALL;
    if (channel == 1) ++CH1_ALL;
}

MemoryCommandScheduler::WriteCommands::WriteCommands(statistics::Group *parent)
    : Commands(parent, "UNC_M2M_IMC_WRITES"),
      ADD_STAT(FULL, statistics::units::Count::get(),
               "Full-line writes issued to iMC"),
      ADD_STAT(PARTIAL, statistics::units::Count::get(),
               "Partial writes issued to iMC"),
      ADD_STAT(CH0_FULL, statistics::units::Count::get(),
               "Channel zero full-line writes"),
      ADD_STAT(CH0_PARTIAL, statistics::units::Count::get(),
               "Channel zero partial writes"),
      ADD_STAT(CH1_FULL, statistics::units::Count::get(),
               "Channel one full-line writes"),
      ADD_STAT(CH1_PARTIAL, statistics::units::Count::get(),
               "Channel one partial writes")
{}

void
MemoryCommandScheduler::WriteCommands::accept(unsigned channel, bool whole_line)
{
    Commands::accept(channel);
    ++(whole_line ? FULL : PARTIAL);
    if (channel == 0) ++(whole_line ? CH0_FULL : CH0_PARTIAL);
    if (channel == 1) ++(whole_line ? CH1_FULL : CH1_PARTIAL);
}

MemoryCommandScheduler::Stats::Stats(MemoryCommandScheduler &owner)
    : statistics::Group(&owner),
      reads(this, "UNC_M2M_IMC_READS"), writes(this),
      ADD_STAT(UNC_M2M_CLOCKTICKS, statistics::units::Cycle::get(),
               "Command interface clock edges"),
      ADD_STAT(UNC_M2M_CMS_CLOCKTICKS, statistics::units::Cycle::get(),
               "Command interface mesh stop clock edges"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "Refused port attempts awaiting a retry"),
      ADD_STAT(waitTicks, statistics::units::Tick::get(),
               "Head visibility to command transfer, including port retries"),
      ADD_STAT(contested, statistics::units::Count::get(),
               "Transfers with at least one other lane pending")
{
    auto ticks = [&owner] { return uint64_t(owner.curCycle()); };
    UNC_M2M_CLOCKTICKS.functor(ticks);
    UNC_M2M_CMS_CLOCKTICKS.functor(ticks);
}

} // namespace gem5::ruby
