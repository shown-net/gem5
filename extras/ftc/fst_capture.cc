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
#include <set>
#include <tuple>
#include <typeinfo>
#include <vector>

#include "arch/generic/mmu.hh"
#include "arch/x86/faults.hh"
#include "mem/functional_architectural_boundaries.hh"
#include "fst_instruction_translations.hh"
#include "arch/x86/generated/decoder.hh"
#include "arch/x86/insts/microdebug.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/regs/ccr.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/o3/core_functional_facts.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/kernel_event.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/o3/probe/roi_endpoint.hh"
#include "ftc/scheduler.hh"
#include "ftc/fst_address_observation.hh"
#include "ftc/fst_dependencies.hh"
#include "ftc/fst_instruction_map.hh"
#include "ftc/fst_memory_requests.hh"
#include "ftc/fst_retirement.hh"
#include "ftc/fst_static_uops.hh"
#include "ftc/fst_store_requests.hh"
#include "ftc/functional_store_pair.hh"
#include "cpu/o3/probe/perf_retirement.hh"
#include "ftc/retired_writers.hh"
#include "ftc/static_uop_policy.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/system.hh"
#include "mem/functional/fst_container_output.hh"

namespace gem5::o3
{

namespace
{

namespace fst = fastsim::fst;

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
      default: fatal("Unsupported x86 FST v7 OpClass %d", int(op));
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

struct Header
{
    char magic[8] = "FSTRC01";
    uint32_t version = 7, headerSize = 72, recordSize = 64, core = 0;
    uint64_t records = 0;
    // v7 destination counts, privilege, raw syscall members and x86-opclasses-v1.
    uint64_t features = FstAddressObservation::TokenFeature |
        (1 << 2) | (1 << 4) | (1 << 8) | (1 << 19) |
        fst::kCompleteDependencies | fst::kMemoryRequestRoles;
    uint64_t metadataOffset = 0, syscallCount = 0, syscallWidth = 0, abi = 1;
};

struct Record
{
    uint64_t pc = 0, address = 0, target = 0, nextPc = 0;
    std::array<uint32_t, 4> distances{};
    uint16_t size = 0, flags = Retires;
    int16_t op = 0;
    uint8_t sources = 0, destinations = 0;
    std::array<uint8_t, 4> classes{7, 7, 7, 7};
    uint32_t packed = uint32_t{1} << 31;
};

// M13 sparse syscall metadata. Only the ABI number and retired ordinal
// are unconditional. No task identity, host timestamp or inferred return.
struct Syscall
{
    uint64_t ordinal, index, thread, number;
    uint64_t optional[12]{};
};
static_assert(sizeof(Syscall) == 128);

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

static_assert(sizeof(Header) == 72);
static_assert(sizeof(Record) == 64);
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

int
registerClass(const RegId &reg)
{
    switch (reg.classValue()) {
      case IntRegClass: return 0;
      case FloatRegClass: return 1;
      case VecRegClass: return 2;
      case CCRegClass: return 3;
      default: return -1;
    }
}

unsigned
privilege(const DynInstPtr &inst)
{
    // Commit publishes before deferred misc-register changes. Decode-time
    // CPL on generated SPR actions is not the retiring context's CPL.
    return inst->tcBase()->getIsaPtr()->inUserMode() ? 3 : 0;
}

Addr
root(const DynInstPtr &inst)
{
    const X86ISA::CR3 cr3 =
        inst->tcBase()->readMiscRegNoEffect(X86ISA::misc_reg::Cr3);
    return Addr(cr3.longPdtb) << 12;
}

} // anonymous namespace

struct FstCapture::Stream
{
    using RegKey = std::pair<unsigned, RegIndex>;
    struct Anchor
    {
        RoiEndpoint event;
        uint64_t ordinal;
    };

    static inline std::map<std::string, std::vector<Stream *>> groups;
    static inline std::map<std::string, FtcScheduler::Order> orders;
    const unsigned core;
    const std::string directory;
    const unsigned participants;
    CPU *const cpu;
    std::unique_ptr<functional_mmu::Observer> controls;
    std::unique_ptr<functional_arch::Observer> boundaries;
    std::unique_ptr<fst::InstructionTranslationWriter> instructionTranslations;
    std::shared_ptr<const fst::InstructionFetchFacts> pendingFetch;
    std::vector<Syscall> syscalls;
    File requests{nullptr, &std::fclose};
    fst::StoreRequestHeader requestHeader;
    File hot{nullptr, &std::fclose}, deps{nullptr, &std::fclose},
        roles{nullptr, &std::fclose}, semantics{nullptr, &std::fclose};
    Header header;
    fst::DependencyHeader depsHeader;
    fst::MemoryRequestHeader rolesHeader;
    fst::RetirementHeader retirementHeader;
    std::unique_ptr<fst::RetiredFrontendWriter> frontend;
    std::unique_ptr<fst::StaticUopWriter> staticUops;
    std::unique_ptr<fst::CoreFunctionalWriter> coreFacts;
    std::optional<FstAddressObservation> addresses;
    std::optional<FstInstructionMap> instructionMap;
    retirement::Ledger retirementLedger;
    functional_fst::StorePairer storePairer;
    fst::RetiredFrontendMacro pendingMacro;
    const StaticInst *pendingRoot = nullptr;
    std::vector<AsMapEntry> addressSpaces;
    std::map<RegKey, uint64_t> writers;
    FtcScheduler scheduler;
    const Addr identityPc;
    bool lastUser = false;
    const bool listen;
    std::optional<RoiEndpoint> pending;
    std::optional<InstSeqNum> lastRecord;
    std::optional<Anchor> start, stop;
    std::optional<uint64_t> warmup;
    Addr lastPc = 0;
    Tick captureTick = 0;
    Tick beginTick = 0;
    Tick endTick = 0;
    bool collecting = false;
    bool ended = false;

    static CPU *
    checkedCpu(const FstCaptureParams &p)
    {
        auto *cpu = dynamic_cast<CPU *>(p.manager);
        fatal_if(!cpu, "FTC requires an O3 manager");
        return cpu;
    }

