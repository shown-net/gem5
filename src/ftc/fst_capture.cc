// SPDX-License-Identifier: BSD-3-Clause
#include "ftc/fst_capture.hh"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include "arch/x86/decoder.hh"
#include "arch/x86/faults.hh"
#include "arch/x86/generated/decoder.hh"
#include "arch/x86/insts/microdebug.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/simple/noncaching.hh"
#include "cpu/simple/exec_context.hh"
#include "ftc/fst_address_observation.hh"
#include "ftc/fst_instruction_translations.hh"
#include "ftc/fst_memory_requests.hh"
#include "ftc/fst_retirement.hh"
#include "ftc/fst_span.hh"
#include "ftc/instruction.hh"
#include "ftc/scheduler.hh"
#include "ftc/static_uop_policy.hh"
#include "ftc/fst_container_output.hh"
#include "mem/functional_translation.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"

namespace gem5::ftc
{
namespace
{


// x86-opclasses-v1 uses stable wire IDs, independent of gem5 enum order.
static int
wireOp(enums::OpClass op)
{
    switch (op) {
      case enums::No_OpClass: return 0;
      case enums::IntAlu: return 1;
      case enums::IntMult: return 2;
      case enums::IntDiv: return 3;
      case enums::FloatAdd: return 4;
      case enums::FloatCmp: return 5;
      case enums::FloatCvt: return 6;
      case enums::FloatMult: return 7;
      case enums::FloatMultAcc: return 8;
      case enums::FloatDiv: return 9;
      case enums::FloatMisc: return 10;
      case enums::FloatSqrt: return 11;
      case enums::SimdAdd: return 12;
      case enums::SimdAddAcc: return 13;
      case enums::SimdAlu: return 14;
      case enums::SimdCmp: return 15;
      case enums::SimdCvt: return 16;
      case enums::SimdMisc: return 17;
      case enums::SimdPack: return 18;
      case enums::SimdExtract: return 19;
      case enums::SimdInsert: return 20;
      case enums::SimdMult: return 21;
      case enums::SimdMultAcc: return 22;
      case enums::SimdMatMultAcc: return 23;
      case enums::SimdShift: return 24;
      case enums::SimdShiftAcc: return 25;
      case enums::SimdDiv: return 26;
      case enums::SimdSqrt: return 27;
      case enums::SimdFloatAdd: return 28;
      case enums::SimdFloatAlu: return 29;
      case enums::SimdFloatCmp: return 30;
      case enums::SimdFloatCvt: return 31;
      case enums::SimdFloatDiv: return 32;
      case enums::SimdFloatMisc: return 33;
      case enums::SimdFloatMult: return 34;
      case enums::SimdFloatMultAcc: return 35;
      case enums::SimdFloatMatMultAcc: return 36;
      case enums::SimdFloatSqrt: return 37;
      case enums::SimdReduceAdd: return 38;
      case enums::SimdReduceAlu: return 39;
      case enums::SimdReduceCmp: return 40;
      case enums::SimdFloatReduceAdd: return 41;
      case enums::SimdFloatReduceCmp: return 42;
      case enums::SimdAes: return 43;
      case enums::SimdAesMix: return 44;
      case enums::SimdSha1Hash: return 45;
      case enums::SimdSha1Hash2: return 46;
      case enums::SimdSha256Hash: return 47;
      case enums::SimdSha256Hash2: return 48;
      case enums::SimdShaSigma2: return 49;
      case enums::SimdShaSigma3: return 50;
      case enums::SimdSha3: return 52;
      case enums::SimdSm4e: return 54;
      case enums::SimdCrc: return 55;
      case enums::SimdPredAlu: return 56;
      case enums::SimdDotProd: return 57;
      case enums::Matrix: return 58;
      case enums::MatrixMov: return 59;
      case enums::MatrixOP: return 60;
      case enums::MemRead: return 61;
      case enums::MemWrite: return 62;
      case enums::X86StoreAddress: return 63;
      case enums::X86StoreData: return 64;
      case enums::FloatMemRead: return 65;
      case enums::FloatMemWrite: return 66;
      case enums::InstPrefetch: return 67;
      case enums::SimdUnitStrideLoad: return 68;
      case enums::SimdUnitStrideStore: return 69;
      case enums::SimdUnitStrideMaskLoad: return 70;
      case enums::SimdUnitStrideMaskStore: return 71;
      case enums::SimdStridedLoad: return 72;
      case enums::SimdStridedStore: return 73;
      case enums::SimdIndexedLoad: return 74;
      case enums::SimdIndexedStore: return 75;
      case enums::SimdWholeRegisterLoad: return 76;
      case enums::SimdWholeRegisterStore: return 77;
      case enums::SimdUnitStrideFaultOnlyFirstLoad: return 78;
      case enums::SimdUnitStrideSegmentedLoad: return 79;
      case enums::SimdUnitStrideSegmentedStore: return 80;
      case enums::SimdUnitStrideSegmentedFaultOnlyFirstLoad: return 81;
      case enums::SimdStrideSegmentedLoad: return 82;
      case enums::SimdStrideSegmentedStore: return 83;
      case enums::SimdExt: return 84;
      case enums::SimdFloatExt: return 85;
      case enums::SimdConfig: return 86;
      case enums::SimdBf16Add: return 87;
      case enums::SimdBf16Cmp: return 88;
      case enums::SimdBf16Cvt: return 89;
      case enums::SimdBf16DotProd: return 90;
      case enums::SimdBf16MatMultAcc: return 91;
      case enums::SimdBf16Mult: return 92;
      case enums::SimdBf16MultAcc: return 93;
      case enums::Bf16Cvt: return 94;
      case enums::System: return 95;
      case enums::X86FloatSqrt32: return 96;
      case enums::X86FloatSqrt64: return 97;
      default: fatal("Unsupported x86 FST v8 OpClass %d", int(op));
    }
}

enum RecordFlag : uint16_t
{
    Retires = 1 << 0, Load = 1 << 1, Store = 1 << 2, Atomic = 1 << 3,
    Branch = 1 << 4, Conditional = 1 << 5, Indirect = 1 << 6,
    Call = 1 << 7, Return = 1 << 8, Taken = 1 << 9, Micro = 1 << 10,
    LastMicro = 1 << 11, Physical = 1 << 12, Serialize = 1 << 13,
    Outcome = 1 << 14
};

using fst::Header;
using fst::Record;
using fst::Syscall;

struct AsMapHeader
{
    char magic[8] = "FSTASM1";
    uint32_t version = 1, headerSize = 48, entrySize = 16, core = 0;
    uint64_t records = 0, entries = 0, reserved = 0;
};

struct AsMapEntry
{
    uint64_t ordinal, root;
};

static_assert(sizeof(AsMapHeader) == 48 && sizeof(AsMapEntry) == 16);

using File = std::unique_ptr<FILE, decltype(&std::fclose)>;

File
openMember(const std::string &path)
{
    File file(fst::capture::open(path), &std::fclose);
    fatal_if(!file, "Cannot open FST member %s", path);
    return file;
}

template<class Row>
void
write(FILE *file, const Row &row)
{
    fatal_if(std::fwrite(&row, sizeof(row), 1, file) != 1,
             "Cannot write FST member");
}

template<class Row>
void
closeMember(File &file, const Row &header)
{
    fatal_if(std::fseek(file.get(), 0, SEEK_SET) != 0,
             "Cannot update FST member header");
    write(file.get(), header);
    fatal_if(std::fclose(file.release()) != 0, "Cannot close FST member");
}

// A simulator warning may fault without producing a member. Only skip
// a verified prefix of debug controls, never an arbitrary missing start.
bool
debugOnlyPrefix(const StaticInst &macro, MicroPC upc)
{
    if (!upc || upc > 64)
        return false;
    for (MicroPC i = 0; i < upc; ++i) {
        const auto op = macro.fetchMicroop(i);
        if (!op || !op->isMicroop() || (!i && !op->isFirstMicroop()) ||
            typeid(*op.get()) != typeid(X86ISA::MicroDebug))
            return false;
        const auto name = op->getName();
        if (name != "warn" && name != "warn_once" && name != "hack" &&
            name != "hack_once" && name != "inform" && name != "inform_once")
            return false;
    }
    return true;
}

Addr
root(ThreadContext *tc)
{
    return tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) & ~Addr(0xfff);
}

} // anonymous namespace

