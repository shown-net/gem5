// SPDX-License-Identifier: BSD-3-Clause
// Evaluate gem5's own x86 functional micro-ops on the drained HANDOFF.
// The real worker and its RAM stay untouched until KVM resumes.

#include "arch/x86/kvm/warmup_exec.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <utility>

#include "arch/x86/decoder.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/isa.hh"
#include "arch/x86/pcstate.hh"
#include "cpu/exec_context.hh"
#include "cpu/regfile.hh"
#include "cpu/static_inst.hh"
#include "cpu/thread_context.hh"

namespace gem5::X86ISA::warmup
{
namespace
{

// Use architectural control flow, not the branch micro-ops inside REP.
// As in O3, a conditional resolving to the sequential PC is fallthrough.
Kind
branchKind(const StaticInst &inst, Addr sequential, Addr next)
{
    fatal_if(inst.isArchitecturalFarBranch(),
             "Far control transfer during functional warmup");
    if (inst.isArchitecturalConditionalBranch())
        return next == sequential ? Kind::ConditionalFallthrough :
                                    Kind::ConditionalTaken;
    if (inst.isArchitecturalNearReturn())
        return Kind::Return;
    const bool indirect = inst.isArchitecturalNearIndirectBranch();
    if (inst.isArchitecturalNearCall())
        return indirect ? Kind::IndirectCall : Kind::Call;
    return indirect ? Kind::IndirectJump : Kind::Jump;
}

class FunctionalContext : public ExecContext
{
    ThreadContext &thread;
    BaseISA &isa;
    const Resolve &resolve;
    const Input &input;
    const Emit &emit;
    const bool preview;
    std::vector<RegFile> regs;
    std::unordered_map<int, RegVal> misc;
    bool predicate = true, memPredicate = true, rep = false;

    struct Store
    {
        Addr base;
        std::array<uint8_t, 64> bytes{};
        uint64_t written = 0;
        explicit Store(Addr va) : base(va) {}
    };
    // resolve() returns a stable backing pointer while the guest is
    // stopped. A single lookup finds both the writer VA and its bytes.
    // Unmapped inputs have no such identity. Keep them apart by VA.
    std::unordered_map<const uint8_t *, Store> backed;
    std::unordered_map<Addr, Store> unbacked;
    uint64_t instructions = 0;

    void
    transfer(Addr va, unsigned size, uint8_t *data, bool write)
    {
        emit(write ? Kind::Write : Kind::Read, va, size, instructions);
        while (size) {
            const unsigned off = va & 63;
            const auto n = std::min(size, 64 - off);
            const Addr base = va - off;
            const auto *line = resolve(base);
            const uint64_t used = mask(n) << off;
            auto overlay = [&](auto &table, auto key) -> Store * {
                if (write)
                    return &table.try_emplace(key, base).first->second;
                auto it = table.find(key);
                return it == table.end() ? nullptr : &it->second;
            };
            auto *store = line ? overlay(backed, line) :
                                 overlay(unbacked, base);
            fatal_if(store && store->base != base,
                     "Aliased prefix store at VA %#x PC %#x", va, pc.pc());
            if (write) {
                std::memcpy(store->bytes.data() + off, data, n);
                store->written |= used;
            } else {
                uint64_t dirty = store ? (store->written & used) : 0;
                if (dirty == used) {
                    std::memcpy(data, store->bytes.data() + off, n);
                } else {
                    const auto *src = line ? line :
                        input(va, pc.pc(), n, false);
                    fatal_if(!src, "Unknown input PC %#x VA %#x width %u",
                             pc.pc(), va, n);
                    std::memcpy(data, src + off, n);
                    while (dirty) {
                        const unsigned j = std::countr_zero(dirty);
                        data[j - off] = store->bytes[j];
                        dirty &= dirty - 1;
                    }
                }
            }
            data += n;
            va += n;
            size -= n;
        }
    }

    [[noreturn]] void
    unsupported() const
    {
        fatal("Non-local x86 operation at functional PC %#x", pc.pc());
    }

  public:
    PCState pc;

