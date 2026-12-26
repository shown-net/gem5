// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_SLICC_INTERFACE_MEMORY_COMMAND_SCHEDULER_HH__
#define __MEM_RUBY_SLICC_INTERFACE_MEMORY_COMMAND_SCHEDULER_HH__

#include <vector>

#include "base/statistics.hh"
#include "mem/ruby/slicc_interface/command_order.hh"
#include "params/MemoryCommandScheduler.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::ruby
{

class AbstractController;

class MemoryCommandScheduler : public ClockedObject
{
    const Cycles interval;
    CommandOrder order;
    std::vector<AbstractController *> ports;
    EventFunctionWrapper selection;

    void arm();
    void select();

    struct Stats : public statistics::Group
    {
        explicit Stats(MemoryCommandScheduler &owner);
        statistics::Scalar reads, writes;
        statistics::Scalar rejected, waitTicks, contested;
    } stats;

  public:
    PARAMS(MemoryCommandScheduler);
    explicit MemoryCommandScheduler(const Params &p);
    Cycles responseCycles() const { return params().response_cycles; }
    void attach(AbstractController &port, unsigned channel);
    void offer(unsigned channel, CommandOrder::Kind kind);
    void complete(CommandOrder::Kind kind);
    DrainState drain() override;
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_SLICC_INTERFACE_MEMORY_COMMAND_SCHEDULER_HH__
