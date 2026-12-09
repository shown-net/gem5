// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_CPL_ORACLE_HH__
#define __CPU_O3_PROBE_FST_CPL_ORACLE_HH__

#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>

#include "base/logging.hh"
#include "base/types.hh"
#include "sim/core.hh"

namespace gem5::o3
{

// Diagnostic reference for the capture window. The BaseCPU task-clock
// observer owns task eligibility and the task-active cycle population.
class FstCplOracle
{
  public:
    FstCplOracle(const std::string &directory, unsigned core_id)
        : path(directory + "/oracle"), core(core_id)
    {}

    void
    begin(Tick tick, Tick clock_period, bool user, bool sleeping)
    {
        fatal_if(open || !clock_period, "Invalid FST CPL measurement start");
        first = updated = tick;
        period = clock_period;
        userMode = user;
        asleep = sleeping;
        open = true;
    }

    void
    privilege(Tick tick, bool user)
    {
        if (open && user != userMode) {
            settle(tick);
            userMode = user;
        }
    }

    void
    sleeping(Tick tick, bool value)
    {
        if (open && value != asleep) {
            settle(tick);
            asleep = value;
        }
    }

    void
    retirement(bool user, bool macro)
    {
        if (open && user) {
            ++userUops;
            if (macro)
                ++userMacros;
        }
    }

    void
    finish(Tick tick)
    {
        fatal_if(!open, "FST CPL measurement is closed");
        settle(tick);
        open = false;
        const auto span = tick - first;
        const auto measured = userTicks + kernelTicks + sleepingTicks;
        fatal_if(measured != span, "FST CPL measurement does not conserve ticks");
        std::filesystem::create_directory(path);
        std::ofstream cpl(path + "/cpl_class.jsonl", std::ios::app);
        cpl << "{\"schema\":\"gem5-fst-cpl-observation-v1\",\"oracle_only\":true"
            << ",\"core_id\":" << core << ",\"first_tick\":" << first
            << ",\"last_tick\":" << tick << ",\"clock_period_ticks\":" << period
            << ",\"span_ticks\":" << span << ",\"measured_ticks\":" << measured
            << ",\"ticks_per_second\":" << uint64_t(sim_clock::Frequency)
            << ",\"classification\":\"cpl3-cpl0-basecpu-sleeping\""
            << ",\"user_ticks\":" << userTicks
            << ",\"unknown_kernel_ticks\":" << kernelTicks
            << ",\"idle_ticks\":" << sleepingTicks
            << ",\"syscall_kernel_ticks\":0,\"page_fault_kernel_ticks\":0"
            << ",\"irq_kernel_ticks\":0,\"scheduler_kernel_ticks\":0"
            << ",\"user_commits\":" << userMacros
            << ",\"user_functional_uops\":" << userUops
            << ",\"tick_sum_matches\":true}\n";
        cpl.close();
        fatal_if(!cpl, "Cannot write FST CPL oracle for core %u", core);

        std::ofstream cpi(path + "/cpi-core" + std::to_string(core) + ".json");
        cpi << std::setprecision(17)
            << "{\"schema\":\"gem5-fst-cpi-observation-v1\",\"oracle_only\":true"
            << ",\"core_id\":" << core << ",\"n_user\":" << userUops
            << ",\"n_user_macros\":" << userMacros
            << ",\"cpi_user\":";
        rate(cpi, userTicks);
        cpi << ",\"cycles_per_user_uop_elapsed\":";
        rate(cpi, span);
        cpi << "}\n";
        cpi.close();
        fatal_if(!cpi, "Cannot write FST CPI oracle for core %u", core);
    }

  private:
    const std::string path;
    const unsigned core;
    Tick first = 0, updated = 0, period = 0;
    Tick userTicks = 0, kernelTicks = 0, sleepingTicks = 0;
    uint64_t userUops = 0, userMacros = 0;
    bool open = false, userMode = false, asleep = false;

    void
    settle(Tick tick)
    {
        fatal_if(tick < updated, "FST CPL observation tick reversed");
        const Tick delta = tick - updated;
        if (asleep)
            sleepingTicks += delta;
        else if (userMode)
            userTicks += delta;
        else
            kernelTicks += delta;
        updated = tick;
    }

    void
    rate(std::ofstream &out, Tick ticks) const
    {
        if (userUops)
            out << double(ticks) / double(period) / double(userUops);
        else
            out << "null";
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_PROBE_FST_CPL_ORACLE_HH__
