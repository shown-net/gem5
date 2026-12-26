// SPDX-License-Identifier: BSD-3-Clause
// SPR policy runs once after functional expansion, before cache publication.
#include "arch/x86/instruction_action.hh"

#include <algorithm>

extern "C" {
#include <xed/xed-interface.h>
}

#include "arch/x86/insts/decode_fault.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"

namespace gem5::X86ISA
{

void
MacroopBase::bindLayout(SprLayout layout)
{
    if (operands.stackSize == 8 && operands.dataSize == 8) {
        switch (macroopInfo) {
          case MacroopKind::CallImmediate:
            nearStackInfo = NearStackControl::DirectCall;
            decodeCost.dsbSlots = 2;
            break;
          case MacroopKind::CallRegister:
            nearStackInfo = NearStackControl::RegisterCall;
            decodeCost.dsbSlots = 2;
            break;
          case MacroopKind::CallMemory:
          case MacroopKind::CallPcRelative:
            nearStackInfo = NearStackControl::MemoryCall;
            decodeCost.dsbSlots = 3;
            break;
          case MacroopKind::Return:
            nearStackInfo = NearStackControl::Return;
            decodeCost.dsbSlots = 1;
            break;
          case MacroopKind::ReturnImmediate:
            nearStackInfo = NearStackControl::ReturnImmediate;
            decodeCost.dsbSlots = 3;
            break;
          default:
            break;
        }
        flags[IsStackRegAllocation] = layout == SprLayout::Stack;
    }
    flags[IsMicroFusedMemory] = layout == SprLayout::Memory;
    const bool all = isMicroFusedMemory() || isStackRegAllocation() ||
        nearStackInfo == NearStackControl::Return;
    if (all || layout == SprLayout::FirstPair) {
        auto groups = std::make_unique<StaticInstructionGroups>();
        const unsigned count = all ? numMicroops : 2u;
        groups->delivery.push_back({0, count});
        groups->allocation.push_back({0, count, isStackRegAllocation()});
        instructionGroups = std::move(groups);
    }
}

void
X86StaticInst::bindMemberDemand(const StaticInstPtr &instruction,
                                const StaticInst *macro)
{
    // The x87 stack is flattened using committed TOP at rename. Also
    // order explicit environment accesses (e.g. FXSAVE) after MMX.
    auto x87State = [](const RegId &reg) {
        return (reg.is(FloatRegClass) && reg.index() >= float_reg::StackBase) ||
            (reg.is(MiscRegClass) && (reg.index() == misc_reg::X87Top ||
             reg.index() == misc_reg::Ftw || reg.index() == misc_reg::Fsw));
    };
    auto &stackUse = instruction->stackOperands;
    for (int i = 0; i < instruction->numSrcRegs(); ++i) {
        const auto &reg = instruction->srcRegIdx(i);
        stackUse.reads |= isStackPointer(reg);
        if (x87State(reg))
            instruction->setFlag(IsSerializeBefore);
    }
    for (int i = 0; i < instruction->numDestRegs(); ++i) {
        const auto &reg = instruction->destRegIdx(i);
        stackUse.writes |= isStackPointer(reg);
        if (x87State(reg))
            instruction->setFlag(IsSerializeBefore);
    }

    StaticMemberDemand demand;
    bool special = false;
    if (macro && macro->functionalMicroops() == 1) {
        if (macro->isArchitecturalNop()) {
            instruction->setFlag(IsNop);
        } else if (auto *op = dynamic_cast<X86StaticInst *>(instruction.get());
                   op && op->isMicrocodedHint()) {
            // Keep the single NoFault effect. Only delivery expands. The
            // ordinary ALU service supplies latency and arbitrates p6.
            demand.frontendUnits = demand.idqUnits = 5;
            demand.servicePorts = 1u << 6;
            op->executionServiceInfo = ExecutionService::IntegerAlu;
            special = true;
        }
    }
    const auto role = instruction->microopRole();
    const auto stack = macro ? macro->nearStackControl() : NearStackControl::None;
    if (stack != NearStackControl::None) {
        const bool ip = role == MicroopRole::ReadIp;
        const bool immediate = stack == NearStackControl::ReturnImmediate &&
            role == MicroopRole::LoadImmediate;
        const bool direct_call = stack == NearStackControl::DirectCall;
        const bool direct_control = direct_call && instruction->isCall();
        const bool stack_update = instruction->numDestRegs() == 1 &&
            instruction->destRegIdx(0) == int_reg::Rsp &&
            (role == MicroopRole::SubImmediate || role == MicroopRole::AddImmediate);
        if (ip || direct_control || immediate || stack_update) {
            demand.frontendUnits = demand.idqUnits = 0;
            demand.allocationUnits = demand.retirementUnits = 0;
            demand.retirementUops = 0;
            special = true;
        }
        if (ip || direct_control || immediate) {
            demand.robUnits = demand.schedulerUnits = 0;
            demand.schedulerActions = 0;
        }
        if (direct_call && instruction->isStore()) {
            demand.frontendUnits = demand.idqUnits = 2;
            demand.allocationUnits = demand.robUnits = 2;
            demand.retirementUnits = demand.retirementUops = 2;
            demand.schedulerUnits = 2;
            special = true;
        }
    }
    const bool rep = macro && (macro->macroopKind() == MacroopKind::RepCopy ||
                               macro->macroopKind() == MacroopKind::RepStore);
    const bool rep_helper = rep && !instruction->isMemRef() &&
        !instruction->isStoreData() && !instruction->isFirstMicroop() &&
        !instruction->isLastMicroop();
    if (role == MicroopRole::RepControl || role == MicroopRole::RepProgress ||
        role == MicroopRole::RepProgressLine ||
        role == MicroopRole::RepProgressPiece || rep_helper ||
        (rep && instruction->isStoreData())) {
        // A copy line consumes a load and a store slot. The store-data
        // action schedules independently of the address in the same slot.
        // The short path also delivers setup, selection and three pairs
        // of progress operations, including the masked fragments.
        unsigned units = 0;
        if (rep && role == MicroopRole::RepControl)
            units = 4;
        if (role == MicroopRole::RepProgressPiece)
            units = 2;
        demand.frontendUnits = demand.idqUnits = demand.allocationUnits = units;
        demand.robUnits = demand.retirementUnits = demand.retirementUops = units;
        if (!instruction->isStoreData())
            demand.schedulerUnits = demand.schedulerActions = 0;
        special = true;
    }
    const auto divide = instruction->intDivide();
    if (divide.bytes) {
        const unsigned units = divide.bytes == 8 ? 5 : 4;
        demand.encodedSlots = units;
        demand.frontendUnits = demand.idqUnits = units;
        demand.allocationUnits = demand.robUnits = units;
        demand.retirementUnits = demand.retirementUops = units;
        demand.schedulerUnits = 4;
        demand.schedulerActions = 1;
        special = true;
    }
    if (special)
        instruction->memberDemand = std::make_unique<StaticMemberDemand>(demand);
}

InstructionAction::InstructionAction(const Params &p)
    : SimObject(p), action(p.action), width(p.operandBytes),
      nativeService(p.nativeService)
{
    fatal_if(p.form.empty(), "No XED forms for action %s", action);
    fatal_if((!nativeService && p.ports.empty()) ||
             (!nativeService && (!p.interval ||
                (!p.publishAt && p.computations.empty() &&
                 p.edgeInputs.empty()))) ||
             (p.edgeInputs.size() != p.edgeOutputs.size() ||
              p.edgeInputs.size() != p.edgeLatencies.size()) ||
             (!p.edgeInputs.empty() && (nativeService || p.publishAt ||
                                        !p.computations.empty())) ||
             (!p.computations.empty() && (nativeService || p.publishAt)) ||
             ((p.foldedInputCycles || p.foldedIssueCycles) &&
              (!p.computations.empty() ||
               (nativeService && (action != "memory_store_data" ||
                                  p.foldedIssueCycles)))) ||
             p.computations.size() != p.computationPublishAt.size(),
             "Invalid instruction action %s.%s", p.form.front(), action);
    timing.unit = p.unit;
    timing.shared = p.shared;
    timing.interval = p.interval;
    timing.executionCycles = p.executionCycles;
    timing.foldedInputCycles = p.foldedInputCycles;
    timing.foldedIssueCycles = p.foldedIssueCycles;
    timing.publishAt = p.publishAt;
    timing.edgeInputs = p.edgeInputs;
    timing.edgeOutputs = p.edgeOutputs;
    timing.edgeLatencies = p.edgeLatencies;
    timing.computations = p.computations;
    timing.computationPublishAt = p.computationPublishAt;
    for (unsigned port : p.ports) {
        fatal_if(port >= 12, "Invalid instruction port %u", port);
        timing.ports |= 1u << port;
    }
}

static void
bindActions(const StaticInstPtr &si, const Encoding &mach_inst,
            const std::vector<const InstructionAction *> *rules)
{
    const unsigned count = si->functionalMicroops();
    const auto first_op = count && si->isMacroop() ? si->fetchMicroop(0) : si;
    const bool fault_only = si->isInvalid() ||
        dynamic_cast<const DecodeFaultInst *>(si.get()) ||
        si->getName() == "ud2" ||
        (count == 1 && first_op->getName() == "fault");
    for (unsigned i = 0; i < count; ++i) {
        auto op = si->isMacroop() ? si->fetchMicroop(i) : si;
        fatal_if(op->executionService() == ExecutionService::Unbound,
                 "X86 action %s has no execution service", op->getName());
        if (!rules || fault_only)
            continue;
        const InstructionAction *selected = nullptr;
        for (const auto *rule : *rules) {
            if ((op->executionActionRole() != rule->action &&
                 op->getName() != rule->action) ||
                (rule->width && rule->width != mach_inst.opSize))
                continue;
            fatal_if(selected && rule->width == selected->width,
                     "Ambiguous SPR actions %s and %s for %s member %u",
                     selected->action, rule->action, si->getName(), i);
            if (!selected || rule->width)
                selected = rule;
        }
        if (!selected)
            continue;
        const auto &t = selected->timing;
        // Rename produces zero-idiom outputs without reading operands or
        // issuing an execution action, so ordinary input edges do not apply.
        if (op->isZeroIdiom() && !t.edgeInputs.empty())
            continue;
        if (selected->nativeService) {
            fatal_if(t.foldedInputCycles &&
                     (op->executionService() != ExecutionService::StoreData ||
                      op->numSrcRegs() > 64),
                     "Bad native folded-input binding for %s", op->getName());
            op->nativeServiceTiming = &t;
            continue;
        }
        fatal_if(op->numSrcRegs() > 64 || op->isMemRef() ||
                 op->isControl() || op->isNonSpeculative(),
                 "Invalid operand timing for %s", selected->action);
        auto bound = std::make_unique<BoundInstructionAction>(
            t, op->numSrcRegs(), op->numDestRegs(),
            op->functionalComputations(), op->functionalOperandRoles());
        op->actionTiming = std::move(bound);
    }
}

static bool
localLoadResult(const StaticInstPtr &load, const StaticInstPtr &consumer)
{
    if (!load->isLoad() || load->isDataPrefetch() || load->numDestRegs() != 1)
        return false;
    const auto &result = load->destRegIdx(0);
    if ((!result.is(IntRegClass) && !result.is(FloatRegClass)) ||
        !result.regClass().isInstructionTemporary(result) ||
        result.getNumPinnedWrites() || load->destBitMask(0) != ~uint64_t(0))
        return false;
    for (unsigned src = 0; src < load->numSrcRegs(); ++src)
        if (load->srcRegIdx(src) == result)
            return false;
    for (unsigned src = 0; src < consumer->numSrcRegs(); ++src)
        if (consumer->srcRegIdx(src) == result)
            return true;
    return false;
}

// All members of a static expansion share the same XED form. Resolve
// their group boundaries here, once per decoder entry, so delivery,
// allocation, DSB occupancy and retirement see the same ranges.
static void
bindMacroTiming(const StaticInstPtr &inst)
{
    const auto *macro = dynamic_cast<const MacroopBase *>(inst.get());
    if (!macro)
        return;
    using Trait = StaticInst::TimingTrait;
    const auto &id = macro->getExtMachInst();
    const unsigned count = macro->functionalMicroops();
    if (id.iform == XED_IFORM_CLFLUSH_MEMmprefetch && count == 2)
        inst->timingTrait = Trait::CacheLineFlush;
    if (id.opSize == 4 || id.opSize == 8) {
        if (id.iform == XED_IFORM_CMPXCHG_LOCK_MEMv_GPRv && count == 7)
            inst->timingTrait = Trait::LockedCompareExchange;
        if (id.iform == XED_IFORM_XADD_LOCK_MEMv_GPRv && count == 6)
            inst->timingTrait = Trait::LockedAdd;
        if (id.iform == XED_IFORM_XCHG_MEMv_GPRv && count == 5)
            inst->timingTrait = Trait::Exchange;
    }

    const auto &env = macro->boundOperands();
    const bool indexed = env.index != int_reg::T0;
    const bool memoryAdd = id.iform == XED_IFORM_ADD_MEMv_GPRv ||
        id.iform == XED_IFORM_ADD_MEMv_IMMb ||
        id.iform == XED_IFORM_ADD_MEMv_IMMz;
    const bool memoryInc = id.iform == XED_IFORM_INC_MEMv;
    const bool saveMxcsr = id.iform == XED_IFORM_STMXCSR_MEMd;
    if ((env.dataSize == 4 || env.dataSize == 8) && count == 4 &&
        (memoryAdd || memoryInc || saveMxcsr)) {
        // All three pair the two write members. Only ADD also pairs
        // the read at delivery and splits it for indexed allocation.
        // STMXCSR has two distinct status actions before the write.
        auto groups = std::make_unique<StaticInstructionGroups>();
        if (memoryAdd) {
            groups->delivery.push_back({0, 2});
            if (!indexed)
                groups->allocation.push_back({0, 2});
        }
        groups->delivery.push_back({2, 2});
        groups->allocation.push_back({2, 2});
        inst->instructionGroups = std::move(groups);
    } else if (env.dataSize == 8 && indexed && inst->instructionGroups &&
               (id.iform == XED_IFORM_CMP_MEMv_IMMb ||
                id.iform == XED_IFORM_CMP_MEMv_IMMz ||
                id.iform == XED_IFORM_TEST_MEMv_IMMz_F7r0)) {
        auto groups = std::make_unique<StaticInstructionGroups>();
        groups->delivery = inst->instructionGroups->delivery;
        inst->instructionGroups = std::move(groups);
    }

    if (!inst->instructionGroups)
        return;
    const auto validate = [&](const auto &groups) {
        unsigned end = 0;
        for (const auto &group : groups) {
            fatal_if(!group.count || group.first < end ||
                     group.first >= count || group.count > count - group.first,
                     "Invalid member groups for %s", inst->getName());
            end = group.first + group.count;
        }
    };
    validate(inst->instructionGroups->delivery);
    validate(inst->instructionGroups->allocation);
}

static void
bindInternalLoadValue(const StaticInstPtr &inst)
{
    if (!inst->isMacroop())
        return;

    // REP's scalar path loads one value for its following store. The
    // allocation belongs to each dynamically expanded load. The block-copy
    // paths use functional fragments to carry the cache-line data.
    if (inst->macroopKind() == MacroopKind::RepCopy) {
        for (unsigned i = 0; i + 1 < inst->functionalMicroops(); ++i) {
            const auto load = inst->fetchMicroop(i);
            const auto store = inst->fetchMicroop(i + 1);
            if (!store->isStore() || !localLoadResult(load, store))
                continue;
            load->temporaryDemand = std::make_unique<StaticTemporaryDemand>(
                StaticTemporaryDemand{0, std::nullopt});
            store->temporaryDemand = std::make_unique<StaticTemporaryDemand>(
                StaticTemporaryDemand{std::nullopt, load->destRegIdx(0)});
        }
        return;
    }

    // The load result of a fused scalar operation remains private to the
    // allocation group. Other functional scratch values carry no PRF charge.
    if (!inst->isMicroFusedMemory() || inst->functionalMicroops() != 2)
        return;
    const auto load = inst->fetchMicroop(0);
    const auto alu = inst->fetchMicroop(1);
    if ((alu->opClass() != IntAluOp && !alu->isFloating()) ||
        alu->isMemRef() || alu->isControl() || alu->isNonSpeculative() ||
        !localLoadResult(load, alu))
        return;
    inst->internalLoadValue = std::make_unique<StaticInternalLoadValue>(
        StaticInternalLoadValue{load->destRegIdx(0), 0});
}


static void
bindDecodeCost(const StaticInstPtr &inst, bool micro_branch)
{
    // XED determines declared flows. Only an internal control member
    // outside an architectural branch can imply another MS sequence.
    using Microcode = StaticInst::Microcode;
    auto &cost = inst->decodeCost;
    if (const auto *op = dynamic_cast<const X86StaticInst *>(inst.get())) {
        const auto &id = op->machInst;
        if (op->isMicrocodedHint() || id.iclass == XED_ICLASS_CPUID ||
            id.iclass == XED_ICLASS_CLD ||
            (id.iform == XED_IFORM_CMPXCHG_LOCK_MEMv_GPRv && id.opSize == 4) ||
            ((id.repeatEqual || id.repeatNotEqual) &&
             id.category == XED_CATEGORY_STRINGOP)) {
            cost.microcode = Microcode::Declared;
        } else if (micro_branch && !op->isArchitecturalBranch()) {
            cost.microcode = Microcode::Inferred;
        }
        cost.prefixOps = id.iclass == XED_ICLASS_CLD ||
            op->macroopKind() == MacroopKind::RepCopy ||
            op->macroopKind() == MacroopKind::RepStore;
        if (id.iclass == XED_ICLASS_PAUSE)
            inst->timingTrait = StaticInst::TimingTrait::ArchitecturalPause;
    }
    if (!inst->isMacroop())
        return;
    const auto count = inst->functionalMicroops();
    const bool sequenced = inst->usesMicrocodeService();
    const auto prefix = sequenced ? cost.prefixOps : count;
    unsigned mite = 0, dsb = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (inst->instructionGroups) {
            const auto &groups = inst->instructionGroups->delivery;
            const auto group = std::find_if(groups.begin(), groups.end(),
                [i](auto g) { return i >= g.first && i - g.first < g.count; });
            if (group != groups.end() && group->count > 1) {
                if (i == group->first) {
                    mite += i < prefix;
                    ++dsb;
                }
                continue;
            }
        }
        const auto &demand = inst->fetchMicroop(i)->memberDemand;
        if (i < prefix)
            mite += demand ? demand->frontendUnits : 1;
        dsb += demand ? demand->encodedSlots : 1;
    }
    cost.miteUnits = std::max(1u, mite);
    cost.firstDecoder = mite > 1;
    if (inst->macroopKind() == MacroopKind::RepCopy ||
        inst->macroopKind() == MacroopKind::RepStore)
        cost.dsbSlots = cost.miteUnits;
    else if (sequenced)
        cost.dsbSlots = std::max(1u, prefix);
    else if (inst->nearStackControl() == NearStackControl::None)
        cost.dsbSlots = dsb;
}

