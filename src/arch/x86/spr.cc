// SPDX-License-Identifier: BSD-3-Clause
// SPR policy runs once after functional expansion, before cache publication.
#include "arch/x86/instruction_action.hh"

#include <algorithm>

extern "C" {
#include <xed/xed-interface.h>
}

#include "arch/x86/insts/decode_fault.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/insts/microfpop.hh"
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
                                const StaticInst *macro, int index)
{
    // Only constant stack movements and the unconditional C1 clear can
    // bypass the fixed-register scoreboard. Other environment operations
    // (including save/restore) still need the committed register state.
    auto x87State = [](const RegId &reg) {
        return (reg.is(FloatRegClass) && reg.index() >= float_reg::StackBase) ||
            (reg.is(MiscRegClass) && (reg.index() == misc_reg::X87Top ||
             reg.index() == misc_reg::Ftw || reg.index() == misc_reg::Fsw));
    };
    auto *x86 = dynamic_cast<X86StaticInst *>(instruction.get());
    using Op = spr::Operation;
    const bool emptyMmx = x86 && x86->semantics().op == Op::EndMmx;
    if (emptyMmx && x86->isLastMicroop()) {
        x86->renameX87 = true;
        x86->flags[IsSerializeAfter] = false;
        x86->flags[IsSerializing] = false;
        x86->flags[IsNonSpeculative] = false;
    }
    if (x86 && x86->isArchitecturalX87()) {
        const auto *fp = dynamic_cast<const FpOp *>(x86);
        const bool sign = x86->semantics().op == Op::FpSign;
        bool eligible = true;
        for (int i = 0; i < x86->numDestRegs(); ++i) {
            const auto &reg = x86->destRegIdx(i);
            if (reg.is(MiscRegClass)) {
                eligible &= fp && ((fp->stackAdjustment() &&
                    (reg.index() == misc_reg::X87Top ||
                     reg.index() == misc_reg::Ftw)) ||
                    (sign && reg.index() == misc_reg::Fsw));
            }
        }
        for (int i = 0; i < x86->numSrcRegs(); ++i) {
            const auto &reg = x86->srcRegIdx(i);
            if (reg.is(MiscRegClass) && x87State(reg))
                eligible &= fp && (fp->stackAdjustment() || sign);
        }
        if (eligible) {
            x86->renameX87 = true;
            x86->x87Adjustment = fp ? fp->stackAdjustment() : 0;
            if (fp && (fp->stackAdjustment() || sign)) {
                x86->flags[IsSerializeAfter] = false;
                x86->flags[IsSerializing] = false;
                x86->flags[IsNonSpeculative] = false;
            }
        }
    }
    auto &stackUse = instruction->stackOperands;
    for (int i = 0; i < instruction->numSrcRegs(); ++i) {
        const auto &reg = instruction->srcRegIdx(i);
        stackUse.reads |= isStackPointer(reg);
        if (x87State(reg) && !(x86 && x86->renameX87))
            instruction->setFlag(IsSerializeBefore);
    }
    for (int i = 0; i < instruction->numDestRegs(); ++i) {
        const auto &reg = instruction->destRegIdx(i);
        stackUse.writes |= isStackPointer(reg);
        if (x87State(reg) && !(x86 && x86->renameX87))
            instruction->setFlag(IsSerializeBefore);
    }

    StaticMemberDemand demand;
    bool special = false;
    if (emptyMmx) {
        // The tag work shares the FP move paths. Aligning the upper
        // mask uses the shift path before the final publication.
        const bool shift =
            x86->executionService() == ExecutionService::IntegerShift;
        x86->intExecutionFamilyInfo = IntExecutionFamily::None;
        x86->executionServiceInfo = shift ? ExecutionService::IntegerShift :
                                            ExecutionService::FpMove;
        demand.servicePorts = shift ? 1u << 6 : (1u << 0) | (1u << 5);
        special = true;
    }
    if (x86 && macro && x86->isArchitecturalX87()) {
        const unsigned count = macro->functionalMicroops();
        const auto code = x86->machInst.iclass;
        const bool last = x86->isLastMicroop();
        const bool load = code == XED_ICLASS_FLD && count >= 2 && last &&
            macro->fetchMicroop(count - 2)->isLoad() &&
            (count == 2 || macro->fetchMicroop(0)->microopRole() ==
             MicroopRole::ReadIp);
        const bool pop = code == XED_ICLASS_FSTP && count >= 2 && last &&
            macro->fetchMicroop(count - 2)->isStoreData();
        constexpr uint16_t p0 = 1u, p5 = 1u << 5;
        if (load || pop || (code == XED_ICLASS_FLDZ && !last)) {
            // FLD's load already produces the data. Pop only changes the
            // stack map, after the store, so a fault never pops the stack.
            // Keep functional dependencies and exception order.
            demand.encodedSlots = demand.deliveryUnits = 0;
            demand.allocationUnits = demand.robUnits = 0;
            demand.retirementUnits = demand.retirementUops = 0;
            demand.schedulerUnits = demand.schedulerActions = 0;
            x86->executionServiceInfo = ExecutionService::Functional;
            special = true;
        } else if (code == XED_ICLASS_FLD1 || code == XED_ICLASS_FLDZ ||
                   (count == 1 && (code == XED_ICLASS_FLD ||
                    code == XED_ICLASS_FST || code == XED_ICLASS_FSTP ||
                    code == XED_ICLASS_FCHS || code == XED_ICLASS_FABS))) {
            x86->executionServiceInfo = ExecutionService::FpMove;
            demand.servicePorts = code == XED_ICLASS_FLD1 ? (last ? p5 : p0) :
                code == XED_ICLASS_FCHS || code == XED_ICLASS_FABS ?
                p0 : p0 | p5;
            special = true;
        } else if (x86->executionService() == ExecutionService::FpMultiply ||
                   x86->executionService() == ExecutionService::FpAdd) {
            demand.servicePorts =
                x86->executionService() == ExecutionService::FpAdd ? p5 : p0;
            special = true;
        }
    }
    if (macro && macro->functionalMicroops() == 1) {
        if (macro->isArchitecturalNop()) {
            instruction->setFlag(IsNop);
        } else if (auto *op = dynamic_cast<X86StaticInst *>(instruction.get());
                   op && op->isMicrocodedHint()) {
            // Keep the single NoFault effect. Only delivery expands. The
            // ordinary ALU service supplies latency and arbitrates p6.
            demand.deliveryUnits = 5;
            demand.servicePorts = 1u << 6;
            op->executionServiceInfo = ExecutionService::IntegerAlu;
            special = true;
        }
    }
    const auto role = instruction->microopRole();
    if (x86 && x86->semantics().op == Op::Address &&
        (x86->executionService() == ExecutionService::IntegerAlu ||
         x86->executionService() == ExecutionService::ComplexAddress)) {
        if (x86->machInst.ipRelative) {
            demand.servicePorts = 1u << 1;
            special = true;
        } else if (x86->machInst.addressScale > 1) {
            // A scaled index uses three lanes even with a displacement.
            // The 5/11 contribution overlaps a saturated GPR-to-XMM move
            // path, so steer it to the other lane in the shared counter.
            demand.servicePorts = (1u << 0) | (1u << 6) | (1u << 11);
            special = true;
        }
    }
    if (role == MicroopRole::LoadImmediate && macro) {
        // Immediate stores and the DF mask of STD/CLD use an internal
        // temporary. The constant has no independent pipeline action.
        const auto *root = dynamic_cast<const MacroopBase *>(macro);
        const bool store = root && root->getExtMachInst().iclass == XED_ICLASS_MOV &&
            root->semantics().first == spr::OperandKind::Memory &&
            root->semantics().second == spr::OperandKind::Immediate;
        if (store || (root && root->semantics().writesDirection())) {
            demand.encodedSlots = demand.deliveryUnits = 0;
            demand.allocationUnits = demand.retirementUnits = 0;
            demand.robUnits = demand.retirementUops = 0;
            demand.schedulerUnits = demand.schedulerActions = 0;
            special = true;
        }
    }
    if (x86 && macro && (x86->isFirstMicroop() || x86->isLastMicroop()) &&
        x86->semantics().writesDirection()) {
        // The old direction is read on the flag path. Only the final
        // update also carries an embedded mask slot.
        if (x86->isFirstMicroop()) {
            demand.servicePorts = 1u << 6;
        } else {
            demand.servicePorts = (1u << 1) | (1u << 5) | (1u << 11);
            demand.deliveryUnits = 2;
            demand.allocationUnits = demand.robUnits = 2;
            demand.retirementUnits = demand.retirementUops = 2;
        }
        special = true;
    }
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
            demand.deliveryUnits = 0;
            demand.allocationUnits = demand.retirementUnits = 0;
            demand.retirementUops = 0;
            special = true;
        }
        if (ip || direct_control || immediate) {
            demand.robUnits = demand.schedulerUnits = 0;
            demand.schedulerActions = 0;
        }
        if (direct_call && instruction->isStore()) {
            // Call-next materializes the PC without steering a target.
            if (!instruction->isStoreData() &&
                !macro->isDirectCallToNextInstruction())
                demand.targetPort = 6;
            demand.deliveryUnits = 2;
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
        demand.deliveryUnits = demand.allocationUnits = units;
        demand.robUnits = demand.retirementUnits = demand.retirementUops = units;
        if (!instruction->isStoreData())
            demand.schedulerUnits = demand.schedulerActions = 0;
        special = true;
    }
    const auto divide = instruction->intDivide();
    if (divide.bytes) {
        const unsigned units = divide.bytes == 8 ? 5 : 4;
        demand.encodedSlots = units;
        demand.deliveryUnits = units;
        demand.allocationUnits = demand.robUnits = units;
        demand.retirementUnits = demand.retirementUops = units;
        demand.schedulerUnits = 4;
        demand.schedulerActions = 1;
        special = true;
    }
    if (macro && macro->decodeCost.ordering != OrderingForm::None) {
        if (index >= 0) {
            demand.ordered = orderingWork(macro->decodeCost.ordering, index);
        } else {
            // RIP-relative address and immediate helpers are functional
            // inputs of the ordered sequence. An integer grant would wait
            // forever for a port on a member with zero issue actions.
            if (x86) {
                x86->intExecutionFamilyInfo = IntExecutionFamily::None;
                x86->executionServiceInfo = ExecutionService::Functional;
            }
            demand.encodedSlots = demand.deliveryUnits = 0;
            demand.allocationUnits = demand.robUnits = 0;
            demand.schedulerUnits = demand.schedulerActions = 0;
            demand.retirementUnits = demand.retirementUops = 0;
        }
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
        // The execution port class also includes carry arithmetic.
        // Use the decoded operation and member dataflow instead.
        const bool shift = mach_inst.category == XED_CATEGORY_SHIFT ||
            mach_inst.category == XED_CATEGORY_ROTATE ||
            mach_inst.iclass == XED_ICLASS_SHLX ||
            mach_inst.iclass == XED_ICLASS_SHRX ||
            mach_inst.iclass == XED_ICLASS_SARX ||
            mach_inst.iclass == XED_ICLASS_RORX;
        const bool store = op->executionService() == ExecutionService::StoreData;
        if (store || (shift && !op->isMemRef())) {
            for (unsigned src = 0; src < op->numSrcRegs() && src < 64; ++src)
                if (op->srcRegIdx(src).is(IntRegClass))
                    op->fullValueInputs |= uint64_t(1) << src;
        }
        const auto role = op->executionActionRole();
        if (role.empty())
            continue;
        const InstructionAction *selected = nullptr;
        for (const auto *rule : *rules) {
            if (role != rule->action ||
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
        if (op->fullValueInputs && !bound->foldedInputCycles)
            bound->foldedInputCycles = 2;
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
    const unsigned count = macro->functionalMicroops();
    const auto &env = macro->boundOperands();
    const bool indexed = env.index != int_reg::T0;
    const auto &facts = macro->semantics();
    using Op = spr::Operation;
    const bool memoryArithmetic =
        (facts.op == Op::Add || facts.op == Op::Sub) &&
        facts.first == spr::OperandKind::Memory;
    if (!inst->instructionGroups &&
        inst->macroopKind() != MacroopKind::RepCopy &&
        inst->macroopKind() != MacroopKind::RepStore) {
        // Group the address and data of each ordinary write. The load and
        // consuming ALU may decode together but split at allocation.
        for (unsigned i = 1; i < count; ++i) {
            if (!inst->fetchMicroop(i - 1)->isStoreAddress() ||
                !inst->fetchMicroop(i)->isStoreData())
                continue;
            auto groups = std::make_unique<StaticInstructionGroups>();
            if (memoryArithmetic && i >= 3 && inst->fetchMicroop(i - 3)->isLoad() &&
                (env.dataSize == 4 || env.dataSize == 8)) {
                groups->delivery.push_back({i - 3, 2});
                if (!indexed)
                    groups->allocation.push_back({i - 3, 2});
            }
            groups->delivery.push_back({i - 1, 2});
            groups->allocation.push_back({i - 1, 2});
            inst->instructionGroups = std::move(groups);
            break;
        }
    } else if (env.dataSize == 8 && indexed && inst->instructionGroups &&
               (facts.op == Op::Compare || facts.op == Op::Test) &&
               facts.memoryImmediate()) {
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
        const bool farReturn =
            spr::userReturn(*op) != spr::UserReturn::None;
        const auto &facts = op->semantics();
        cost.waitForReturn = farReturn;
        if (facts.separateMicrocodeEntry()) {
            cost.setupCycles = facts.op == spr::Operation::EndMmx ? 2 : 1;
            cost.returnCycles = 2;
        }
        if (op->isMicrocodedHint() || facts.op == spr::Operation::CpuId || farReturn ||
            spr::userSystemCall(*op) ||
            facts.separateMicrocodeEntry() || id.iclass == XED_ICLASS_RDPMC ||
            ((id.repeatEqual || id.repeatNotEqual) &&
             id.category == XED_CATEGORY_STRINGOP)) {
            cost.microcode = Microcode::Declared;
        } else if (micro_branch && !op->isArchitecturalBranch()) {
            cost.microcode = Microcode::Inferred;
        }
        // The old DF read and mask update form one three-slot MS
        // packet, including when DF already has the requested value.
        cost.prefixOps = farReturn ||
            op->macroopKind() == MacroopKind::RepCopy ||
            op->macroopKind() == MacroopKind::RepStore;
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
        if (i < prefix) {
            if (cost.ordering != OrderingForm::None && demand)
                mite += demand->ordered.uncached;
            else
                mite += demand ? demand->deliveryUnits : 1;
        }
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
spr::userSystemCall(const StaticInst &inst)
{
    const auto *op = dynamic_cast<const X86StaticInst *>(&inst);
    return op && op->isMacroop() && op->machInst.iclass == XED_ICLASS_SYSCALL &&
           op->machInst.mode.submode == SixtyFourBitMode &&
           op->machInst.mode.cpl == 3;
}

spr::UserReturn
spr::userReturn(const StaticInst &inst)
{
    const auto *op = dynamic_cast<const X86StaticInst *>(&inst);
    if (!op || op->machInst.mode.submode != SixtyFourBitMode ||
        op->machInst.mode.cpl != 3)
        return UserReturn::None;
    const auto &id = op->machInst;
    if (id.iclass == XED_ICLASS_IRETQ)
        return UserReturn::Interrupt;
    if (id.iform == XED_IFORM_RET_FAR && id.opSize == 8)
        return UserReturn::Far;
    return UserReturn::None;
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
    if (standardForm && emi.iform == emi.rawIform)
        si->decodeCost.ordering = emi.semantics.ordering;
    bool micro_branch = false;
    if (si->isMacroop()) {
        bindMacroTiming(si);
        int logical = 0;
        for (unsigned i = 0; i < si->functionalMicroops(); ++i) {
            const auto member = si->fetchMicroop(i);
            const auto role = member->microopRole();
            const bool helper = role == MicroopRole::ReadIp ||
                (lockedSequence(si->decodeCost.ordering) &&
                 role == MicroopRole::LoadImmediate);
            X86StaticInst::bindMemberDemand(member, si.get(),
                                            helper ? -1 : logical++);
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
