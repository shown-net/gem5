// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <fstream>
#include <map>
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
    struct Order
    {
        std::ofstream stream;
        uint64_t next = 0;
        std::map<Addr, uint64_t> queued; // task_struct -> initiating request
    };
    void start(const std::string &file, unsigned core, Order &shared);
    void active(uint64_t delta) { activeCycles += delta; }
    void openWindow();
    void checkWorker() const;
    void retire(Addr pc, uint64_t ordinal);
    void identify(Addr pc, uint64_t ordinal);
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
    const Addr futexCall, futexReturn, queueWake, preemptOffset;
    std::map<uint32_t, uint64_t> requests;
    std::ofstream log, clock;
    uint64_t activeCycles = 0;
    Task worker{};
    void snapshot(uint64_t ordinal, unsigned kind);
    Order *order = nullptr;
    unsigned streamId = 0;
    bool measured = false;
    enum class Phase { Running, Out, Switched } phase = Phase::Running;
    Task owner{}, next{};
    bool sleeping = false;

    Task readTask(Addr address);
    Task current();
    void event(uint64_t ordinal, Addr pc, int kind, const Task &a,
               const Task &b, uint64_t value, uint64_t request = 0);
};

} // namespace gem5::o3