struct FstCapture::Stream
{
    struct Anchor
    {
        Addr pc, root;
        Tick tick;
        uint64_t ordinal, begin;
    };

    static inline std::map<std::string, std::vector<Stream *>> groups;
    static inline std::map<std::string, FtcScheduler::Order> orders;
    const unsigned core;
    const bool markerOnly;
    const std::string directory;
    const unsigned participants;
    NonCachingSimpleCPU *const cpu;
    ThreadContext *const tc;
    const FstCaptureParams &params;
    Instruction current;
    bool awaitingExec = false;
    std::vector<Syscall> syscalls;
    File hot{nullptr, &std::fclose},
        semantics{nullptr, &std::fclose};
    Header header;
    uint64_t streamHash = 14695981039346656037ull;
    fst::RetirementHeader retirementHeader;
    struct Table
    {
        fst::TableHeader header;
        File file{nullptr, &std::fclose};

        void
        open(const std::string &name, unsigned core, unsigned row_size)
        {
            file = openMember(name);
            header.core = core;
            header.rowSize = row_size;
            write(file.get(), header);
        }

        template<class Row>
        void
        append(const Row &row)
        {
            write(file.get(), row);
            ++header.rows;
        }

        void
        finish(uint64_t records, uint64_t hash)
        {
            header.records = records;
            header.streamHash = hash;
            closeMember(file, header);
        }
    };

