// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <optional>
#include <vector>

#include "base/statistics.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/kernel_event.hh"

namespace gem5::o3
{

class CPU;

/** Optional x86 Linux observations. No guest reads or timing callbacks. */
class LinuxServiceStats : public statistics::Group
{
  public:
    LinuxServiceStats(CPU &cpu, const std::vector<Addr> &kernel_pcs,
                      bool collect_timeline, bool detailed);
    const bool detailed;
    void start();
    void retire(const DynInstPtr &inst);
    void kernelEntry(const KernelEntryEvent &event);
    void boundary(bool begin, Addr pc);

  private:
    enum Call { Entered, Returned, Matched, Incomplete, Unpaired,
                Iret, UserFault, PageFault, Interrupt, Count };
    enum Kind { Start = 1, End, Syscall, Sysret, Resume, ExceptionReturn,
                Fault, Page, Irq, Unmatched, NewTask, Switch, TryWake,
                FutexWait, FutexWake, Wake };
    enum State { Idle, Kernel, Returning };
    struct Snapshot
    {
        std::array<double, 5> cycles;
        std::array<double, 5> events;
    };

    CPU &cpu;
    const std::vector<Addr> kernelPcs;
    statistics::Vector calls, interruptVectors;
    statistics::Vector2d phaseCycles, phaseEvents;
    std::optional<statistics::Vector2d> timeline;
    statistics::Vector2d kernelRetirement;
    uint64_t lastCommitCycle = 0;
    statistics::Scalar dropped;
    const statistics::ScalarInfo *serialize = nullptr;
    // Include thread startup, user faults and the wakeups following them.
    static constexpr unsigned MaxRows = 1024;
    unsigned rows = 0;
    bool active = false, local = false;
    bool userBefore = false, traceResume = false;
    State state = Idle;
    Addr root = 0, tls = 0, nextPc = 0;
    uint64_t number = 0;
    Snapshot previous{}, points[4]{};

    Snapshot sample() const;
    void finish(const Snapshot &now);
    void abandon();
    void record(Kind kind, Addr pc);
    Addr addressSpace() const;
    Addr threadBase() const;
};

} // namespace gem5::o3