    explicit Stream(const FstCaptureParams &p)
        : core(p.core), directory(p.output_dir),
          participants(p.participant_count),
          cpu(checkedCpu(p)),
          scheduler(*cpu, p.scheduler), identityPc(p.identity_pc),
          listen(p.roi_endpoints)
    {
        fatal_if(!cpu || !FullSystem || cpu->numContexts() != 1,
                 "FST capture requires single-threaded FS O3 cores");
        fatal_if(core >= participants || inParallelMode,
                 "FTC requires a single event queue and dense streams");
    }

    // The O3 context acquires its final ID during takeover. Register the
    // capability keys before takeover and check the ID at HANDOFF.
    void
    registerObservers()
    {
        auto *tc = cpu->tcBase(0);
        auto read = [tc] {
            using namespace X86ISA::misc_reg;
            return fst::mmuctl::State{tc->readMiscRegNoEffect(Cr0),
                tc->readMiscRegNoEffect(Cr3), tc->readMiscRegNoEffect(Cr4),
                tc->readMiscRegNoEffect(Efer)};
        };
        controls = std::make_unique<functional_mmu::Observer>(
            cpu->cpuId(), read);
        controls->registerEndpoint(tc, fst::mmuctl::Domain::Unknown);
        controls->registerEndpoint(tc->getIsaPtr(), fst::mmuctl::Domain::Unknown);
        tc->getMMUPtr()->registerFunctionalMmuControls(*controls);
        boundaries = std::make_unique<functional_arch::Observer>(
            cpu->cpuId(), tc, *controls, read, [tc] {
                return tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr2);
            });
        cpu->coreFunctionalObservation = true;
        cpu->instructionTranslationObservation = true;
    }