    Table codes{{"FTCCODE"}}, spans{{"FTCSPAN"}};
    Table requests{{"FTCREQ1"}};
    Table fetchRuns{{"FTCFET1"}}, layouts{{"FTCLAY2"}};
    struct EncodingHash
    {
        size_t operator()(const fst::Encoding &code) const noexcept
        {
            // Fixed-width wire image, zero-filled beyond the decoded bytes.
            return std::hash<std::string_view>{}({
                reinterpret_cast<const char *>(&code), sizeof(code)});
        }
    };
    std::unordered_map<fst::Encoding, uint32_t, EncodingHash> dictionary;
    fst::InstructionFetch fetch;
    std::optional<fst::FetchMapping> lastFetch;
    uint64_t decoderContext = 0;
    uint64_t fetchOrdinal = 0;
    // Freeze the common prefix before the winning SERIALIZE executes.
    std::array<uint64_t, 4> beforeStart{};
    uint64_t entryRecords = 0;

    struct Macro
    {
        const StaticInst *root = nullptr;
        uint64_t begin = 0;
        Addr pc = 0, asid = 0;
        uint32_t code = 0, flags = 0;
        bool fault = false;

        bool hardware() const { return flags & fst::Span::Hardware; }
    } pending;
    bool hardwareEntry = false;
    bool abandoned = false;
    std::optional<FstAddressObservation> addresses;
    std::vector<AsMapEntry> addressSpaces;
    std::string layoutKey;
    std::unordered_map<std::string, uint32_t> operandLayouts;

    FtcScheduler scheduler;
    std::optional<Anchor> start, stop;
    std::optional<uint64_t> roiBegin;
    Addr lastPc = 0;
    Tick captureTick = 0;
    Tick beginTick = 0;
    Tick endTick = 0;
    uint64_t executed = 0;
    bool collecting = false;
    bool recording = false;
    bool ended = false;

    static NonCachingSimpleCPU *
    checkedCpu(const FstCaptureParams &p)
    {
        auto *cpu = dynamic_cast<NonCachingSimpleCPU *>(p.cpu);
        fatal_if(!cpu || !FullSystem || cpu->numContexts() != 1,
                 "FTC requires a single-threaded FS NonCachingSimpleCPU");
        return cpu;
    }

    explicit Stream(const FstCaptureParams &p)
        : core(p.cpu->cpuId() - 1), markerOnly(p.stage == "marker"),
          directory(p.output_dir),
          participants(p.participant_count), cpu(checkedCpu(p)),
          tc(cpu->getContext(0)), params(p),
          awaitingExec(p.marker_exec_pc != 0), scheduler(*tc, p.scheduler)
    {
        fatal_if(!participants || participants > 4 ||
                 cpu->cpuId() > participants || inParallelMode,
                 "FTC requires CPU0 and one to four workers on queue zero");
    }

    std::string
    path() const
    {
        return directory + "/cpu" + std::to_string(core) + ".fst";
    }

    std::string
    metadata(const std::string &prefix) const
    {
        return directory + "/" + prefix + std::to_string(core);
    }

    void
    open()
    {
        fatal_if(collecting || ended || cpu->switchedOut() ||
                 cpu->eventQueue() != curEventQueue(),
                 "FTC requires a newly active NonCaching CPU on the common event queue");
        auto &group = groups[directory];
        if (group.empty())
            group.resize(participants);
        fatal_if(group.size() != participants || group[core] ||
                 tc->contextId() != cpu->cpuId(),
                 "Duplicate or mismatched FST stream");
        group[core] = this;
        captureTick = curTick();
        collecting = true;
        if (markerOnly)
            return;
        recording = true;
        auto [it, fresh] = orders.try_emplace(directory);
        auto &order = it->second;
        if (fresh) {
            order.stream.open(directory + "/tasks.order");
            fatal_if(!order.stream, "Cannot open FTC scheduler order");
            order.stream << "FTC_SCHED_ORDER_V1 " << participants << '\n';
        }
        scheduler.start(metadata("tasks-"), core, order);
        fst::capture::enable(directory, core, params.stage == "observe");
        // Signed privilege, raw syscall members and x86-opclasses-v1.
        header.features = FstAddressObservation::TokenFeature |
            (1 << 4) | (1 << 8) | (1 << 19) | fst::kMacroSpans |
            fst::kFetchRuns | fst::kOperandLayouts | fst::kRequestFacts |
            fst::kFunctionalRetirement | fst::kDynamicTranslations;
        codes.open(path() + ".code", core, sizeof(fst::Encoding));
        spans.open(path() + ".spans", core, sizeof(fst::Span));
        fetchRuns.open(path() + ".ifetch", core, sizeof(fst::FetchRun));
        layouts.open(path() + ".layouts", core, sizeof(fst::OperandPrefix));
        cpu->observeTranslations();
        header.core = core;
        hot = openMember(path());
        write(hot.get(), header);
        requests.open(path() + ".requests", core, sizeof(fst::RequestFacts));
        retirementHeader.core_id = core;
        semantics = openMember(path() + ".fsem");
        write(semantics.get(), retirementHeader);
        addresses.emplace(path(), core, fst::kStaticUopPolicySha256);
    }

