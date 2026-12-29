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

    struct Commands : public statistics::Group
    {
        Commands(statistics::Group *parent, const char *name);
        statistics::Scalar ALL, CH0_ALL, CH1_ALL;
        void accept(unsigned channel);
    };
    struct WriteCommands : public Commands
    {
        explicit WriteCommands(statistics::Group *parent);
        statistics::Scalar FULL, PARTIAL;
        statistics::Scalar CH0_FULL, CH0_PARTIAL, CH1_FULL, CH1_PARTIAL;
        void accept(unsigned channel, bool whole_line);
    };
    struct Stats : public statistics::Group
    {
        explicit Stats(MemoryCommandScheduler &owner);
        Commands reads;
        WriteCommands writes;
        statistics::Value UNC_M2M_CLOCKTICKS, UNC_M2M_CMS_CLOCKTICKS;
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