    std::string
    path() const
    {
        auto id = std::to_string(core);
        id.insert(0, std::to_string(participants - 1).size() - id.size(), '0');
        return directory + "/board.processor.switch" + id +
            ".core.tao_trace.tao_trace.records.micro.fst";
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
                 "FTC requires a newly active O3 on the common event queue");
        auto &group = groups[directory];
        if (group.empty())
            group.resize(participants);
        fatal_if(group.size() != participants || group[core] ||
                 cpu->tcBase(0)->contextId() != cpu->cpuId(),
                 "Duplicate or mismatched FST stream");
        group[core] = this;
        auto [it, fresh] = orders.try_emplace(directory);
        auto &order = it->second;
        if (fresh) {
            order.stream.open(directory + "/tasks.order");
            fatal_if(!order.stream, "Cannot open FTC scheduler order");
            order.stream << "FTC_SCHED_ORDER_V1 " << participants << '\n';
        }
        scheduler.start(metadata("tasks-"), core, order);
        captureTick = curTick();
        collecting = true;
        fst::capture::enable(directory, core);
        fst::archb::Header boundary;
        boundary.core = core;
        boundary.policy = fst::kStaticUopPolicySha256;
        boundary.coverage = 255;
        boundaries->attach(path(), boundary);
        const auto &pc = cpu->pcState(0);
        boundaries->arm(pc.instAddr(), pc.microPC());
        header.features |= fst::kArchitecturalBoundaryBundle |
            fst::kLogicalMmuControls | fst::kInstructionTranslations;
        instructionTranslations =
            std::make_unique<fst::InstructionTranslationWriter>(
                path() + ".ixlat.gz", core, fst::kStaticUopPolicySha256);
        header.core = depsHeader.core_id = rolesHeader.core_id = core;
        hot = openMember(path());
        deps = openMember(path() + ".deps");
        roles = openMember(path() + ".mreq");
        write(hot.get(), header);
        write(deps.get(), depsHeader);
        write(roles.get(), rolesHeader);
        requestHeader.flags = 1;
        requestHeader.core_id = core;
        requests = openMember(path() + ".sreq");
        write(requests.get(), requestHeader);
        header.features |= fst::kStoreRequestFacts;
        header.features |= fst::kFunctionalRetirement |
            fst::kRetiredFrontendFacts | fst::kStaticUopFacts;
        retirementHeader.core_id = core;
        semantics = openMember(path() + ".fsem");
        write(semantics.get(), retirementHeader);
        frontend = std::make_unique<fst::RetiredFrontendWriter>(
            path() + ".ffe.gz", core);
        staticUops = std::make_unique<fst::StaticUopWriter>(
            path() + ".uops.gz", core, fst::kStaticUopPolicySha256);
        header.features |= fst::kDynamicTranslations | (1ull << 12);
        addresses.emplace(path(), core, true,
                          fst::kStaticUopPolicySha256);
        instructionMap.emplace(core);
        header.features |= fst::kCoreFunctionalFacts;
        fst::CoreFunctionalHeader coreHeader;
        coreHeader.version = 2;
        coreHeader.header_size = 128;
        coreHeader.magic[6] = '2';
        coreHeader.core_id = core;
        coreHeader.policy_sha256 = fst::kStaticUopPolicySha256;
        const auto *isa = cpu->tcBase(0)->getIsaPtr();
        const auto &classes = isa->regClasses();
        auto &registers = coreHeader.architectural_registers;
        fatal_if(classes.size() != registers.size(),
                 "FST core functional ISA register layout mismatch");
        for (size_t i = 0; i < classes.size(); ++i) {
            fatal_if(classes[i]->type() != RegClassType(i) ||
                     classes[i]->numRegs() > UINT32_MAX,
                     "Invalid FST core ISA register class %zu", i);
            registers[i] = classes[i]->numRegs();
        }
        coreFacts = std::make_unique<fst::CoreFunctionalWriter>(
            path() + ".core.gz", coreHeader);
    }

    void
    noteKernelEntry(const KernelEntryEvent &event)
    {
        if (collecting && !ended &&
            event.source == KernelEntrySource::SynchronousFault &&
            event.contextId != UINT32_MAX &&
            dynamic_cast<const X86ISA::PageFault *>(event.fault.get()))
            retirementLedger.notePreciseFault(event.contextId,
                                               event.instructionPc);
    }

    retirement::Member
    accountRetirement(const DynInstPtr &inst, bool user)
    {
        const auto &si = *inst->staticInst;
        retirement::Member member;
        member.context = inst->tcBase()->contextId();
        member.sequence = inst->seqNum;
        member.pc = inst->pcState().instAddr();
        member.first = !si.isMicroop() || si.isFirstMicroop();
        member.last = !si.isMicroop() || si.isLastMicroop();
        const auto micro_pc = inst->pcState().microPC();
        member.rom = isRomMicroPC(micro_pc);
        bool debugPrefix = false;
        if (!member.first && !member.rom && inst->macroop) {
            debugPrefix = retirement::debugOnlyPrefix(micro_pc,
                [&](uint64_t index) {
                    const auto prefix = inst->macroop->fetchMicroop(index);
                    const auto *op = prefix.get();
                    return retirement::DebugPrefixMember{
                        op && op->isMicroop(), op && op->isFirstMicroop(),
                        op && typeid(*op) == typeid(X86ISA::MicroDebug) &&
                        retirement::debugControlName(op->getName())};
                });
            member.first = debugPrefix;
        }
        using namespace X86ISAInst::rom_labels;
        member.rom_entry = retirement::knownRomEntry(micro_pc, MicroPCRomBit,
            {extern_label_longModeInterrupt, extern_label_longModeSoftInterrupt,
             extern_label_longModeInterruptWithError,
             extern_label_legacyModeInterrupt, extern_label_initIntHalt,
             extern_label_realModeInterrupt});
        member.hardware_entry = member.rom_entry && !inst->macroop;
        fatal_if(member.rom && !inst->macroop && !member.hardware_entry &&
                 !retirementLedger.hasOpen(member.context),
                 "FST ROM record at PC %#x lacks a known entry origin",
                 member.pc);
        member.user = user;
        retirementLedger.commit(member);
        return member;
    }

    void
    flushFrontend(bool complete)
    {
        if (!pendingRoot)
            return;
        if (complete && (pendingMacro.flags & fst::kFrontendStartsMacro))
            pendingMacro.flags |= fst::kFrontendComplete;
        else
            pendingMacro.flags &= ~fst::kFrontendDsbEligible;
        frontend->append(pendingMacro);
        boundaries->macroSpan(pendingMacro,
            pendingMacro.flags & fst::kFrontendComplete);
        coreFacts->append_macro(pendingMacro);
        instructionTranslations->append(pendingMacro, *pendingFetch);
        pendingFetch.reset();
        pendingRoot = nullptr;
    }

    void
    observeFrontend(const DynInstPtr &inst, const Record &row, Addr asid,
                    const retirement::Member &retired)
    {
        using namespace fst;
        const auto &si = *inst->staticInst;
        const auto &macro = inst->macroop ? *inst->macroop : si;
        const auto &pc = inst->pcState().as<X86ISA::PCState>();
        const bool pseudo = retired.rom && !inst->macroop;
        const bool first = pseudo ? retired.hardware_entry : retired.first;
        fatal_if(si.isMicroop() && !inst->macroop && !pseudo,
                 "FST micro-op at PC %#x lacks a decoded macro", row.pc);
        if (pendingRoot && (first || row.pc != pendingMacro.pc ||
            asid != pendingMacro.address_space_id ||
            pseudo != bool(pendingMacro.flags & kFrontendPseudo) ||
            (!pseudo && pendingRoot != &macro)))
            flushFrontend(false);
        if (!pendingRoot) {
            pendingRoot = &macro;
            pendingMacro = RetiredFrontendMacro{};
            pendingMacro.begin_record = header.records;
            pendingMacro.pc = row.pc;
            pendingMacro.address_space_id = asid;
            pendingMacro.known_flags = kFrontendRequiredKnown;
            if (first)
                pendingMacro.flags |= kFrontendStartsMacro;
            if (macro.isMicroFusedMemory() || macro.isStackRegAllocation())
                pendingMacro.flags |= kFrontendSharedAllocation;
            if (pseudo || macro.usesMicrocodeService())
                pendingMacro.flags |= kFrontendMicrocode;
            if (pseudo) {
                pendingMacro.flags |= kFrontendPseudo;
                const uint64_t micro_pc = pc.microPC();
                pendingMacro.code_identity = frontend_hash(
                    kFrontendHashSeed, &micro_pc, sizeof(micro_pc));
            } else {
                fatal_if(!pc.size() || pc.size() > 15 ||
                         pc.functionalByteCount() != pc.size(),
                         "FST macro at PC %#x lacks exact decoder bytes",
                         row.pc);
                pendingMacro.flags |= kFrontendDsbEligible;
                pendingMacro.instruction_size = pc.size();
                pendingMacro.bytes = pc.functionalBytes();
                const auto context = pc.functionalDecoderContext();
                const auto identity = frontend_hash(
                    kFrontendHashSeed, &context, sizeof(context));
                pendingMacro.code_identity = frontend_hash(
                    identity, pendingMacro.bytes.data(), pc.size());
            }
            pendingFetch = pseudo ? InstructionFetchFacts::pseudo(row.pc) :
                                    pc.instructionTranslation();
            pendingMacro.semantic_identity = kFrontendHashSeed;
        }
        auto &m = pendingMacro;
        if (!pendingFetch || pendingFetch->pc != m.pc ||
            pendingFetch->bytes != m.instruction_size ||
            (!pseudo && pendingFetch->status != InstructionFetchStatus::Unknown &&
             (!pc.instructionTranslation() ||
              !same_instruction_fetch(*pendingFetch, *pc.instructionTranslation())))) {
            auto unknown = std::make_shared<InstructionFetchFacts>();
            unknown->pc = m.pc;
            unknown->bytes = m.instruction_size;
            if (pendingFetch)
                unknown->reason = InstructionFetchUnknown::ConflictingBytes;
            pendingFetch = unknown;
        }
        const auto name = si.getName();
        const uint64_t semantic_fields[] = {
            2, m.code_identity, uint64_t(si.opClass()), uint64_t(pc.microPC()),
            uint64_t(si.numSrcRegs()), uint64_t(si.numDestRegs()),
            uint64_t(name.size()), uint64_t(si.isMicroFusedMemory()),
            uint64_t(si.isStackRegAllocation()), uint64_t(si.isControl()),
            uint64_t(si.isCondCtrl()), uint64_t(si.isIndirectCtrl()),
            uint64_t(si.isCall()), uint64_t(si.isReturn()),
            uint64_t(si.isLoad()), uint64_t(si.isStore()),
            uint64_t(si.isAtomic()), uint64_t(si.isSerializing()),
            uint64_t(si.isMicroop()), uint64_t(si.isFirstMicroop()),
            uint64_t(si.isLastMicroop())};
        m.semantic_identity = frontend_hash(
            m.semantic_identity, semantic_fields, sizeof(semantic_fields));
        m.semantic_identity = frontend_hash(
            m.semantic_identity, name.data(), name.size());
        for (const bool dest : {false, true}) {
            const auto count = dest ? si.numDestRegs() : si.numSrcRegs();
            for (size_t index = 0; index < count; ++index) {
                const auto &reg = dest ? si.destRegIdx(index) :
                                         si.srcRegIdx(index);
                const uint64_t fields[] = {dest, index,
                    uint64_t(reg.classValue()), uint64_t(reg.index())};
                m.semantic_identity = frontend_hash(
                    m.semantic_identity, fields, sizeof(fields));
            }
        }
        if ((row.flags & Branch) && !(row.flags & Conditional))
            m.flags |= kFrontendUnconditionalBranch;
        if (si.isControl() && si.isMicroop() && !si.isLastMicroop())
            m.flags &= ~kFrontendDsbEligible;
        fatal_if(m.observed_uops == UINT32_MAX,
                 "FST macro at PC %#x exceeds frontend span width", row.pc);
        ++m.observed_uops;
        m.end_record = header.records + 1;
        boundaries->successfulHot(inst->seqNum, &row, header.records,
            m.begin_record, inst->functionalMacroOrigin, retired.last,
            inst->functionalBoundary, pc.microPC(), si.functionalRomKind(),
            pseudo && first, pseudo);
        frontend->observe_record(&row);
        instructionTranslations->observe_record(&row);
        auto facts = collectCoreFunctionalFacts(
            si, macro, inst->coreFunctionalFacts.get(), pseudo);
        facts.row.macro_begin = m.begin_record;
        facts.row.pc = m.pc;
        facts.row.code_identity = m.code_identity;
        facts.row.semantic_prefix_identity = m.semantic_identity;
        facts.row.micro_pc = pc.microPC();
        facts.row.record_ordinal = header.records;
        core_v2::Extension ext;
        const auto &token = inst->functionalBoundary;
        if (!pseudo) {
            ext.semantic_origin = core_v2::Origin::DecodedRoot;
            ext.allocation_policy = core_v2::AllocationPolicy::DecodedRootRules;
            ext.extension_known = 1;
        } else {
            ext.semantic_origin = core_v2::Origin::UnsupportedRom;
            if (boundaries->bound(token)) {
                ext.boundary_event = token.event();
                ext.boundary_context = token.context();
                ext.boundary_generation = token.generation();
                ext.extension_known = 4;
                if (si.functionalRomKind()) {
                    ext.rom_kind = core_v2::RomKind(si.functionalRomKind());
                    ext.extension_known |= 2;
                }
            }
            if (boundaries->qualified(token)) {
                ext.not_applicable_flags = 21;
                ext.semantic_origin = core_v2::Origin::HardwareEntryRom;
                ext.allocation_policy =
                    core_v2::AllocationPolicy::IndependentRomMember;
                ext.extension_known |= 1;
            }
        }
        core_v2::set_extension(facts.row, ext);
        boundaries->coreFactsUnknown(core_v2::unknown_applicable(facts.row));
        coreFacts->observe(&row, facts.row, facts.operands);
        if (retired.last)
            flushFrontend(true);
    }

    void
    observeStaticUop(const DynInstPtr &inst, const Record &row, Addr asid,
                     const std::vector<fst::StaticUopOperand> &operands)
    {
        using namespace fst;
        const auto &si = *inst->staticInst;
        StaticUopFactsRow facts;
        facts.flags = kStaticOperandRolesKnown;
        facts.source_count = operands.size();
        facts.destination_count = si.numDestRegs();
        facts.zero_idiom = uint8_t(si.zeroIdiom());
        // Only these static operations have M13's unqualified execution
        // descriptor. Dynamic elimination is solely a replay decision.
        if (si.isZeroIdiom() || si.isFullGprMove() || si.isFullXmmMove())
            facts.flags |= kStaticExecutionKnown;
        const bool abandoned = retirementLedger.lastPreciseFaultAbandonment();
        if (abandoned)
            facts.flags |= kStaticAbandonStoreGroups;
        const auto micro_pc = inst->pcState().microPC();
        const auto role = inst->isStoreAddress() ?
            functional_fst::StoreRole::Address : inst->isStoreData() ?
            functional_fst::StoreRole::Data : functional_fst::StoreRole::Other;
        bool pair_shape = false;
        if (role != functional_fst::StoreRole::Other && inst->macroop &&
            inst->macroop->functionalMicroops() == 2) {
            const auto address = inst->macroop->fetchMicroop(0);
            const auto data = inst->macroop->fetchMicroop(1);
            pair_shape = address && data && address->isStoreAddress() &&
                data->isStoreData() &&
                ((micro_pc == 0 && address.get() == &si) ||
                 (micro_pc == 1 && data.get() == &si));
        }
        facts.store_group = storePairer.observe(
            header.records, inst->tcBase()->contextId(), asid, row.pc,
            micro_pc, role, pair_shape, abandoned);
        if (facts.store_group)
            facts.flags |= kStaticStorePairKnown;
        if (role == functional_fst::StoreRole::Address)
            facts.store_role = StaticStoreRole::Address;
        else if (role == functional_fst::StoreRole::Data)
            facts.store_role = StaticStoreRole::Data;
        else if (si.isStore())
            facts.store_role = StaticStoreRole::Unified;
        if (role != functional_fst::StoreRole::Other && operands.size() <= 64) {
            const auto mask = operands.size() == 64 ? UINT64_MAX :
                (uint64_t{1} << operands.size()) - 1;
            facts.flags |= kStaticAddressDataKnown;
            if (role == functional_fst::StoreRole::Address)
                facts.address_operands = mask;
            else
                facts.data_operands = mask;
        }
        staticUops->observe(&row, facts, operands);
    }

    void
    memoryFacts(const DynInstPtr &inst, const Record &hot, bool no_access,
                bool discontiguous)
    {
        using namespace fastsim::fst;
        const auto micro_pc = inst->pcState().microPC();
        StoreRequestFacts facts;
        facts.record_ordinal=header.records;
        facts.hot_record_hash=dependency_record_hash(&hot);
        facts.micro_pc = micro_pc;
        facts.address = hot.address;
        facts.size = hot.size;
        facts.request_flags = inst->memReqFlags;
        const bool read_only=(hot.flags&Load) && !(hot.flags&(Store|Atomic));
        if(read_only) facts.attributes |= kMemoryRead;
        if (no_access) facts.attributes |= kStoreNoAccess;
        if (inst->isAtomic() || inst->isStoreConditional()) facts.attributes |= kStoreAtomic;
        if (inst->inHtmTransactionalState()) facts.attributes |= kStoreHtm;
        if (inst->isDataPrefetch() || inst->isReadBarrier() || inst->isWriteBarrier())
            facts.attributes |= kStoreSpecial;
        auto *saved=inst->savedRequest;
        if (saved && saved->isSplit()) facts.attributes |= kStoreSplit;
        // SplitDataRequest overrides mainReq(): its flags/mask are real, but
        // its PADDR=0 is a placeholder. Physical identity is checked below.
        const auto req=saved ? saved->mainReq() : RequestPtr{};
        if (req && (req->hasPaddr() || req->hasVaddr())) {
            // .sreq v3 carries v26 Request::Flags verbatim.
            facts.request_flags = req->getFlags();
            if (facts.request_flags & (Request::STASH_ONCE |
                Request::STASH_ONCE_UNIQUE | Request::HAS_NO_ADDR |
                Request::STORE_PREPARE | Request::REP_BULK))
                facts.attributes |= kStoreSpecial;
            if(req->isMasked()) facts.attributes |= kStoreMasked;
            if(req->isAtomic() || req->isLLSC()) facts.attributes |= kStoreAtomic;
            if(req->isSecure()) facts.attributes |= kStoreSecure;
            if(req->isUncacheable()) facts.attributes |= kStoreUncacheable;
            if(req->isStrictlyOrdered()) facts.attributes |= kStoreStrictlyOrdered;
            const bool special=req->hasNoAddr() || req->isLLSC() || req->isAtomic() ||
                req->isReadModifyWrite() || req->isSwap() || req->isMemMgmt() ||
                req->isRelease() || req->isLocalAccess() || req->isCacheMaintenance() ||
                (req->getFlags() & Request::STORE_NO_DATA);
            if(special) facts.attributes |= kStoreSpecial;
            const auto &mask=req->getByteEnable();
            bool physical_identity=!saved->isSplit() && req->hasPaddr() &&
                req->getPaddr()==hot.address;
            bool uses_paged_fragments=false;
            if(saved->isSplit() && req->hasVaddr() && req->hasContextId() &&
               hot.size && hot.size<=64 && req->getSize()==hot.size && mask.size()==hot.size &&
               req->getVaddr()<=UINT64_MAX-(hot.size-1) && hot.address<=UINT64_MAX-(hot.size-1) &&
               std::all_of(mask.begin(),mask.end(),[](bool byte){return byte;})) {
                uint64_t covered=0;
                bool contiguous=true,packets_proved=true;
                const bool paged_geometry=addresses &&
                    paged_request_fragments_match(hot.address,hot.size,inst->functionalTranslations);
                bool paged_packets=paged_geometry;
                try {
                    // At most two real cache-line packets for this <=64B schema.
                    // A virtual page boundary need not preserve physical adjacency.
                    for(unsigned index=0;covered<hot.size;++index) {
                        if(index>=2) {packets_proved=false;break;}
                        const auto part=saved->req(index);
                        if(!part || !part->hasPaddr() || !part->hasVaddr() || !part->hasContextId() ||
                           !part->getSize() || part->getSize()>hot.size-covered ||
                           part->getVaddr()!=req->getVaddr()+covered ||
                           part->getPaddr()>UINT64_MAX-(part->getSize()-1) ||
                           (!covered && part->getPaddr()!=hot.address) ||
                           part->contextId()!=req->contextId() || part->requestorId()!=req->requestorId() ||
                           uint64_t(part->getFlags())!=uint64_t(req->getFlags()) ||
                           part->isMasked() || part->isLocalAccess()) {
                            packets_proved=false;break;
                        }
                        contiguous &= part->getPaddr()==hot.address+covered;
                        paged_packets &= paged_request_packet_matches(part->getVaddr(),part->getPaddr(),
                            part->getSize(),inst->functionalTranslations);
                        covered+=part->getSize();
                    }
                } catch(const std::out_of_range&) {
                    packets_proved=false;
                }
                packets_proved &= covered==hot.size;
                physical_identity=packets_proved && (contiguous || paged_packets);
                uses_paged_fragments=physical_identity && !contiguous;
            }
            const bool identity=physical_identity && req->hasVaddr() && req->hasContextId() &&
                req->getSize()==hot.size && hot.size<=64 && mask.size()==hot.size;
            if(identity) {
                facts.attributes |= kStoreFactsComplete;
                if(uses_paged_fragments) facts.attributes |= kStorePagedFragments;
                facts.context=req->contextId();facts.requestor=req->requestorId();
                for(unsigned i=0;i<mask.size();++i) if(mask[i]) facts.byte_enable |= uint64_t(1)<<i;
                // Functional subset of LSQUnit::isOrdinaryStore, excluding
                // canWB/commit/issue/completion state and native merge outcomes.
                if(inst->isStore() && hot.size &&
                   !(facts.attributes & (kStoreNoAccess|kStoreSplit|kStoreMasked|kStoreAtomic|
                     kStoreUncacheable|kStoreStrictlyOrdered|kStoreHtm|kStoreSpecial)))
                    facts.attributes |= kStoreOrdinary;
                if(read_only && inst->isLoad() && hot.size &&
                   !(req->getFlags() & (Request::PREFETCH|Request::INST_FETCH|Request::PT_WALK)) &&
                   !(facts.attributes & (kStoreNoAccess|kStoreMasked|kStoreAtomic|
                     kStoreUncacheable|kStoreStrictlyOrdered|kStoreHtm|kStoreSpecial)))
                    facts.attributes |= kOrdinaryLoad;
            }
        }
        fatal_if(discontiguous && !(
                     facts.attributes & kStorePagedFragments),
                 "Unproven non-contiguous M13 request");
        write(requests.get(), facts);
        ++requestHeader.row_count;
    }

    void
    emit(const DynInstPtr &inst)
    {
        const auto &si = *inst->staticInst;
        const auto architectural_cpl = privilege(inst);
        const auto retired = accountRetirement(inst, architectural_cpl == 3);
        const bool hardware_entry = retirementLedger.lastHardwareEntry();
        const auto cpl = hardware_entry ? 0 : architectural_cpl;
        if (cpl == 3 && retired.first) {
            const auto *root = inst->macroop ? inst->macroop.get() : &si;
            const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(root);
            if (x86 && x86->machInst.iclass == XED_ICLASS_SYSCALL) {
                syscalls.push_back({header.records, syscalls.size(), 0,
                    inst->tcBase()->getReg(X86ISA::int_reg::Rax)});
            }
        }
        Record row;
        fatal_if(cpl != 0 && cpl != 3, "Unsupported FST privilege %u", cpl);
        lastUser = cpl == 3;
        const int op = wireOp(si.opClass());
        row.op = cpl == 0 ? -(op + 2) : op;
        row.pc = inst->pcState().instAddr();
        if (si.isMicroop())
            row.flags |= Micro | (si.isLastMicroop() ? LastMicro : 0);
        if (fstProgramBranch(si.isArchitecturalBranch(), si.isControl(),
                             si.isMicrocodeControl())) {
            std::unique_ptr<PCStateBase> next(inst->pcState().clone());
            si.advancePC(*next);
            row.nextPc = next->instAddr();
            row.flags |= Branch | Outcome;
            if (si.isCondCtrl()) row.flags |= Conditional;
            if (si.isIndirectCtrl()) row.flags |= Indirect;
            if (si.isCall()) row.flags |= Call;
            if (si.isReturn()) row.flags |= Return;
            // Match IEW even when an unconditional jump targets fall-through.
            if (inst->isUncondCtrl() || inst->pcState().branching()) {
                row.flags |= Taken;
                row.target = row.nextPc;
            }
        }
        // M13 v7 encodes barriers independently in static/core facts.
        if (si.isSerializing())
            row.flags |= Serialize;

        bool discontiguous = false;
        auto role = fst::MemoryRequestRole::Data;
        if (si.isMemRef() && inst->readPredicate() &&
            inst->readMemAccPredicate()) {
            // The v26 LSQ binds the first PA and the translated prefix
            // in virtual order even for discontiguous physical pages.
            fatal_if(!inst->effAddrValid() || !inst->effSize ||
                     inst->effSize > UINT16_MAX,
                     "FST core %u PC %#x has no representable access",
                     core, row.pc);
            for (const auto &part : inst->functionalTranslations) {
                if (part.physical_address != inst->physEffAddr +
                    (part.virtual_address - inst->effAddr))
                    discontiguous = true;
            }
            row.flags |= Physical;
            if (si.isLoad()) row.flags |= Load;
            if (si.isStore()) row.flags |= Store;
            if (si.isAtomic()) row.flags |= Atomic;
            row.address = inst->physEffAddr;
            row.size = inst->effSize;
            if (inst->memReqFlags & Request::NO_ACCESS)
                role = fst::MemoryRequestRole::NoAccess;
            else if (si.isDataPrefetch())
                role = fst::MemoryRequestRole::SoftwarePrefetch;
            const auto kinds = row.flags & (Load | Store | Atomic);
            fatal_if((role == fst::MemoryRequestRole::NoAccess &&
                      kinds != Store) ||
                     (role == fst::MemoryRequestRole::SoftwarePrefetch &&
                      kinds != Load), "FST incompatible memory role");
        }

        const auto *normalization = inst->coreFunctionalFacts.get();
        const auto regIndex = [normalization](const RegId &reg, size_t slot) {
            if (normalization && slot < normalization->operands().size()) {
                const auto &operand = normalization->operands()[slot];
                if (operand.flags & fastsim::fst::kCoreFlatKnown)
                    return RegIndex(operand.flattened_index);
            }
            return reg.index();
        };

        std::set<RegKey> source_regs;
        std::map<uint32_t, unsigned> distances;
        std::vector<fst::StaticUopOperand> operands;
        fatal_if(si.numSrcRegs() > 256,
                 "FST static UOP source count exceeds wire width");
        operands.resize(si.numSrcRegs());
        for (unsigned i = 0; i < si.numSrcRegs(); ++i) {
            const auto &reg = si.srcRegIdx(i);
            const int cls = registerClass(reg);
            operands[i].consumer_operand = i;
            if (cls < 0)
                continue;
            const auto normalized = regIndex(reg, i);
            const RegKey key{cls, normalized};
            source_regs.insert(key);
            const auto found = writers.find(key);
            uint32_t distance = 0;
            if (found != writers.end()) {
                const auto delta = header.records - found->second;
                fatal_if(delta > UINT32_MAX,
                         "FST dependency distance overflow");
                distance = delta;
                // When several operands share a producer, keep a stable
                // register class independent of their encoded operand order.
                const auto [entry, inserted] = distances.emplace(distance, cls);
                if (!inserted)
                    entry->second = std::min(entry->second, unsigned(cls));
            }
            auto &operand = operands[i];
            operand.reg_class = cls;
            operand.producer_distance = distance;
            if (reg.is(IntRegClass)) {
                operand.producer_role = 1;
            } else if (reg.is(CCRegClass)) {
                operand.producer_role =
                    normalized == X86ISA::cc_reg::_CfIdx ? 2 :
                    normalized == X86ISA::cc_reg::_OfIdx ? 3 : 4;
            }
        }
        fatal_if(source_regs.size() > 255, "Too many FST source registers");
        row.sources = source_regs.size();
        std::array<unsigned, 4> counts{};
        for (unsigned i = 0; i < si.numDestRegs(); ++i) {
            const auto &reg = si.destRegIdx(i);
            const int cls = registerClass(reg);
            if (cls < 0)
                continue;
            fatal_if(++counts[cls] > 31, "Too many FST register destinations");
            ++row.destinations;
            writers[{cls, regIndex(reg, si.numSrcRegs() + i)}] = header.records;
        }
        std::vector<uint32_t> extra;
        unsigned index = 0;
        for (const auto &[distance, cls] : distances) {
            if (index < 4) {
                row.distances[index] = distance;
                row.classes[index++] = cls;
            } else {
                extra.push_back(distance);
            }
        }
        for (unsigned i = 0; i < 4; ++i)
            row.classes[i] |= counts[i] << 3;

        const Addr asid = root(inst);
        fatal_if(!asid, "FST core %u cannot identify address space at PC %#x",
                 core, row.pc);
        uint32_t token = 0;
        if (row.size) {
            fatal_if(!inst->effAddrValid(),
                     "FST translated request lacks its committed VA");
            token = addresses->token(header.records, asid, inst->effAddr,
                                     row.address, row.size);
            if (token) {
                row.flags |= FstAddressObservation::TokenFlag;
                row.packed |= token;
            }
        }
        if (addressSpaces.empty() || addressSpaces.back().root != asid)
            addressSpaces.push_back({header.records, asid});
        write(hot.get(), row);
        controls->bind(inst->seqNum, header.records, &row,
                       inst->mmuControlGeneration);
        const auto hash = fst::dependency_record_hash(&row);
        if (row.flags & (Load | Store | Atomic))
            memoryFacts(inst, row, role == fst::MemoryRequestRole::NoAccess,
                        discontiguous);
        observeFrontend(inst, row, asid, retired);
        observeStaticUop(inst, row, asid, operands);
        if (hardware_entry) {
            fatal_if(!(row.flags & Micro) || row.op >= -1,
                     "FST hardware entry lacks kernel microcode identity");
            const uint32_t flags = 1u |
                (retirementLedger.lastPreciseFaultAbandonment() ? 2u : 0u);
            write(semantics.get(), fst::RetirementRow{
                header.records, hash, flags});
            ++retirementHeader.row_count;
        }
        if (!extra.empty()) {
            const fst::DependencyRow extension{
                header.records, static_cast<uint32_t>(extra.size()), hash};
            write(deps.get(), extension);
            for (auto distance : extra)
                write(deps.get(), distance);
            ++depsHeader.extension_count;
            depsHeader.extra_distance_count += extra.size();
        }
        rolesHeader.stream_hash =
            fst::memory_request_stream_hash(rolesHeader.stream_hash, &row);
        if (row.size)
            addresses->observe(header.records, &row, token, asid,
                               inst->effAddr, row.size,
                               inst->functionalTranslations,
                               discontiguous);
        if (role != fst::MemoryRequestRole::Data) {
            const fst::MemoryRequestRow relation{
                header.records, hash, uint32_t(inst->pcState().microPC()), role};
            write(roles.get(), relation);
            ++rolesHeader.row_count;
        }
        instructionMap->observe(asid, inst);
        ++header.records;
    }

    void
    writeBoundary() const
    {
        std::ofstream boundary(metadata("boundary-") + ".json");
        boundary << "{\"core_id\":" << core
                 << ",\"source_cpu_id\":" << cpu->cpuId()
                 << ",\"records\":" << header.records
                 << ",\"identity_pc\":" << identityPc
                 << ",\"cycle_ticks\":" << cpu->clockPeriod()
                 << ",\"capture_start_tick\":" << captureTick
                 << ",\"common_begin_tick\":" << beginTick
                 << ",\"warmup_records\":" << *warmup
                 << ",\"common_end_tick\":" << endTick;
        if (listen) {
            boundary << ",\"address_space_root\":" << start->event.root
                     << ",\"start_anchor_ordinal\":" << start->ordinal
                     << ",\"end_anchor_ordinal\":" << stop->ordinal
                     << ",\"start_pc\":" << start->event.pc
                     << ",\"end_pc\":" << stop->event.pc
                     << ",\"local_start_tick\":" << start->event.tick
                     << ",\"local_end_tick\":" << stop->event.tick;
        }
        boundary << ",\"static_uop_policy_sha256\":\"";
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
        if (!syscalls.empty()) {
            header.metadataOffset = sizeof(Header) + header.records * sizeof(Record);
            header.syscallCount = syscalls.size();
            header.syscallWidth = sizeof(Syscall);
            header.features |= 1ull << 3;
            for (const auto &row : syscalls)
                write(hot.get(), row);
        }

        requestHeader.record_count = header.records;
        requestHeader.stream_hash = rolesHeader.stream_hash;
        closeMember(requests, requestHeader);
        depsHeader.record_count = rolesHeader.record_count = header.records;
        closeMember(hot, header);
        closeMember(deps, depsHeader);
        closeMember(roles, rolesHeader);
        flushFrontend(false);
        boundaries->closeAdmission();
        boundaries->forceClose();
        fatal_if(!boundaries->finished(), "Incomplete FST observer close");
        instructionTranslations->finish(header.records);
        frontend->finish(header.records);
        staticUops->finish(header.records);
        coreFacts->finish(header.records);
        retirementHeader.record_count = header.records;
        retirementHeader.stream_hash = rolesHeader.stream_hash;
        closeMember(semantics, retirementHeader);
        addresses->finish(header.records, rolesHeader.stream_hash);
        instructionMap->finish(path(), header.records);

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
            fatal_if(!s || !s->collecting || s->warmup ||
                     s->listen != listen || s->lastRecord || s->pending,
                     "FTC invalid measurement transition");
            s->warmup = s->header.records;
            s->beginTick = curTick();
            s->scheduler.openWindow();
        }
    }

    void
    close()
    {
        for (auto *s : groups.at(directory)) {
            fatal_if(!s || !s->collecting || !s->warmup ||
                     s->lastRecord || s->pending ||
                     s->header.records <= *s->warmup ||
                     (listen && !s->stop), "Incomplete FTC window");
            s->collecting = false;
            s->ended = true;
            s->endTick = curTick();
            s->finish();
        }
        auto &order = orders.at(directory);
        order.stream << "END " << order.next << '\n';
        order.stream.close();
        fatal_if(!order.stream, "Cannot close FTC scheduler order");
        orders.erase(directory);
    }

    void
    advance(const DynInstPtr &inst)
    {
        lastRecord.reset();
        const auto &si = *inst->staticInst;
        lastPc = inst->pcState().instAddr();
        if (!retirementLedger.lastHardwareEntry() &&
            (!si.isMicroop() || si.isLastMicroop()))
        {
            if (lastUser && lastPc == identityPc)
                scheduler.identify(lastPc, header.records - 1);
            else if (!lastUser)
                scheduler.retire(lastPc, header.records - 1);
        }
        if (!pending)
            return;
        const auto edge = *pending;
        pending.reset();
        fatal_if(edge.sequence != inst->seqNum || edge.pc != lastPc,
                 "FTC boundary has no corresponding retired record");
        scheduler.checkWorker();
        const Anchor anchor{edge, header.records - 1};
        if (edge.begin) {
            fatal_if(start, "Duplicate FTC begin event");
            start = anchor;
            if (!warmup)
                measure();
        } else {
            fatal_if(!start || stop || start->event.root != edge.root,
                     "Unmatched FTC end event");
            stop = anchor;
            const auto &group = groups.at(directory);
            if (std::all_of(group.begin(), group.end(),
                            [](auto *s) { return s && s->stop; }))
                close();
        }
    }

    void
    retire(const DynInstPtr &inst)
    {
        // Stack synchronization is a local timing action.
        if (!collecting || inst->notAnInst() || inst->stackSync)
            return;
        emit(inst);
        lastRecord = inst->seqNum;
    }
};

