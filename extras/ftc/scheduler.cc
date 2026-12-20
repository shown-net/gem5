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
      wake(p.at(9)), forkWake(p.at(10))
{
    fatal_if(p.size() != 11, "Invalid FTC scheduler profile");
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
                    const Task &b, unsigned value)
{
    log << ordinal << ' ' << pc << ' ' << kind << ' ' << a.pid << ' '
        << a.group << ' ' << a.address << ' ' << a.birth << ' '
        << b.pid << ' ' << b.group << ' ' << b.address << ' ' << b.birth
        << ' ' << value << '\n';
}

void
FtcScheduler::start(const std::string &file)
{
    log.open(file);
    fatal_if(!log, "Cannot open FTC task log");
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
FtcScheduler::identify(Addr pc, uint64_t ordinal, unsigned rank)
{
    fatal_if(phase != Phase::Running || !owner.pid || owner != current(),
             "FTC task identity does not match CPU %d", cpu.cpuId());
    event(ordinal, pc, 1, owner, {}, rank);
}

void
FtcScheduler::retire(Addr pc, uint64_t ordinal)
{
    using namespace X86ISA::int_reg;
    if (pc == schedule) {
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
        } else {
            const auto target = task(pc == wake ? Rbp : Rbx);
            fatal_if(!target.pid, "FTC wake of idle task");
            event(ordinal, pc, 7, target, {}, 0);
        }
    }
}

void
FtcScheduler::finish()
{
    log.close();
    fatal_if(!log || phase != Phase::Running || owner != current(),
             "FTC incomplete task coverage on CPU %d", cpu.cpuId());
}

} // namespace gem5::o3
