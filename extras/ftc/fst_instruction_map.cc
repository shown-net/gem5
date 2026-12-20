// SPDX-License-Identifier: BSD-3-Clause
#include "ftc/fst_instruction_map.hh"

#include <array>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include "arch/x86/pcstate.hh"
#include "arch/x86/regs/float.hh"
#include "arch/x86/regs/int.hh"
#include "cpu/o3/dyn_inst.hh"
#include "mem/functional/fst_container_output.hh"

namespace gem5::o3
{
namespace
{
using Key = std::pair<uint64_t, uint64_t>;

enum Flags : uint16_t {
    Branch = 1 << 0, Conditional = 1 << 1, Indirect = 1 << 2,
    Call = 1 << 3, Return = 1 << 4, Target = 1 << 5, Memory = 1 << 6,
    ReadBarrier = 1 << 7, WriteBarrier = 1 << 8, Locked = 1 << 9,
};

struct Header
{
    char magic[8] = "FSTIMP4";
    uint32_t version = 4, headerSize = 48, stride = 72, core = 0;
    uint64_t records = 0, entries = 0;
    uint32_t flags = 0, isa = 1;
};

struct Entry
{
    uint64_t asid = 0, pc = 0, fallthrough = 0, target = 0;
    uint16_t flags = 0;
    uint8_t length = 0, operandsValid = 1;
    uint32_t reserved = 0;
    std::array<uint64_t, 2> reads{}, writes{};

    bool operator==(const Entry &) const = default;
};

static_assert(sizeof(Header) == 48 && sizeof(Entry) == 72);

std::optional<unsigned>
operand(const RegId &reg)
{
    const auto index = reg.index();
    switch (reg.classValue()) {
      case IntRegClass: {
        const auto gpr = index & ~X86ISA::IntFoldBit;
        if (gpr < X86ISA::int_reg::NumArchRegs)
            return gpr;
        break;
      }
      case CCRegClass:
        return 17; // The interchange models architectural RFLAGS as a group.
      case FloatRegClass:
        if (index < X86ISA::float_reg::XmmBase)
            return 24 + index;
        if (index < X86ISA::float_reg::MicrofpBase)
            return 32 + (index - X86ISA::float_reg::XmmBase) / 2;
        break;
      case VecRegClass:
        if (index < 32)
            return 32 + index;
        break;
      default:
        break;
    }
    return std::nullopt;
}

template <class T>
void write(FILE *stream, const T &value)
{
    if (std::fwrite(&value, sizeof(T), 1, stream) != 1)
        throw std::runtime_error("cannot write FST instruction map");
}
} // namespace

struct FstInstructionMap::State
{
    unsigned core;
    std::optional<Entry> pending;
    std::map<Key, Entry> entries;
    std::set<Key> conflicting;

    explicit State(unsigned core) : core(core) {}

    void invalidate(const Key &key)
    {
        pending.reset();
        conflicting.insert(key);
        entries.erase(key);
    }
};

FstInstructionMap::FstInstructionMap(unsigned core)
    : state(std::make_unique<State>(core))
{}

FstInstructionMap::~FstInstructionMap() = default;

void
FstInstructionMap::observe(uint64_t asid, const DynInstPtr &inst)
{
    auto &s = *state;
    const auto &pc_state = inst->pcState().as<X86ISA::PCState>();
    const auto pc = pc_state.instAddr();
    const Key key{asid, pc};
    const auto length = pc_state.size();
    const auto &si = *inst->staticInst;
    const bool first = !si.isMicroop() || si.isFirstMicroop();

    // Drop interrupted prefixes and hardware-entry ROM with no decoded
    // macro. A resumed tail must never redefine the static instruction.
    if (first || !s.pending || s.pending->pc != pc || s.pending->asid != asid)
        s.pending.reset();
    if (!asid || !length || length > 15 || pc_state.functionalByteCount() != length
        || pc > std::numeric_limits<uint64_t>::max() - length || s.conflicting.count(key))
        return;
    if (!s.pending) {
        if (!first)
            return;
        s.pending.emplace();
        s.pending->pc = pc;
        s.pending->asid = asid;
        s.pending->length = length;
        s.pending->fallthrough = pc + length;
    }
    auto &entry = *s.pending;
    for (unsigned i = 0; i < si.numSrcRegs(); ++i) {
        if (const auto operand_id = operand(si.srcRegIdx(i))) {
            const uint64_t bit = uint64_t{1} << (*operand_id % 64);
            const auto word = *operand_id / 64;
            entry.reads[word] |= bit & ~entry.writes[word];
        }
    }
    for (unsigned i = 0; i < si.numDestRegs(); ++i) {
        if (const auto operand_id = operand(si.destRegIdx(i)))
            entry.writes[*operand_id / 64] |= uint64_t{1} << (*operand_id % 64);
    }
    const bool branch = fstProgramBranch(si.isArchitecturalBranch(),
                                         si.isControl(), si.isMicrocodeControl());
    if (branch) {
        entry.flags |= Branch;
        if (si.isCondCtrl()) entry.flags |= Conditional;
        if (si.isIndirectCtrl()) entry.flags |= Indirect;
        if (si.isCall()) entry.flags |= Call;
        if (si.isReturn()) entry.flags |= Return;
    }
    if (si.isMemRef()) entry.flags |= Memory;
    if (si.isReadBarrier()) entry.flags |= ReadBarrier;
    if (si.isWriteBarrier()) entry.flags |= WriteBarrier;
    if ((inst->macroop ? inst->macroop : inst->staticInst)->isArchitecturalLockedMemory())
        entry.flags |= Locked;
    if (branch && si.isDirectCtrl()) {
        X86ISA::PCState sequential(pc);
        sequential.size(length);
        sequential.npc(entry.fallthrough);
        const auto target = si.branchTarget(sequential)->instAddr();
        if ((entry.flags & Target) && entry.target != target) {
            s.invalidate(key);
            return;
        }
        entry.target = target;
        entry.flags |= Target;
    }
    if (si.isMicroop() && !si.isLastMicroop())
        return;
    constexpr uint16_t locked = Memory | ReadBarrier | WriteBarrier | Locked;
    if (((entry.flags & Locked) && (entry.flags & locked) != locked) ||
        ((entry.flags & Indirect) && (entry.flags & Target))) {
        s.invalidate(key);
        return;
    }
    const auto [found, inserted] = s.entries.emplace(key, entry);
    if (!inserted && found->second != entry)
        s.invalidate(key);
    s.pending.reset();
}

void
FstInstructionMap::finish(const std::string &hot_path, uint64_t records)
{
    const auto &s = *state;
    if (s.entries.empty())
        throw std::runtime_error("FST instruction map has no retired static rows");
    auto *output = fastsim::fst::capture::open(hot_path + ".imap");
    std::unique_ptr<FILE, decltype(&std::fclose)> file(output, &std::fclose);
    if (!output)
        throw std::runtime_error("cannot open FST instruction map");
    Header header;
    header.core = s.core;
    header.records = records;
    header.entries = s.entries.size();
    write(output, header);
    for (const auto &[key, entry] : s.entries)
        write(output, entry);
    if (std::fclose(file.release()))
        throw std::runtime_error("cannot close FST instruction map");
}

} // namespace gem5::o3
