// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/probe/linux_service.hh"

#include <algorithm>
#include <string>

#include "arch/x86/faults.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "sim/cur_tick.hh"

namespace gem5::o3
{

namespace
{
enum OpGroup {
    CallIn, CallOut, IrqReturn, SwapGs, Cli, Sti, PushFlags, PopFlags,
    Control, Msr, Invalidate, LoadFence, StoreFence, FullFence,
    Copy, Fill, Other, ReadTsc, ReadTscp, CpuId, Locked, SetAc, ClearAc,
    Pause, Groups
};

OpGroup
opGroup(const X86ISA::X86StaticInst &inst)
{
    using Op = X86ISA::spr::Operation;
    switch (inst.semantics().op) {
      case Op::SwapGs: return SwapGs;
      case Op::DisableInterrupts: return Cli;
      case Op::EnableInterrupts: return Sti;
      case Op::PushFlags: return PushFlags;
      case Op::PopFlags: return PopFlags;
      case Op::ControlRegister: return Control;
      case Op::Msr: return Msr;
      case Op::Invalidate: return Invalidate;
      case Op::LoadFence: return LoadFence;
      case Op::StoreFence: return StoreFence;
      case Op::FullFence: return FullFence;
      case Op::Copy: return Copy;
      case Op::Fill: return Fill;
      case Op::Timestamp: return ReadTsc;
      case Op::OrderedTimestamp: return ReadTscp;
      case Op::CpuId: return CpuId;
      case Op::SetAc: return SetAc;
      case Op::ClearAc: return ClearAc;
      case Op::Pause: return Pause;
      case Op::SystemCall: return CallIn;
      case Op::SystemReturn: return CallOut;
      case Op::InterruptReturn: return IrqReturn;
      default: return inst.isArchitecturalLockedMemory() ? Locked : Other;
    }
}
} // anonymous namespace

LinuxServiceStats::LinuxServiceStats(
    CPU &owner, const std::vector<Addr> &kernel_pcs, bool collect_timeline,
    bool detailed)
    : statistics::Group(&owner, "linuxService"), detailed(detailed), cpu(owner),
      kernelPcs(kernel_pcs),
      ADD_STAT(calls, statistics::units::Count::get(),
               "Local syscall pairing, exceptions and scheduler entries"),
      ADD_STAT(interruptVectors, statistics::units::Count::get(),
               "External entries by delivered x86 vector in the local window"),
      ADD_STAT(phaseCycles, statistics::units::Cycle::get(),
               "Elapsed and overlapping cycles between commit edges"),
      ADD_STAT(phaseEvents, statistics::units::Count::get(),
               "Overlapping recovery events between commit edges"),
      ADD_STAT(kernelRetirement, statistics::units::Unspecified::get(),
               "Local kernel macro commits and preceding commit gaps"),
      ADD_STAT(dropped, statistics::units::Count::get(),
               "Lifecycle records beyond capacity or with unreadable registers")
{
    fatal_if(!kernelPcs.empty() && kernelPcs.size() != Wake - NewTask + 1,
             "Incomplete scheduler symbol selection");
    // Only expose the scheduler labels when their kernel PCs were
    // supplied. A missing symbol table is not evidence of zero switches.
    calls.init(Count + kernelPcs.size());
    interruptVectors.init(257);
    for (unsigned v = 0; v < 256; ++v)
        interruptVectors.subname(v, "vector" + std::to_string(v));
    interruptVectors.subname(256, "nonX86");
    unsigned i = 0;
    kernelRetirement.init(Groups, 2);
    for (auto name : {"syscall", "sysret", "iret", "swapgs", "cli", "sti",
                      "pushfq", "popfq", "cr", "msr", "invalidate",
                      "lfence", "sfence", "mfence", "repMovs", "repStos",
                      "other", "rdtsc", "rdtscp", "cpuid", "locked",
                      "stac", "clac", "pause"})
        kernelRetirement.subname(i++, name);
    kernelRetirement.ysubname(0, "commits");
    kernelRetirement.ysubname(1, "precedingCycles");
    i = 0;
    for (auto name : {"entered", "sysret", "matched", "incomplete",
                      "unpairedSysret", "iret", "userFault", "pageFault",
                      "interrupt"})
        calls.subname(i++, name);
    if (!kernelPcs.empty()) {
        for (auto name : {"newTask", "switch", "tryWake", "futexWait",
                          "futexWake", "wake"})
            calls.subname(i++, name);
    }
    phaseCycles.init(4, previous.cycles.size());
    phaseEvents.init(4, previous.events.size());
    i = 0;
    for (auto name : {"entry", "kernel", "return", "resume"}) {
        phaseCycles.subname(i, name);
        phaseEvents.subname(i++, name);
    }
    i = 0;
    for (auto name : {"elapsed", "serialize", "recovery", "resteer",
                      "noExecutionStart"})
        phaseCycles.ysubname(i++, name);
    i = 0;
    for (auto name : {"redirects", "branch", "unknownBranch",
                      "machineClears", "clearEdges"})
        phaseEvents.ysubname(i++, name);
    if (!collect_timeline)
        return;
    timeline.emplace(this, "timeline",
                     "START holds preceding events, END holds local events, "
                     "zero kind is unused");
    timeline->init(MaxRows, 10);
    i = 0;
    for (auto name : {"tick", "kind", "cr3", "fsBase", "pc", "rax",
                      "rdi", "rsi", "rdx", "r8"})
        timeline->ysubname(i++, name);
}

void
LinuxServiceStats::start()
{
    active = true;
    if (!detailed)
        return;
    serialize = dynamic_cast<const statistics::ScalarInfo *>(
        cpu.resolveStat("RESOURCE_STALLS.SCOREBOARD"));
    fatal_if(!serialize, "Missing Rename serialization counter");
    traceResume = true;
}

Addr
LinuxServiceStats::addressSpace() const
{
    return cpu.readMiscRegNoEffect(X86ISA::misc_reg::Cr3, 0) & ~Addr(0xfff);
}

Addr
LinuxServiceStats::threadBase() const
{
    return cpu.readMiscRegNoEffect(X86ISA::misc_reg::FsBase, 0);
}

LinuxServiceStats::Snapshot
LinuxServiceStats::sample() const
{
    // Read active cycles to this edge without flushing the CPU counters.
    // Starts already issued on this edge belong to the next interval.
    const uint64_t now = uint64_t(cpu.curCycle());
    const auto &clock = cpu.unhaltedClockStats;
    const auto &exec = cpu.uopsExecutedStats;
    const auto &last = exec.activity[0];
    const double running = clock.THREAD.value() +
        (clock.running[0] ? now - clock.lastCycle[0] : 0);
    const double starts = exec.CYCLES_GE_1.value() -
        (last.valid && last.cycle == now);
    auto &recovery = cpu.recoveryStats;
    recovery.account();
    return {{double(now), serialize->value(),
             recovery.RECOVERY_CYCLES.value(),
             recovery.CLEAR_RESTEER_CYCLES.value(), running - starts},
            {recovery.accepted.value(), recovery.acceptedBranch.value(),
             recovery.acceptedUnknown.value(),
             cpu.machineClearStats.COUNT.value(), recovery.CLEARS_COUNT.value()}};
}

void
LinuxServiceStats::record(Kind kind, Addr pc)
{
    if (!timeline)
        return;
    if (rows == MaxRows) {
        ++dropped;
        return;
    }
    auto row = (*timeline)[rows++];
    row[0] = curTick();
    row[1] = kind;
    row[2] = addressSpace();
    row[3] = int64_t(threadBase());
    // Signed canonical addresses keep the kernel half exact in doubles.
    row[4] = int64_t(pc);
    // A pending writable RSP view would be materialized by getArchReg.
    // Never modify register state to read diagnostic arguments.
    if (cpu.stackRspPending[0]) {
        ++dropped;
        return;
    }
    using namespace X86ISA::int_reg;
    unsigned i = 5;
    for (const auto &reg : {Rax, Rdi, Rsi, Rdx, R8})
        row[i++] = int64_t(cpu.getArchReg(reg, 0));
}

void
LinuxServiceStats::abandon()
{
    if (state == Idle)
        return;
    if (local) {
        ++calls[Incomplete];
        if (state == Returning)
            ++calls[Unpaired];
    }
    record(Unmatched, nextPc);
    state = Idle;
}

void
LinuxServiceStats::finish(const Snapshot &now)
{
    state = Idle;
    if (!local)
        return;
    ++calls[Matched];
    for (unsigned i = 0; i < 4; ++i) {
        const auto &a = points[i];
        const auto &b = i == 3 ? now : points[i + 1];
        for (unsigned j = 0; j < a.cycles.size(); ++j)
            phaseCycles[i][j] += b.cycles[j] - a.cycles[j];
        for (unsigned j = 0; j < a.events.size(); ++j)
            phaseEvents[i][j] += b.events[j] - a.events[j];
    }
}

void
LinuxServiceStats::boundary(bool begin, Addr pc)
{
    if (!detailed) {
        local = active = begin;
        return;
    }
    if (begin && timeline) {
        // The prefix was copied at this core's START. Reuse its storage
        // even if startup faults filled every row. Leave dropped cumulative.
        timeline->reset();
        rows = 0;
    }
    abandon();
    if (begin) {
        local = true;
        lastCommitCycle = uint64_t(cpu.curCycle());
        previous = sample();
        userBefore = true;
    } else {
        active = local = false;
    }
    record(begin ? Start : End, pc);
}

void
LinuxServiceStats::kernelEntry(const KernelEntryEvent &event)
{
    if (!active || dynamic_cast<ReExec *>(event.fault.get()))
        return;
    if (event.source == KernelEntrySource::ExternalInterrupt) {
        if (local) {
            const auto *x86 = dynamic_cast<const X86ISA::X86FaultBase *>(
                event.fault.get());
            ++interruptVectors[x86 ? x86->getVector() : 256];
        }
        if (!detailed)
            return;
        if (local)
            ++calls[Interrupt];
        record(Irq, event.instructionPc);
    } else if (!detailed) {
        return;
    } else if (event.fromUser) {
        const bool page = dynamic_cast<X86ISA::PageFault *>(event.fault.get());
        if (local) {
            ++calls[UserFault];
            if (page)
                ++calls[PageFault];
        }
        record(page ? Page : Fault, event.instructionPc);
    }
    abandon();
    userBefore = false;
}

void
LinuxServiceStats::retire(const DynInstPtr &inst)
{
    const auto pc = inst->pcState().instAddr();
    const auto &op = inst->macroop ? inst->macroop : inst->staticInst;
    const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(op.get());
    if (!x86)
        return;
    const auto group = opGroup(*x86);
    const bool enter = group == CallIn;
    const bool leave = group == CallOut;
    const bool iret = group == IrqReturn;
    // CS changes inside SYSCALL and SYSRET. Identify those macro-ops
    // independently of the CPL visible at their final micro-op.
    const bool user = !enter && !leave && !iret && cpu.inUserMode(0);
    if (local) {
        // Charge each inter-commit gap once. It can include an exception,
        // an older dependency or a stall, not just this instruction.
        const auto cycle = uint64_t(cpu.curCycle());
        if (!user) {
            ++kernelRetirement[group][0];
            kernelRetirement[group][1] += cycle - lastCommitCycle;
        }
        lastCommitCycle = cycle;
    }
    if (!user && !kernelPcs.empty()) {
        auto hit = std::find(kernelPcs.begin(), kernelPcs.end(), pc);
        if (hit != kernelPcs.end()) {
            const auto kind = Kind(NewTask + (hit - kernelPcs.begin()));
            // Startup faults can exhaust the timeline before START.
            // Count local entries independently of its capacity.
            if (local)
                ++calls[Count + (hit - kernelPcs.begin())];
            record(kind, pc);
            if (kind == Switch)
                abandon();
        }
    }
    const auto now = local ? sample() : Snapshot{};
    if (enter) {
        abandon();
        if (local)
            ++calls[Entered];
        if (cpu.stackRspPending[0]) {
            ++dropped;
            if (local)
                ++calls[Incomplete];
        } else {
            number = cpu.getArchReg(X86ISA::int_reg::Rax, 0);
            // The hot repeated getpid probe keeps only exceptions.
            if (number != 39)
                record(Syscall, pc);
            // Also match getpid warmup returns. Only complete local
            // intervals accrue phase counters, even on a pre-START switch.
            if (userBefore && (local || number == 39)) {
                points[0] = previous;
                points[1] = now;
                root = addressSpace();
                tls = threadBase();
                nextPc = pc + x86->machInst.length;
                state = Kernel;
            } else if (local) {
                ++calls[Incomplete];
            }
        }
    } else if (leave) {
        if (local)
            ++calls[Returned];
        if (state == Kernel && root == addressSpace() && tls == threadBase()) {
            points[2] = previous;
            points[3] = now;
            state = Returning;
        } else {
            abandon();
            if (local)
                ++calls[Unpaired];
        }
        traceResume = state != Returning || number != 39;
        if (traceResume)
            record(Sysret, pc);
    } else if (iret) {
        if (local)
            ++calls[Iret];
        abandon();
        record(ExceptionReturn, pc);
        traceResume = true;
    } else if (user) {
        if (state == Returning && pc == nextPc && root == addressSpace() &&
            tls == threadBase())
            finish(now);
        else
            abandon();
        if (traceResume)
            record(Resume, pc);
        traceResume = false;
    } else if (state == Returning) {
        abandon();
    }
    userBefore = user;
    previous = now;
}

} // namespace gem5::o3