    FunctionalContext(ThreadContext &tc, const Resolve &map,
                      const Input &source, const Emit &observe, bool roi)
        : thread(tc), isa(*tc.getIsaPtr()), resolve(map), input(source),
          emit(observe), preview(roi),
          pc(tc.pcState().instAddr())
    {
        for (unsigned k = 0; k <= CCRegClass; ++k) {
            const auto &cls = *isa.regClasses().at(k);
            auto &file = regs.emplace_back(cls);
            for (RegIndex j = 0; j < cls.numRegs(); ++j)
                tc.getReg(cls[j], file.ptr(j));
        }
    }

    RegVal
    getRegOperand(const StaticInst *inst, int idx) override
    {
        auto r = inst->srcRegIdx(idx).flatten(isa);
        return r.is(InvalidRegClass) ? 0 : regs[r.classValue()].reg(r.index());
    }

    void
    getRegOperand(const StaticInst *inst, int idx, void *value) override
    {
        auto r = inst->srcRegIdx(idx).flatten(isa);
        regs[r.classValue()].get(r.index(), value);
    }

    void *
    getWritableRegOperand(const StaticInst *inst, int idx) override
    {
        auto r = inst->destRegIdx(idx).flatten(isa);
        return regs[r.classValue()].ptr(r.index());
    }

    void
    setRegOperand(const StaticInst *inst, int idx, RegVal value) override
    {
        auto r = inst->destRegIdx(idx).flatten(isa);
        if (!r.is(InvalidRegClass))
            regs[r.classValue()].reg(r.index()) = value;
    }

    void
    setRegOperand(const StaticInst *inst, int idx, const void *value) override
    {
        auto r = inst->destRegIdx(idx).flatten(isa);
        regs[r.classValue()].set(r.index(), value);
    }

    RegVal
    readMiscReg(int idx) override
    {
        auto it = misc.find(idx);
        return it == misc.end() ? thread.readMiscRegNoEffect(idx) : it->second;
    }
    void setMiscReg(int idx, RegVal v) override { misc[idx] = v; }
    RegVal readMiscRegOperand(const StaticInst *inst, int idx) override
    { return readMiscReg(inst->srcRegIdx(idx).index()); }
    void setMiscRegOperand(const StaticInst *inst, int idx, RegVal v) override
    { setMiscReg(inst->destRegIdx(idx).index(), v); }
    const PCStateBase &pcState() const override { return pc; }
    void pcState(const PCStateBase &s) override { pc.update(s); }
    bool readPredicate() const override { return predicate; }
    void setPredicate(bool v) override { predicate = v; }
    bool readMemAccPredicate() const override { return memPredicate; }
    void setMemAccPredicate(bool v) override { memPredicate = v; }

    Fault
    readMem(Addr va, uint8_t *data, unsigned size, Request::Flags flags,
            const std::vector<bool> &enabled) override
    {
        if (flags.isSet(Request::PREFETCH | Request::NO_ACCESS))
            return NoFault;
        if (!data || flags.isSet(Request::UNCACHEABLE | Request::LLSC) ||
            std::find(enabled.begin(), enabled.end(), false) != enabled.end())
            unsupported();
        transfer(va, size, data, false);
        return NoFault;
    }

    Fault
    writeMem(uint8_t *data, unsigned size, Addr va, Request::Flags flags,
             uint64_t *res, const std::vector<bool> &enabled) override
    {
        if (flags.isSet(Request::INVALIDATE)) {
            emit(Kind::Flush, va, 1, instructions);
            return NoFault;
        }
        if (flags.isSet(Request::CLEAN | Request::NO_ACCESS))
            return NoFault;
        if (!data || res ||
            flags.isSet(Request::UNCACHEABLE | Request::LLSC) ||
            std::find(enabled.begin(), enabled.end(), false) != enabled.end())
            unsupported();
        transfer(va, size, data, true);
        return NoFault;
    }