FstCapture::FstCapture(const FstCaptureParams &p)
    : ProbeListenerObject(p), stream(std::make_unique<Stream>(p))
{
}

FstCapture::~FstCapture() = default;

void
FstCapture::startCapture()
{
    stream->open();
}

// Explicit controls operate on the entire group between simulation calls.
// Per-core observers instead use the validated, sequence-bound event below.
void
FstCapture::beginMeasurement()
{
    fatal_if(stream->listen, "FTC already uses ROI events");
    stream->measure();
}

void
FstCapture::finishCapture()
{
    fatal_if(stream->listen, "FTC already uses ROI events");
    stream->close();
}

void
FstCapture::endpoint(const RoiEndpoint &event)
{
    fatal_if(!stream->collecting || stream->pending,
             "FTC missed a retirement boundary");
    stream->pending = event;
}

void
FstCapture::regProbeListeners()
{
    stream->registerObservers();
    using Active = ProbeListenerArg<FstCapture, uint64_t>;
    connectListener<Active>(this, "ActiveCycles", &FstCapture::activeCycles);
    if (stream->listen) {
        using Edge = ProbeListenerArg<FstCapture, RoiEndpoint>;
        fatal_if(!getProbeManager()->getFirstProbePoint("RoiEndpoint"),
                 "FTC could not find RoiEndpoint");
        connectListener<Edge>(this, "RoiEndpoint", &FstCapture::endpoint);
    }
    using Listener = ProbeListenerArg<FstCapture, DynInstPtr>;
    connectListener<Listener>(this, "Commit", &FstCapture::commit);
    connectListener<Listener>(this, "CommitMiscRegsApplied",
                                  &FstCapture::postCommit);
    {
        using KernelListener = ProbeListenerArg<FstCapture, KernelEntryEvent>;
        connectListener<KernelListener>(
            this, "KernelEntry", &FstCapture::kernelEntry);
    }
    connectListener<Listener>(this, "CommitPCAdvanced",
                              &FstCapture::postAdvance);
}

void
FstCapture::activeCycles(const uint64_t &delta)
{
    if (stream->collecting)
        stream->scheduler.active(delta);
}

void
FstCapture::commit(const DynInstPtr &inst)
{
    stream->retire(inst);
}

void
FstCapture::postCommit(const DynInstPtr &inst)
{
    if (!stream->collecting || stream->lastRecord != inst->seqNum)
        return;
    stream->controls->seal(inst->seqNum, inst->mmuControlGeneration);
    stream->boundaries->postUpdateSeal(inst->seqNum);
}

void
FstCapture::postAdvance(const DynInstPtr &inst)
{
    if (!stream->collecting || stream->lastRecord != inst->seqNum)
        return;
    const auto &pc = stream->cpu->pcState(0).as<X86ISA::PCState>();
    stream->boundaries->postAdvance(inst->seqNum, pc.microPC(),
                                    pc.functionalBoundary());
    // Both the deferred control writes and the next PC are now final.
    stream->advance(inst);
}

void
FstCapture::kernelEntry(const KernelEntryEvent &event)
{
    stream->noteKernelEntry(event);
}

} // namespace gem5::o3
