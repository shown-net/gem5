// SPDX-License-Identifier: BSD-3-Clause
#include "ftc/scheduler.hh"

#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/o3/cpu.hh"
#include "mem/translating_port_proxy.hh"

namespace gem5::o3
{

FtcScheduler::FtcScheduler(CPU &c, const std::vector<Addr> &p)
    : cpu(c), currentOffset(p.at(0)), pidOffset(p.at(1)),
      groupOffset(p.at(2)), birthOffset(p.at(3)), schedule(p.at(4)),
      sleep(p.at(5)), out(p.at(6)), switchTo(p.at(7)), in(p.at(8)),
      wake(p.at(9)), forkWake(p.at(10)), futexCall(p.at(11)),
      futexReturn(p.at(12)), queueWake(p.at(13)), preemptOffset(p.at(14))
{
    fatal_if(p.size() != 15, "Invalid FTC scheduler profile");
}

FtcScheduler::Task
FtcScheduler::readTask(Addr address)
{
    TranslatingPortProxy proxy(cpu.tcBase(0));
    Task task{address, 0, 0, 0};
    fatal_if(!(address >> 63) ||
             !proxy.tryReadBlob(address + pidOffset, &task.pid, 4) ||
             !proxy.tryReadBlob(address + groupOffset, &task.group, 4) ||
             !proxy.tryReadBlob(address + birthOffset, &task.birth, 8) ||
             task.pid > 4194304 || task.group > 4194304 ||
             (!task.pid != !task.group),
             "FTC cannot resolve Linux task at %#x on CPU %d", address,
             cpu.cpuId());
    return task;
}

FtcScheduler::Task
FtcScheduler::current()
{
    using namespace X86ISA::misc_reg;
    auto *tc = cpu.tcBase(0);
    // SWAPGS exchanges the two banks, including during entry/exit.
    Addr gs = tc->readMiscRegNoEffect(GsBase);
    if (!(gs >> 63))
        gs = tc->readMiscRegNoEffect(KernelGsBase);
    Addr address = 0;
    TranslatingPortProxy proxy(tc);
    fatal_if(!(gs >> 63) ||
             !proxy.tryReadBlob(gs + currentOffset, &address, sizeof(address)),
             "FTC missing per-CPU current_task, CPU %d", cpu.cpuId());
    return readTask(address);
}

void
FtcScheduler::event(uint64_t ordinal, Addr pc, int kind, const Task &a,
                    const Task &b, uint64_t value, uint64_t request)
{
    const auto argument = request ? request : b.pid;
    log << ordinal << ' ' << pc << ' ' << kind << ' ' << a.pid << ' '
        << a.group << ' ' << a.address << ' ' << a.birth << ' '
        << argument << ' ' << b.group << ' ' << b.address << ' ' << b.birth
        << ' ' << value << '\n';
    // All participating probes share the same O3 event queue.
    order->stream << order->next++ << ' ' << streamId << ' ' << measured
                  << ' ' << ordinal << ' ' << kind << ' ' << a.pid
                  << ' ' << argument << ' ' << value << '\n';
    fatal_if(!order->stream, "Cannot write FTC scheduler order");
}

void
FtcScheduler::start(const std::string &file, unsigned core, Order &shared)
{
    order = &shared;
    streamId = core;
    log.open(file);
    clock.open(file + ".clock");
    fatal_if(!log || !clock, "Cannot open FTC task log");
    owner = current();
    const Addr pc = cpu.pcState(0).instAddr();
    // A handoff inside an unfinished clock transition is ambiguous.
    fatal_if((pc > out && pc <= out + 0xa8) ||
             (pc >= switchTo && pc < switchTo + 0x60) ||
             (pc >= in - 0x5b && pc <= in),
             "FTC starts during a scheduler transition on CPU %d", cpu.cpuId());
    event(0, pc, 0, owner, {}, 0);
}

void
FtcScheduler::identify(Addr pc, uint64_t ordinal)
{
    using namespace X86ISA::int_reg;
    // gem5-ftc identity ABI. This guest uses the unique live TID as runtime ID.
    const auto runtime = cpu.getArchReg(Rsi, 0);
    fatal_if(measured || worker.pid || phase != Phase::Running ||
             !owner.pid || owner != current() || cpu.getArchReg(Rdi, 0) != 1 ||
             runtime != owner.pid || cpu.getArchReg(Rdx, 0) != owner.pid ||
             cpu.getArchReg(R9, 0) != owner.group,
             "FTC late, duplicate or invalid task registration on CPU %d", cpu.cpuId());
    worker = owner;
    event(ordinal, pc, 1, owner, {}, runtime);
}

void
FtcScheduler::checkWorker() const
{
    fatal_if(!worker.pid || phase != Phase::Running || worker != owner,
             "FTC ROI marker outside registered worker on CPU %d", cpu.cpuId());
}

void
FtcScheduler::retire(Addr pc, uint64_t ordinal)
{
    using namespace X86ISA::int_reg;
    if (pc == futexCall) {
        const uint32_t op = cpu.getArchReg(Rsi, 0);
        if (op == 1 || op == 129) {
            const uint64_t request = order->next + 1;
            fatal_if(!owner.pid || !requests.emplace(owner.pid, request).second,
                     "Overlapping FTC FUTEX_WAKE requests");
            event(ordinal, pc, 4, owner, {},
                  (uint64_t(op) << 32) | uint32_t(cpu.getArchReg(Rdx, 0)), request);
        }
    } else if (pc == futexReturn) {
        auto request = requests.extract(owner.pid);
        if (request)
            event(ordinal, pc, 5, owner, {}, cpu.getArchReg(Rax, 0), request.mapped());
    } else if (pc == queueWake && requests.contains(owner.pid)) {
        // Remote TTWU executes its runnable hook on the receiving CPU.
        // Associate only a proven queue submission in the caller's context.
        auto *tc = cpu.tcBase(0);
        const Addr gs = tc->readMiscRegNoEffect(X86ISA::misc_reg::GsBase);
        uint32_t preempt = 0;
        TranslatingPortProxy proxy(tc);
        fatal_if(!(gs >> 63) || !proxy.tryReadBlob(gs + preemptOffset,
                 &preempt, sizeof(preempt)), "Missing FTC preemption context");
        if (!(preempt & 0x7fffff00)) {
            const auto target = readTask(cpu.getArchReg(R15, 0));
            fatal_if(!order->queued.emplace(target.address, requests.at(owner.pid)).second,
                     "Duplicate FTC wake submission");
        }
    } else if (pc == schedule) {
        sleeping = false;
    } else if (pc == sleep) {
        sleeping = true;
    } else if (pc == out || pc == in || pc == switchTo ||
               pc == wake || pc == forkWake) {
        // Do not flush a pending stack update on behalf of an observer.
        fatal_if(cpu.stackRspPending[0], "FTC pending stack at %#x", pc);
        auto task = [this](const RegId &reg) {
            return readTask(cpu.getArchReg(reg, 0));
        };
        if (pc == out) {
            next = task(R14);
            fatal_if(phase != Phase::Running || task(R12) != owner ||
                     next.pid == owner.pid,
                     "FTC discontinuous account-out on CPU %d", cpu.cpuId());
            event(ordinal, pc, 8, owner, next, 0);
            phase = Phase::Out;
            if (measured) snapshot(ordinal, 8);
        } else if (pc == switchTo) {
            fatal_if(phase != Phase::Out ||
                     task(Rdi) != owner || task(Rsi) != next,
                     "FTC unpaired context switch on CPU %d", cpu.cpuId());
            event(ordinal, pc, 6, owner, next, sleeping ? 2 : 1);
            phase = Phase::Switched;
        } else if (pc == in) {
            fatal_if(phase != Phase::Switched ||
                     task(R14) != owner || task(R12) != next,
                     "FTC discontinuous account-in on CPU %d", cpu.cpuId());
            event(ordinal, pc, 9, owner, next, 0);
            owner = next;
            phase = Phase::Running;
            if (measured) snapshot(ordinal, 9);
        } else {
            const auto target = task(pc == wake ? Rbp : Rbx);
            fatal_if(!target.pid, "FTC wake of idle task");
            auto request = order->queued.extract(target.address);
            event(ordinal, pc, 7, target, {}, request ? 1 : 0,
                  request ? request.mapped() : 0);
        }
    }
}

void
FtcScheduler::snapshot(uint64_t ordinal, unsigned kind)
{
    // ActiveCycles is updated lazily. Sample its unreported suffix without
    // advancing the CPU or exposing these values to the functional plan.
    const auto state = cpu.observeCycleCounter();
    const uint64_t now = cpu.curCycle();
    fatal_if(now < state.previous_cycle, "Non-monotone BaseCPU cycle");
    const auto active = activeCycles +
        (state.was_on ? now - state.previous_cycle : 0);
    clock << ordinal << ' ' << kind << ' ' << curTick() << ' ' << active
          << ' ' << (phase == Phase::Running) << ' ' << owner.pid
          << ' ' << activeCycles << ' ' << state.previous_cycle
          << ' ' << state.was_on << ' ' << now << '\n';
}

void
FtcScheduler::openWindow()
{
    fatal_if(measured || !worker.pid, "FTC requires all workers before START");
    measured = true;
    snapshot(0, 0);
}

void
FtcScheduler::finish()
{
    snapshot(0, 10);
    clock.close();
    fatal_if(!measured || !clock, "Incomplete FTC task clock");
    log.close();
    fatal_if(!log || phase != Phase::Running || owner != current(),
             "FTC incomplete task coverage on CPU %d", cpu.cpuId());
}

} // namespace gem5::o3