    // A functional operation may not delegate side effects to live KVM.
    ThreadContext *tcBase() const override
    {
        // REP selection only reads CPUID, segment state and a non-updating
        // TLB lookup. Its memory operations still go through this context.
        if (rep)
            return &thread;
        unsupported();
    }
    Fault initiateMemMgmtCmd(Request::Flags) override { unsupported(); }
    void setStCondFailures(unsigned) override { unsupported(); }
    unsigned readStCondFailures() const override { unsupported(); }
    uint64_t newHtmTransactionUid() const override { unsupported(); }
    uint64_t getHtmTransactionUid() const override { unsupported(); }
    bool inHtmTransactionalState() const override { return false; }
    uint64_t getHtmTransactionalDepth() const override { return 0; }
    void demapPage(Addr, uint64_t) override { unsupported(); }
    void armMonitor(Addr, Addr) override { unsupported(); }
    bool mwait(bool) override { unsupported(); }
    AddressMonitor *getAddrMonitor() override { unsupported(); }

    uint64_t
    run(Addr stop)
    {
        auto &decoder = thread.getDecoderPtr()->as<Decoder>();
        decoder.reset();
        // The held code image is immutable for this invocation. Memoize
        // the last decoded successor, never a branch decision. Execute
        // every operation before checking the next architectural PC.
        struct Decoded
        {
            StaticInstPtr inst;
            Addr address = 0;
            Decoded *next = nullptr;
            bool repeat = false;
        };
        std::unordered_map<Addr, Decoded> decoded;
        Decoded *last = nullptr;
        while (pc.pc() != stop) {
            const Addr addr = pc.pc();
            auto *entry = last ? last->next : nullptr;
            if (!entry || entry->address != addr) {
                entry = &decoded[addr];
                // Rehash preserves pointers to elements.
                if (last)
                    last->next = entry;
            }
            last = entry;
            const bool fresh = !entry->inst;
            if (fresh) {
                // Only consult the next line if XED needs more bytes.
                // A speculative 15-byte window can cross an unmapped page.
                entry->address = addr;
                unsigned n = 0;
                while (!entry->inst && n < 15) {
                    const Addr va = addr + n;
                    const auto *src = resolve(va & ~Addr(63));
                    if (!src)
                        src = input(va, addr, 1, true);
                    const unsigned count = std::min<unsigned>(
                        15 - n, 64 - (va & 63));
                    decoder.supplyBytes(pc, src + (va & 63), count, true);
                    entry->inst = decoder.decode(pc);
                    n += count;
                }
                fatal_if(!entry->inst, "Incomplete x86 instruction at %#x",
                         addr);
                if (entry->inst->isMacroop()) {
                    const auto form = static_cast<const MacroopBase *>(
                        entry->inst.get())->getExtMachInst().iform;
                    entry->repeat = form == XED_IFORM_REP_MOVSB ||
                                    form == XED_IFORM_REP_STOSB ||
                                    form == XED_IFORM_REP_MOVSQ ||
                                    form == XED_IFORM_REP_STOSQ;
                }
            }
            const auto &macro = entry->inst;
            rep = entry->repeat;
            const unsigned length = macro->size();
            pc.npc(addr + length);
            pc.size(length);
            ++instructions;
            // Code is frozen for this pass. A repeated PC cannot add
            // another fetch key or branch site. Its dynamic execution
            // and its data accesses are still required in every pass.
            const bool recordCode = fresh || !preview;
            if (recordCode)
                emit(Kind::Fetch, addr, length, instructions);
            do {
                fatal_if(macro->isMacroop() &&
                         pc.microPC() >= macro->functionalMicroops(),
                         "Unsupported x86 microcode at %#x", addr);
                const auto op = macro->isMacroop() ?
                    macro->fetchMicroop(pc.microPC()) : macro;
                predicate = memPredicate = true;
                if (op->isSyscall() || op->isQuiesce())
                    unsupported();
                auto fault = op->execute(this, nullptr);
                fatal_if(fault != NoFault, "x86 functional fault at %#x (%s)",
                         addr, fault->name());
                op->advancePC(pc);
            } while (pc.microPC());
            if (recordCode && macro->isArchitecturalBranch()) {
                const Kind kind = branchKind(*macro, addr + length, pc.pc());
                emit(kind, addr, length, instructions);
            }
        }
        decoder.reset();
        return instructions;
    }
};

} // anonymous namespace

uint64_t
executeUntil(ThreadContext &tc, Addr stop, const Resolve &resolve,
             const Input &input, const Emit &emit, bool preview)
{
    FunctionalContext context(tc, resolve, input, emit, preview);
    return context.run(stop);
}

} // namespace gem5::X86ISA::warmup
