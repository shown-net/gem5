// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <fstream>
#include <vector>

#include "base/types.hh"

namespace gem5::o3
{
class CPU;

// A private sparse log, never a timing input. Matching the three switch
// stages proves the owner and the active-task clock independently.
class FtcScheduler
{
  public:
    FtcScheduler(CPU &cpu, const std::vector<Addr> &profile);
    void start(const std::string &file);
    void retire(Addr pc, uint64_t ordinal);
    void identify(Addr pc, uint64_t ordinal, unsigned rank);
    void finish();

  private:
    struct Task
    {
        Addr address;
        uint32_t pid, group;
        uint64_t birth;
        bool operator==(const Task &) const = default;
    };

    CPU &cpu;
    const Addr currentOffset, pidOffset, groupOffset, birthOffset;
    const Addr schedule, sleep, out, switchTo, in, wake, forkWake;
    std::ofstream log;
    enum class Phase { Running, Out, Switched } phase = Phase::Running;
    Task owner{}, next{};
    bool sleeping = false;

    Task readTask(Addr address);
    Task current();
    void event(uint64_t ordinal, Addr pc, int kind, const Task &a,
               const Task &b, unsigned value);
};

} // namespace gem5::o3
