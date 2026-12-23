// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/stack_engine.hh"

#include <string>

#include "arch/x86/insts/macroop.hh"
#include "arch/x86/regs/int.hh"
#include "base/logging.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/cpu.hh"
#include "debug/StackEngine.hh"

namespace gem5::o3
{

namespace
{

class StackSyncInst : public StaticInst
{
    RegId sources[1];
    RegId destinations[1];

  public:
    StackSyncInst() : StaticInst("stack_sync", IntAluOp)
    {
        executionServiceInfo = ExecutionService::IntegerAlu;
        setRegIdxArrays(reinterpret_cast<RegIdArrayPtr>(&StackSyncInst::sources),
                        reinterpret_cast<RegIdArrayPtr>(&StackSyncInst::destinations));
        _numSrcRegs = _numDestRegs = 1;
        _numTypedDestRegs[IntRegClass] = 1;
        setSrcRegIdx(0, X86ISA::int_reg::Rsp);
        setDestRegIdx(0, X86ISA::int_reg::Rsp);
        stackOperands = {true, true};
        flags[IsInteger] = true;
        flags[IsMicroop] = true;
        flags[IsDelayedCommit] = true;
        intExecutionFamilyInfo = IntExecutionFamily::ALU;
    }

    Fault execute(ExecContext *xc, trace::InstRecord *) const override
    {
        auto *inst = static_cast<DynInst *>(xc);
        // The ordinary RSP read already includes the captured offset.
        const RegVal result = xc->getRegOperand(this, 0);
        DPRINTF(StackEngine,
                "[tid:%u] [sn:%llu] execute sync base=%#llx delta=%lld result=%#llx\n",
                inst->threadNumber, inst->seqNum,
                result - uint64_t(inst->stackSourceDelta),
                inst->stackSourceDelta, result);
        xc->setRegOperand(this, 0, result);
        return NoFault;
    }
    void advancePC(PCStateBase &) const override {}
    IntResultRole intResultRole(RegIndex) const override
    { return IntResultRole::GPR; }
    std::string generateDisassembly(Addr, const loader::SymbolTable *) const override
    { return "stack_sync"; }
};

} // anonymous namespace

StackEngine::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(tracked, statistics::units::Count::get(), "Tracked stack-pointer updates"),
      ADD_STAT(fallback, statistics::units::Count::get(), "Unsupported RSP uses"),
      ADD_STAT(syncCreated, statistics::units::Count::get(), "Internal synchronization operations created"),
      ADD_STAT(syncExecuted, statistics::units::Count::get(), "Internal synchronizations executed, including speculation"),
      ADD_STAT(syncRetired, statistics::units::Count::get(), "Internal synchronizations retired"),
      ADD_STAT(syncSquashed, statistics::units::Count::get(), "Internal synchronizations squashed"),
      ADD_STAT(overflowSync, statistics::units::Count::get(), "Synchronizations due to offset range"),
      ADD_STAT(unsupportedSync, statistics::units::Count::get(), "Synchronizations due to unsupported RSP use"),
      ADD_STAT(branchCheckpoints, statistics::units::Count::get(), "Control boundaries in the RSP update history"),
      ADD_STAT(branchRestores, statistics::units::Count::get(), "Offset restorations through a live control instruction"),
      ADD_STAT(otherRestores, statistics::units::Count::get(), "Other ordered offset recoveries")
{}

StackEngine::StackEngine(const StackEngineParams &p)
    : SimObject(p), minimum(p.minOffsetBytes),
      maximum(p.maxOffsetBytes), immediateMinimum(p.minImmediate),
      immediateMaximum(p.maxImmediate), stats(this)
{
    fatal_if(minimum >= 0 || maximum <= 0 || minimum > maximum ||
             immediateMinimum > immediateMaximum,
             "Invalid StackEngine offset or immediate interval");
}

void
StackEngine::configure(unsigned num_threads)
{
    threads.resize(num_threads);
}

StackEngine::Decision
StackEngine::classify(const DynInstPtr &inst) const
{
    Decision d;
    if (inst->stackSync || inst->isSquashed())
        return d;

    const auto &use = inst->staticInst->stackOperands;
    const bool first = !inst->isMicroop() || inst->isFirstMicroop();
    // A later member may need a synchronization before the group enters.
    const bool group = first && inst->macroop &&
        inst->macroop->stackOperands.any();
    if (!use.any() && !group)
        return d;
    const bool writes_rsp = use.writes;
    const auto *macro = dynamic_cast<X86ISA::MacroopBase *>(inst->macroop.get());
    const int64_t current = offset(inst->threadNumber);
    if (macro) {
        const auto &env = macro->boundOperands();
        const auto kind = macro->macroopKind();
        const bool stack_size = env.stackSize == 8 &&
                                (env.dataSize == 8 || env.dataSize == 2);
        const bool push = stack_size &&
            (kind == MacroopKind::PushRegister ||
             kind == MacroopKind::PushImmediate ||
             kind == MacroopKind::CallImmediate ||
             kind == MacroopKind::CallRegister ||
             kind == MacroopKind::CallMemory ||
             kind == MacroopKind::CallPcRelative);
        const bool ret_imm = kind == MacroopKind::ReturnImmediate;
        const bool pop = stack_size &&
            ((kind == MacroopKind::PopRegister &&
              env.reg != X86ISA::int_reg::_RspIdx) ||
             kind == MacroopKind::Return || ret_imm);
        if (push || pop) {
            const int64_t immediate = ret_imm ? (macro->immediate() & 0xffff) : 0;
            const int64_t total = push ? -env.dataSize : env.dataSize + immediate;
            const int64_t step = ret_imm && writes_rsp &&
                inst->staticInst->microopRole() == MicroopRole::Add ? immediate :
                (push ? -env.dataSize : env.dataSize);
            if (!inRange(total) || !inRange(step)) {
                d.fallback = first || (current != 0 && use.any());
                d.sync = d.fallback && current != 0;
                d.reason = d.sync ? SyncReason::Unsupported : SyncReason::None;
                return d;
            }
            // A replay can re-enter an ungrouped macro after its first
            // functional member, so check its actual update as well.
            if ((first && !inRange(current + total)) ||
                (writes_rsp && !inRange(current + step))) {
                d.sync = true;
                d.reason = SyncReason::Overflow;
            }
            if (writes_rsp) {
                d.trackedWrite = true;
                // RET imm has a separate adjustment action even when its
                // logical RSP is tracked. The implicit return-address pop
                // remains absorbed; the immediate operand is functional.
                d.absorbedUpdate = !(ret_imm &&
                    inst->staticInst->microopRole() == MicroopRole::Add);
                d.increment = step;
            }
            return d;
        }

        const int64_t imm = int64_t(macro->immediate());
        if ((kind == MacroopKind::AddImmediate ||
             kind == MacroopKind::SubImmediate) &&
            env.reg == X86ISA::int_reg::_RspIdx && env.dataSize == 8 &&
            tracksImmediate(imm)) {
            const int64_t step = kind == MacroopKind::AddImmediate ? imm : -imm;
            if (!inRange(step)) {
                d.fallback = first;
                d.sync = first && current != 0;
                d.reason = d.sync ? SyncReason::Unsupported : SyncReason::None;
                return d;
            }
            if (first && !inRange(current + step)) {
                d.sync = true;
                d.reason = SyncReason::Overflow;
            }
            if (writes_rsp) {
                d.trackedWrite = true;
                d.increment = step;
            }
            return d;
        }

        if (kind == MacroopKind::Lea && env.reg == X86ISA::int_reg::_RspIdx &&
            env.dataSize == 8 && env.addressSize == 8 &&
            X86ISA::isStackPointer(env.base) &&
            env.index == X86ISA::int_reg::T0 && macro->displacement() == 0) {
            d.trackedWrite = writes_rsp;
            return d;
        }

        // These operations can consume the logical RSP without making a new
        // physical base. RSP destinations instead take the conservative path.
        if (!writes_rsp &&
            (kind == MacroopKind::RegisterMove || kind == MacroopKind::Lea ||
             kind == MacroopKind::MemoryMove))
            return d;

        // Synchronize once at the beginning of an unsupported macro, before
        // any member of a shared allocation group can be admitted.
        d.fallback = group || (!first && current != 0 && use.any());
    } else {
        d.fallback = use.any();
    }
    if (d.fallback && current != 0) {
        d.sync = true;
        d.reason = SyncReason::Unsupported;
    }
    return d;
}

DynInstPtr
StackEngine::makeSync(const DynInstPtr &before, SyncReason reason)
{
    static StaticInstPtr operation = new StackSyncInst();
    DynInst::Arrays arrays{};
    arrays.numSrcs = arrays.numDests = 1;
    DynInstPtr inst = new (arrays) DynInst(arrays, operation, nullptr,
        before->pcState(), before->pcState(), before->seqNum - 1, before->cpu);
    inst->setTid(before->threadNumber);
    inst->setThreadState(before->thread);
    inst->fetchTick = before->fetchTick;
    inst->stageDemand.frontendUnits = 0;
    inst->stageDemand.idqUnits = 0;
    inst->stackSync = true;
    inst->stackSourceDelta = offset(before->threadNumber);
    DPRINTF(StackEngine,
            "[tid:%u] [sn:%llu] create sync before [sn:%llu] PC:%s delta=%lld reason=%u\n",
            inst->threadNumber, inst->seqNum, before->seqNum,
            before->pcState(), inst->stackSourceDelta, unsigned(reason));
    inst->setNotAnInst();
    before->cpu->insertInstBefore(inst, before);
    noteSyncCreated(reason);
    return inst;
}

void
StackEngine::record(ThreadID tid, InstSeqNum sequence, int64_t value)
{
    auto &s = threads.at(tid);
    assert(s.history.empty() || s.history.back().sequence < sequence);
    DPRINTF(StackEngine, "[tid:%u] [sn:%llu] delta %lld -> %lld\n",
            tid, sequence, s.offset(), value);
    s.history.push_back({sequence, value});
}

void
StackEngine::squash(ThreadID tid, InstSeqNum through, bool branch)
{
    auto &s = threads.at(tid);
    const int64_t before = s.offset();
    while (!s.history.empty() && s.history.back().sequence > through)
        s.history.pop_back();
    if (branch)
        ++stats.branchRestores;
    else
        ++stats.otherRestores;
    DPRINTF(StackEngine,
            "[tid:%u] squash through [sn:%llu] delta %lld -> %lld branch=%u\n",
            tid, through, before, s.offset(), branch);
}

void
StackEngine::retire(ThreadID tid, InstSeqNum through)
{
    auto &s = threads.at(tid);
    while (!s.history.empty() && s.history.front().sequence <= through) {
        const auto &point = s.history.front();
        DPRINTF(StackEngine, "[tid:%u] [sn:%llu] committed delta %lld -> %lld\n",
                tid, point.sequence, s.committed, point.offset);
        s.committed = point.offset;
        s.history.pop_front();
    }
}

void
StackEngine::reset(ThreadID tid)
{
    threads.at(tid) = ThreadState{};
}

void
StackEngine::noteSyncCreated(SyncReason reason)
{
    ++stats.syncCreated;
    if (reason == SyncReason::Overflow) ++stats.overflowSync;
    if (reason == SyncReason::Unsupported) ++stats.unsupportedSync;
}

} // namespace gem5::o3