    void
    flushMacro(uint64_t end, bool complete)
    {
        if (!pending.root)
            return;
        fatal_if(end <= pending.begin, "Empty Atomic macro span");
        if (complete && (pending.flags & fst::Span::Starts))
            pending.flags |= fst::Span::Complete;
        spans.append(fst::Span{end, pending.code, pending.flags});
        pending = {};
    }

    // Atomic has one current macro per worker. Its origin and fault
    // boundary do not require an O3 retirement ledger or cache outcomes.
    void
    beginMember(const Instruction &inst)
    {
        using namespace X86ISAInst::rom_labels;
        using Span = fst::Span;
        const auto &si = *inst.staticInst;
        const auto *macro = inst.macroop ? inst.macroop.get() : &si;
        const auto pc = inst.pc.instAddr();
        const auto upc = inst.pc.microPC();
        const bool rom = isRomMicroPC(upc);
        const bool pseudo = rom && !inst.macroop;
        bool first = !si.isMicroop() || si.isFirstMicroop();
        if (pseudo) {
            const auto entry = normalMicroPC(upc);
            first = entry == extern_label_longModeInterrupt ||
                    entry == extern_label_longModeSoftInterrupt ||
                    entry == extern_label_longModeInterruptWithError ||
                    entry == extern_label_legacyModeInterrupt ||
                    entry == extern_label_initIntHalt ||
                    entry == extern_label_realModeInterrupt;
            fatal_if(!first && !pending.hardware(),
                     "Unknown hardware entry at PC %#x", pc);
        } else if (si.isMicroop()) {
            fatal_if(!inst.macroop, "Atomic member has no macro at %#x", pc);
            if (!first && !rom && !pending.root)
                first = debugOnlyPrefix(*macro, upc);
        }
        hardwareEntry = pseudo;
        abandoned = pseudo && first && pending.fault;
        if (pending.root && (first || pending.pc != pc ||
            pending.asid != inst.addressSpace || pending.hardware() != pseudo ||
            (!pseudo && pending.root != macro)))
            flushMacro(executed, false);
        if (pending.root)
            return;

        pending.root = macro;
        pending.pc = pc;
        pending.asid = inst.addressSpace;
        pending.begin = executed;
        if (first)
            pending.flags |= Span::Starts;
        if (pseudo || macro->usesMicrocodeService())
            pending.flags |= Span::Microcode;

        fst::Encoding code{};
        if (pseudo) {
            pending.flags |= Span::Hardware;
            code.context = upc;
        } else {
            const auto &decoder =
                *static_cast<X86ISA::Decoder *>(tc->getDecoderPtr());
            fatal_if(!inst.pc.size() || inst.pc.size() > 15 ||
                     macro->size() != inst.pc.size(),
                     "Missing decoded bytes at %#x", pc);
            code = {decoderContext, inst.pc.size(), decoder.decodedBytes()};
        }
        const auto [it, fresh] =
            dictionary.try_emplace(code, dictionary.size());
        if (fresh) {
            fatal_if(dictionary.size() > UINT32_MAX, "Too many FTC encodings");
            codes.append(code);
        }
        pending.code = it->second;
        auto mapping = fetch.mapping(pc, code.size);
        if (!lastFetch || !lastFetch->sameMapping(mapping)) {
            mapping.run.begin = pending.begin;
            fetchRuns.append(mapping.run);
            for (unsigned i = 0; i < mapping.run.pages; ++i)
                write(fetchRuns.file.get(), mapping.pages[i]);
            lastFetch = mapping;
        }
    }

    void
    memoryFacts(const Instruction &inst, const Record &row, bool discontiguous)
    {
        using Facts = fst::RequestFacts;
        auto facts = inst.request;
        auto &attr = facts.attributes;
        facts.ordinal = executed;
        facts.microPC = inst.pc.microPC();
        const auto &si = *inst.staticInst;
        const auto kinds = row.flags & (Load | Store | Atomic);
        if (kinds == Load)
            attr |= Facts::Read;
        if (facts.flags & Request::NO_ACCESS) {
            fatal_if(kinds != Store, "FST no-access operation is not a store");
            attr |= Facts::NoAccess;
        } else if (si.isDataPrefetch()) {
            fatal_if(kinds != Load, "FST software prefetch is not a load");
            attr |= Facts::SoftwarePrefetch;
        }
        if (si.isAtomic() || si.isStoreConditional())
            attr |= Facts::Atomic;
        if (inst.htm)
            attr |= Facts::Htm;
        if (si.isDataPrefetch() || si.isReadBarrier() || si.isWriteBarrier())
            attr |= Facts::Special;
        // The translation writer verifies both leaves and their identity.
        if (discontiguous) {
            fatal_if(!inst.complete, "Incomplete split Atomic request");
            attr |= Facts::PagedFragments;
        }
        if (inst.complete) {
            attr |= Facts::Complete;
            if (!(attr & (Facts::NoAccess | Facts::Masked | Facts::Atomic |
                          Facts::Uncacheable | Facts::StrictlyOrdered |
                          Facts::Htm | Facts::Special))) {
                if ((row.flags & Store) && !(attr & Facts::Split))
                    attr |= Facts::OrdinaryStore;
                if (kinds == Load && si.isLoad() &&
                    !(facts.flags & (Request::PREFETCH |
                        Request::INST_FETCH | Request::PT_WALK)))
                    attr |= Facts::OrdinaryLoad;
            }
        } else {
            facts.context = facts.requestor = 0;
            facts.byteEnable = 0;
        }
        requests.append(facts);
    }