bool
spr::allowsBufferedStores(const StaticInst &inst)
{
    const auto *op = dynamic_cast<const X86StaticInst *>(&inst);
    if (!op || op->machInst.mode.submode != SixtyFourBitMode)
        return false;
    // SDM Vol. 2, SYSCALL / SYSRET: prior execution must complete but
    // prior stores need not be globally visible. SWAPGS and POPFQ update
    // local state and are not serializing instructions (Vol. 3A, 11.3).
    switch (op->machInst.iclass) {
      case XED_ICLASS_SYSCALL:
        return true;
      case XED_ICLASS_SYSRET:
      case XED_ICLASS_SYSRET64:
        return op->machInst.mode.cpl == 0 && op->machInst.opSize == 8;
      // CLI changes interrupt eligibility and STAC/CLAC change access
      // checks locally. Keep ROB-head authorization and fault draining
      // without waiting for unrelated buffered WB stores.
      case XED_ICLASS_STAC:
      case XED_ICLASS_CLAC:
      case XED_ICLASS_CLI:
      case XED_ICLASS_SWAPGS:
        return op->machInst.mode.cpl == 0;
      case XED_ICLASS_POPFQ:
        return true;
      default:
        return false;
    }
}

void
spr::bind(const StaticInstPtr &si, const Encoding &emi, bool standardForm,
          const std::vector<const InstructionAction *> *rules)
{
    if (standardForm && emi.iform == emi.rawIform) {
        if (emi.iclass == XED_ICLASS_MFENCE)
            si->timingTrait = StaticInst::TimingTrait::ArchitecturalFullFence;
        else if (emi.iclass == XED_ICLASS_LFENCE)
            si->timingTrait = StaticInst::TimingTrait::ArchitecturalLoadFence;
        else if (emi.iclass == XED_ICLASS_SFENCE)
            si->timingTrait = StaticInst::TimingTrait::ArchitecturalStoreFence;
        else if (emi.iclass == XED_ICLASS_RDTSC)
            si->timingTrait = StaticInst::TimingTrait::TimestampRead;
        else if (emi.iclass == XED_ICLASS_RDTSCP)
            si->timingTrait = StaticInst::TimingTrait::OrderedTimestamp;
    }
    bool micro_branch = false;
    if (si->isMacroop()) {
        bindMacroTiming(si);
        for (unsigned i = 0; i < si->functionalMicroops(); ++i) {
            const auto member = si->fetchMicroop(i);
            X86StaticInst::bindMemberDemand(member, si.get());
            micro_branch |= member->isMicrocodeControl();
            si->stackOperands.reads |= member->stackOperands.reads;
            si->stackOperands.writes |= member->stackOperands.writes;
        }
    } else {
        X86StaticInst::bindMemberDemand(si, nullptr);
    }
    bindActions(si, emi, rules);
    bindInternalLoadValue(si);
    bindDecodeCost(si, micro_branch);
}

} // namespace gem5::X86ISA