    uint32_t
    layout(const Instruction &inst)
    {
        using Prefix = fst::OperandPrefix;
        const auto &si = *inst.staticInst;
        const auto role = si.isStoreAddress() ? Prefix::Address :
            si.isStoreData() ? Prefix::Data :
            si.isStore() ? Prefix::Unified : Prefix::None;
        const unsigned src = si.numSrcRegs(), dst = si.numDestRegs();
        fatal_if(src > UINT8_MAX || dst > UINT8_MAX, "Too many FTC operands");
        const Prefix prefix{uint32_t(inst.pc.microPC()), uint8_t(src),
                            uint8_t(dst), role, uint8_t(si.zeroIdiom())};
        layoutKey.assign(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
        for (unsigned i = 0; i < src + dst; ++i) {
            const auto &orig = i < src ? si.srcRegIdx(i) : si.destRegIdx(i - src);
            const auto &flat = inst.registers[i];
            const fst::Operand op{
                orig.index(), flat.index(), uint8_t(orig.classValue()),
                uint8_t(flat.classValue()),
                uint8_t(flat.regClass().isInstructionTemporary(flat)),
                uint8_t(orig.isFlat())};
            layoutKey.append(reinterpret_cast<const char *>(&op), sizeof(op));
        }
        const auto [it, fresh] =
            operandLayouts.try_emplace(layoutKey, operandLayouts.size());
        if (fresh) {
            fatal_if(operandLayouts.size() > UINT32_MAX, "Too many FTC layouts");
            fatal_if(std::fwrite(layoutKey.data(), 1, layoutKey.size(),
                      layouts.file.get()) != layoutKey.size(),
                     "Cannot write Atomic operand layout");
            ++layouts.header.rows;
        }
        return it->second;
    }

    void
    emit(const Instruction &inst)
    {
        const auto &si = *inst.staticInst;
        beginMember(inst);
        const auto cpl = inst.fromUser && !hardwareEntry ? 3 : 0;
        if (inst.syscall && pending.begin == executed)
            syscalls.push_back({executed, syscalls.size(), 0, inst.rax});
        Record row;
        row.flags = Retires;
        row.layout = layout(inst);
        const int op = wireOp(si.opClass());
        row.op = cpl == 0 ? -(op + 2) : op;
        row.pc = inst.pc.instAddr();
        if (si.isMicroop()) {
            row.flags |= Micro | (si.isLastMicroop() ? LastMicro : 0);
            if (!si.isLastMicroop() && si.isControl())
                pending.flags |= fst::Span::IntermediateControl;
        }
        // Only the control member of e.g. CALL changes the program PC.
        if (si.isArchitecturalBranch() && si.isControl() &&
            !si.isMicrocodeControl()) {
            auto next = inst.pc;
            si.advancePC(next);
            row.nextPc = next.instAddr();
            row.flags |= Branch | Outcome;
            if (si.isCondCtrl()) row.flags |= Conditional;
            if (si.isIndirectCtrl()) row.flags |= Indirect;
            if (si.isCall()) row.flags |= Call;
            if (si.isReturn()) row.flags |= Return;
            // An unconditional jump is taken even at fall-through.
            if (inst.staticInst->isUncondCtrl() || inst.pc.branching()) {
                row.flags |= Taken;
            }
        }
        if (si.isSerializing())
            row.flags |= Serialize;

        bool discontiguous = false;
        // Sequential x86 performs a split SA/SD store at SD. Keep both
        // members and attach the physical request only to its issuer.
        if (!inst.translations.empty()) {
            fatal_if(!inst.size || inst.size > UINT16_MAX,
                     "FST core %u PC %#x has no representable access",
                     core, row.pc);
            for (const auto &part : inst.translations) {
                if (part.physical_address != inst.physicalAddress() +
                    (part.virtual_address - inst.virtualAddress()))
                    discontiguous = true;
            }
            row.flags |= Physical;
            if (si.isLoad()) row.flags |= Load;
            if (si.isStore() || si.isStoreData()) row.flags |= Store;
            if (si.isAtomic()) row.flags |= Atomic;
            row.address = inst.physicalAddress();
            row.size = inst.size;
        }

        const Addr asid = inst.addressSpace;
        fatal_if(!asid, "FST core %u cannot identify address space at PC %#x",
                 core, row.pc);
        if (row.size) {
            row.token = addresses->token(executed, asid, inst.virtualAddress(),
                                         row.address, row.size);
            if (row.token)
                row.flags |= FstAddressObservation::TokenFlag;
        }
        if (addressSpaces.empty() || addressSpaces.back().root != asid)
            addressSpaces.push_back({executed, asid});
        write(hot.get(), row);
        if (row.size)
            memoryFacts(inst, row, discontiguous);
        if (hardwareEntry) {
            fatal_if(!(row.flags & Micro) || row.op >= -1,
                     "FST hardware entry lacks kernel microcode identity");
            using Row = fst::RetirementRow;
            Row entry{executed, fst::recordHash(&row)};
            if (abandoned)
                entry.flags |= Row::Abandoned;
            write(semantics.get(), entry);
            ++retirementHeader.row_count;
        }
        const auto *bytes = reinterpret_cast<const uint8_t *>(&row);
        for (unsigned i = 0; i < sizeof(row); ++i)
            streamHash = (streamHash ^ bytes[i]) * 1099511628211ull;
        if (row.size)
            addresses->observe(executed, row.address, &row, row.token, asid,
                               inst.virtualAddress(), row.size,
                               inst.translations, discontiguous);
        ++executed;
        if (!si.isMicroop() || si.isLastMicroop())
            flushMacro(executed, true);
    }

    void
    writeBoundary() const
    {
        std::ofstream boundary(metadata("boundary-") + ".json");
        boundary << "{\"core_id\":" << core
                 << ",\"source_cpu_id\":" << cpu->cpuId()
                 << ",\"records\":" << executed
                 << ",\"capture_start_tick\":" << captureTick
                 << ",\"common_begin_tick\":" << beginTick
                 << ",\"entry_records\":" << entryRecords
                 << ",\"roi_begin_record\":" << *roiBegin
                 << ",\"common_end_tick\":" << endTick
                 << ",\"address_space_root\":" << start->root
                 << ",\"start_begin_record\":" << start->begin
                 << ",\"start_anchor_ordinal\":" << start->ordinal
                 << ",\"end_anchor_ordinal\":" << stop->ordinal
                 << ",\"start_pc\":" << start->pc
                 << ",\"end_pc\":" << stop->pc
                 << ",\"local_start_tick\":" << start->tick
                 << ",\"local_end_tick\":" << stop->tick
                 << ",\"static_uop_policy_sha256\":\"";
        constexpr char hex[] = "0123456789abcdef";
        for (const auto byte : fst::kStaticUopPolicySha256)
            boundary << hex[byte >> 4] << hex[byte & 15];
        boundary << "\"}\n";
        boundary.close();
        fatal_if(!boundary, "Cannot write FST boundary for core %u", core);
    }

    void
    finish()
    {
        scheduler.finish();
        writeBoundary();
        header.records = executed;
        if (!syscalls.empty()) {
            header.metadataOffset = sizeof(Header) + header.records * sizeof(Record);
            header.syscallCount = syscalls.size();
            header.syscallWidth = sizeof(Syscall);
            header.features |= 1ull << 3;
            for (const auto &row : syscalls)
                write(hot.get(), row);
        }

        closeMember(hot, header);
        flushMacro(header.records, false);
        for (auto *table : {&spans, &codes, &fetchRuns, &layouts, &requests})
            table->finish(header.records, streamHash);
        retirementHeader.record_count = header.records;
        retirementHeader.stream_hash = streamHash;
        closeMember(semantics, retirementHeader);
        addresses->finish(header.records, streamHash);

        auto asmap = openMember(path() + ".asmap");
        AsMapHeader mapHeader;
        mapHeader.core = core;
        mapHeader.records = header.records;
        mapHeader.entries = addressSpaces.size();
        write(asmap.get(), mapHeader);
        for (const auto &entry : addressSpaces)
            write(asmap.get(), entry);
        fatal_if(std::fclose(asmap.release()) != 0, "Cannot close FST AS map");

        fst::capture::finish(directory, core);
    }

    void
    measure()
    {
        for (auto *s : groups.at(directory)) {
            fatal_if(!s || !s->collecting || s->roiBegin,
                     "FTC invalid measurement transition");
            s->entryRecords = beforeStart[s->core];
            s->roiBegin = s->executed;
            s->beginTick = curTick();
            if (!markerOnly)
                s->scheduler.openWindow();
        }
    }

    void
    close()
    {
        for (auto *s : groups.at(directory)) {
            fatal_if(!s || !s->collecting || !s->roiBegin ||
                     s->executed <= *s->roiBegin ||
                     !s->stop, "Incomplete FTC window");
            s->collecting = false;
            if (s->recording) {
                s->recording = false;
                s->cpu->stopObservingTranslations();
            }
            s->ended = true;
            s->endTick = curTick();
            if (markerOnly)
                s->writeBoundary();
            else
                s->finish();
        }
        if (markerOnly)
            return;
        auto &order = orders.at(directory);
        order.stream << "END " << order.next << '\n';
        order.stream.close();
        fatal_if(!order.stream, "Cannot close FTC scheduler order");
        orders.erase(directory);
    }

    void
    advance()
    {
        const auto &si = *current.staticInst;
        if (si.isMicroop() && !si.isLastMicroop())
            return;
        lastPc = current.pc.instAddr();
        if (collecting && !markerOnly && !current.fromUser &&
            (current.macroop || !isRomMicroPC(current.pc.microPC())))
            scheduler.retire(lastPc, executed - 1);
        if (!current.fromUser)
            return;
        const bool begin = lastPc == params.marker_start_pc;
        const bool end = lastPc == params.marker_end_pc;
        const bool exec = params.marker_exec_pc && lastPc == params.marker_exec_pc;
        const bool complete = lastPc == params.marker_complete_pc;
        if (!(begin || end || exec || complete))
            return;

        const auto &group = groups.at(directory);
        auto *system = tc->getSystemPtr();
        auto &waiting = group.front()->awaitingExec;
        const Addr asid = current.addressSpace;
        const Addr original = system->getSourceRoiAddressSpaceId();
        const bool management = cpu->cpuId() == 0;
        const bool copies = params.marker_copies;
        if (exec) {
            fatal_if(!waiting || !asid || asid == original || management != copies ||
                     !si.isArchitecturalNop(), "Invalid FTC post-exec identity");
            system->setSourceRoiAddressSpaceId(asid);
            waiting = false;
        } else if (complete) {
            fatal_if(waiting || !si.isArchitecturalNop() || asid != original ||
                     management != copies ||
                     !std::all_of(group.begin(), group.end(),
                         [](auto *s) { return s && s->ended; }),
                     "FTC COMPLETE without all worker ENDs");
            exitSimulationLoopNow(8, {{"kind", "end"}});
        } else {
            if (management || !asid || (copies ? asid == original : asid != original)
                || (start && start->root != asid))
                return;
            fatal_if(waiting || !collecting || (begin ? bool(start) : !start || stop)
                     || (begin ? si.getName() != "SERIALIZE" :
                                 !si.isArchitecturalLfence()),
                     "Invalid FTC Marker order or instruction on CPU %d", cpu->cpuId());
            const Anchor anchor{lastPc, asid, curTick(),
                                executed - 1, fetchOrdinal};
            if (begin) {
                start = anchor;
                if (!markerOnly)
                    scheduler.identify(lastPc, anchor.ordinal);
                if (!roiBegin)
                    measure();
            } else {
                if (!markerOnly)
                    scheduler.checkWorker();
                stop = anchor;
                if (std::all_of(group.begin(), group.end(),
                                [](auto *s) { return s && s->stop; }))
                    close();
            }
        }
        inform("CALIBRATION_MARKER %s cpu=%d pc=%llu cr3=%llu tick=%llu clock=%llu",
               exec ? "EXEC" : complete ? "COMPLETE" : begin ? "START" : "END",
               cpu->cpuId(), lastPc, asid, curTick(), cpu->clockPeriod());
    }
};

FstCapture::FstCapture(const FstCaptureParams &p)
    : SimObject(p), stream(std::make_unique<Stream>(p))
{
}

FstCapture::~FstCapture() = default;

void
FstCapture::startCapture()
{
    auto &s = *stream;
    fatal_if(s.cpu->switchedOut() || s.tc->contextId() != s.cpu->cpuId() ||
             s.cpu->atomicObserver || s.cpu->eventQueue() != curEventQueue(),
             "FTC requires all NonCaching cores to be active on queue zero");
    s.cpu->atomicObserver = this;
    if (s.cpu->cpuId())
        s.open();
}

void
FstCapture::resumeMarkerHandoff()
{
    auto &s = *stream;
    auto *system = s.tc->getSystemPtr();
    fatal_if(system->getMemoryMode() != enums::atomic_noncaching,
             "FTC requires atomic_noncaching execution");
    const auto id = system->getHandoffContext();
    fatal_if(id < 0 || id > s.participants ||
             (id == 0) != s.params.marker_copies, "Invalid FTC HANDOFF owner");
    for (unsigned i = 0; i <= s.participants; ++i) {
        auto *cpu = dynamic_cast<NonCachingSimpleCPU *>(system->threads[i]->getCpuPtr());
        fatal_if(!cpu || !cpu->atomicObserver || cpu->cpuId() != i,
                 "FTC requires simultaneous NonCaching takeover");
    }
    auto *tc = system->threads[id];
    fatal_if(tc->status() != ThreadContext::Halted || !root(tc) ||
             root(tc) != system->getSourceRoiAddressSpaceId(),
             "FTC HANDOFF requires the held address space");
    tc->activate();
    system->setHandoffContext(InvalidContextID);
}

void
FstCapture::fetch(const RequestPtr &req)
{
    auto &s = *stream;
    if (!s.collecting)
        return;
    const auto &decoder =
        *static_cast<X86ISA::Decoder *>(s.tc->getDecoderPtr());
    const Addr pc = s.tc->pcState().instAddr();
    if (decoder.remainingBytes() == 15) {
        s.fetchOrdinal = s.executed;
        if (s.recording)
            s.fetch.begin(pc, root(s.tc));
    }
    s.decoderContext = decoder.frontendContext();
    if (s.recording) {
        const auto *xlat =
            req->borrowExtension<FunctionalTranslationExtension>();
        fatal_if(!xlat, "Missing Atomic instruction translation observation");
        s.fetch.observe(xlat->fragment);
    }
}

void
FstCapture::begin(const StaticInstPtr &si, const StaticInstPtr &macro)
{
    auto &s = *stream;
    auto &i = s.current;
    i.staticInst = si;
    i.macroop = macro;
    i.pc.update(s.tc->pcState());
    i.fromUser = s.tc->getIsaPtr()->inUserMode();
    i.addressSpace = root(s.tc);
    if (!s.collecting)
        return;
    if (!s.roiBegin && i.fromUser && i.pc.instAddr() == s.params.marker_start_pc
        && s.executed == s.fetchOrdinal) {
        for (auto *worker : Stream::groups.at(s.directory))
            s.beforeStart[worker->core] = worker->executed;
    }
    if (!s.recording)
        return;
    i.syscall = false;
    if (i.fromUser && s.executed == s.fetchOrdinal) {
        const auto *op = dynamic_cast<const X86ISA::X86StaticInst *>(
            macro ? macro.get() : si.get());
        i.syscall = op && op->machInst.iclass == XED_ICLASS_SYSCALL;
        if (i.syscall)
            i.rax = s.tc->getReg(X86ISA::int_reg::Rax);
    }
    i.registers.clear();
    auto &isa = *s.tc->getIsaPtr();
    for (int n = 0; n < si->numSrcRegs(); ++n)
        i.registers.push_back(si->srcRegIdx(n).flatten(isa));
    for (int n = 0; n < si->numDestRegs(); ++n)
        i.registers.push_back(si->destRegIdx(n).flatten(isa));
    i.translations.clear();
}

void
FstCapture::memory(const RequestPtr &req)
{
    if (stream->recording)
        stream->current.observe(req);
}

void
FstCapture::commit(const SimpleExecContext &xc)
{
    auto &s = *stream;
    auto &i = s.current;
    if (!s.recording) {
        if (s.collecting)
            ++s.executed;
        return;
    }
    i.pc.update(s.tc->pcState());
    i.htm = xc.inHtmTransactionalState();
    fatal_if(!i.translations.empty() &&
             ((!i.staticInst->isMemRef() && !i.staticInst->isStoreData()) ||
              !xc.readPredicate() || !xc.readMemAccPredicate()),
             "Unexpected Atomic memory request at %#x", i.pc.instAddr());
    s.emit(i);
}

void
FstCapture::advanced()
{
    stream->advance();
}

void
FstCapture::beforeFault(const Fault &fault)
{
    auto &s = *stream;
    if (!s.recording)
        return;
    // Simulator retries are not guest exceptions. Keep acceptance separate
    // from ROM execution, even if no member succeeds before the common cut.
    const auto *x86 = dynamic_cast<const X86ISA::X86FaultBase *>(fault.get());
    if (!x86)
        return;
    using Row = fst::RetirementRow;
    const auto &pc = s.tc->pcState();
    Row event;
    event.record_ordinal = s.executed;
    event.flags = Row::Accepted;
    event.pc = pc.instAddr();
    event.microPC = pc.microPC();
    event.vector = x86->getVector();
    event.errorCode = x86->getErrorCode();
    if (const auto *pf = dynamic_cast<const X86ISA::PageFault *>(x86)) {
        event.cause = Row::PageFault;
        event.faultAddress = pf->getAddress();
        if (s.pending.root && s.pending.pc == event.pc)
            s.pending.fault = true;
    } else if (dynamic_cast<const X86ISA::NonMaskableInterrupt *>(x86)) {
        event.cause = Row::Nmi;
    } else if (dynamic_cast<const X86ISA::SystemManagementInterrupt *>(x86)) {
        event.cause = Row::Smi;
    } else if (dynamic_cast<const X86ISA::InitInterrupt *>(x86)) {
        event.cause = Row::Init;
    } else if (dynamic_cast<const X86ISA::StartupInterrupt *>(x86)) {
        event.cause = Row::Sipi;
    } else if (dynamic_cast<const X86ISA::X86Interrupt *>(x86)) {
        event.cause = Row::ExternalInterrupt;
    } else if (dynamic_cast<const X86ISA::X86Trap *>(x86)) {
        event.cause = Row::Trap;
    } else {
        event.cause = Row::OtherFault;
    }
    write(s.semantics.get(), event);
    ++s.retirementHeader.row_count;
}

} // namespace gem5::ftc
