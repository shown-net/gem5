// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/probe/fst_capture.hh"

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

#include "arch/x86/faults.hh"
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
#include "cpu/o3/probe/calibration_marker.hh"
#include "cpu/o3/probe/fst_address_observation.hh"
#include "cpu/o3/probe/fst_branch_observation.hh"
#include "cpu/o3/probe/fst_cpl_oracle.hh"
#include "cpu/o3/probe/fst_dependencies.hh"
#include "cpu/o3/probe/fst_instruction_map.hh"
#include "cpu/o3/probe/fst_memory_requests.hh"
#include "cpu/o3/probe/fst_native_oracle.hh"
#include "cpu/o3/probe/fst_op_class.hh"
#include "cpu/o3/probe/fst_retirement.hh"
#include "cpu/o3/probe/fst_static_uops.hh"
#include "cpu/o3/probe/fst_thread_state.hh"
#include "cpu/o3/probe/functional_store_pair.hh"
#include "cpu/o3/probe/perf_retirement.hh"
#include "cpu/o3/probe/retired_frontend_facts.hh"
#include "cpu/o3/probe/static_uop_policy.hh"
#include "mem/retired_load_miss.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"
#include "fst_container_output.hh"

namespace gem5::o3
{

namespace
{

namespace fst = fastsim::fst;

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
    uint64_t features = (1 << 2) | (1 << 4) | (1 << 8) | (1 << 10) |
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

struct Syscall
{
    uint64_t record = 0, ordinal = 0, tid = 0, number = 0;
    std::array<uint64_t, 6> args{};
    uint64_t result = 0, preTime = 0, postTime = 0;
    uint32_t error = 0, preCpu = 0, postCpu = 0;
    uint16_t valid = 0;
    uint8_t argc = 0, flags = 0;
    uint64_t reserved = 0;
};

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
static_assert(sizeof(Syscall) == 128);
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
    using ReturnKey = std::tuple<Addr, RegVal, Addr>;
    using RegKey = std::pair<unsigned, RegIndex>;
    using Endpoint = CalibrationMarker::Endpoint;
    using EndpointEvent = CalibrationMarker::EndpointEvent;

    struct Candidate
    {
        ReturnKey current;
        RegVal rax;
        std::optional<ReturnKey> gatewayReturn;
        Syscall syscall;
    };

    struct TeamAnchor
    {
        EndpointEvent event;
        uint64_t ordinal;
    };

    static inline std::map<std::string, std::vector<Stream *>> groups;
    std::multimap<ReturnKey, std::pair<Stream *, size_t>> pendingReturns;

    const unsigned core;
    const std::string directory;
    const bool mirror;
    const bool referenceOnly;
    const bool functionalRetirement;
    const bool translationOrigins;
    const bool nativeTaskClock;
    const uint64_t commonUserTarget;
    const bool teamMarker;
    const bool externalMeasurement;
    const unsigned participants;
    const std::vector<Addr> begins, ends;
    const std::vector<uint64_t> workIds;
    CPU *const cpu;
    FstBranchObservation branches{core};
    std::unique_ptr<FstThreadState> threadState;
    std::optional<FstCplOracle> cplOracle;
    std::map<uint64_t, unsigned> argCounts;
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
    retirement::BoundaryStream retirementBoundaries;
    uint64_t retirementOwnerUnknown = 0;
    std::vector<std::pair<uint32_t, uint64_t>> pendingNativeRetirements;
    unsigned nativeDrainPolls = 0;
    bool oraclesFrozen = false;
    functional_fst::StorePairer storePairer;
    fst::RetiredFrontendMacro pendingMacro;
    const StaticInst *pendingRoot = nullptr;
    std::vector<Syscall> syscalls;
    std::vector<AsMapEntry> addressSpaces;
    std::map<RegKey, uint64_t> writers;
    std::optional<Candidate> candidate;
    std::optional<EndpointEvent> pendingTeamEndpoint;
    std::optional<InstSeqNum> lastTeamRecord;
    std::optional<TeamAnchor> teamStart, teamEnd;
    uint64_t teamExecutionEnd = 0;
    uint64_t teamEndMacros = 0, teamEndUserRecords = 0, teamEndUserMacros = 0;
    Tick teamCaptureStartTick = 0;
    uint64_t macros = 0, work = 0;
    uint64_t userRecords = 0, userMacros = 0;
    uint64_t warmupRecords = 0, warmupMacros = 0;
    uint64_t warmupUserRecords = 0, warmupUserMacros = 0;
    Addr workerRoot = 0;
    Tick commonEndTick = 0;
    Tick measurementStartTick = 0;
    unsigned triggerCore = 0;
    bool collecting = false;
    bool measuring = false;
    std::array<uint64_t, 3> retiredMissesAtStart{};
    bool started = false, ended = false;

    explicit Stream(const FstCaptureParams &p)
        : core(p.core), directory(p.output_dir), mirror(p.mirror),
          referenceOnly(p.reference_only),
          functionalRetirement(p.functional_retirement),
          translationOrigins(p.functional_translation_origins),
          nativeTaskClock(p.functional_task_clock),
          commonUserTarget(p.common_user_target),
          teamMarker(p.marker_team),
          externalMeasurement(!teamMarker && p.begin_pcs.empty()),
          participants(teamMarker || externalMeasurement ?
                       p.participant_count : p.begin_pcs.size()),
          begins(p.begin_pcs), ends(p.end_pcs), workIds(p.work_ids),
          cpu(dynamic_cast<CPU *>(p.manager))
    {
        fatal_if(!cpu || !FullSystem || cpu->numContexts() != 1,
                 "FST capture requires single-threaded FS O3 cores");
        fatal_if(core >= participants || ends.size() != begins.size() ||
                 workIds.size() != begins.size() ||
                 (externalMeasurement && !commonUserTarget) ||
                 (!teamMarker && !externalMeasurement && p.participant_count &&
                  participants != p.participant_count),
                 "Invalid FST worker configuration");
        fatal_if(teamMarker && (!begins.empty() || commonUserTarget ||
                 referenceOnly || !functionalRetirement || nativeTaskClock ||
                 p.thread_state_marker_pc),
                 "Team Marker requires functional retirement and its window");
        fatal_if(translationOrigins &&
                 (!(teamMarker || externalMeasurement) ||
                  !functionalRetirement || referenceOnly),
                 "FST translation origins require native functional capture");
        std::set<Addr> unique(begins.begin(), begins.end());
        unique.insert(ends.begin(), ends.end());
        fatal_if(unique.size() != begins.size() * 2 || unique.count(0),
                 "FST BEGIN and END PCs must all be distinct and nonzero");
        fatal_if(p.syscall_numbers.size() != p.syscall_arg_counts.size(),
                 "FST syscall numbers/counts differ in length");
        for (size_t i = 0; i < p.syscall_numbers.size(); ++i) {
            fatal_if(p.syscall_arg_counts[i] > 6 ||
                     !argCounts.emplace(p.syscall_numbers[i],
                                        p.syscall_arg_counts[i]).second,
                     "Invalid FST syscall argument declaration");
        }
        if (p.thread_state_marker_pc || nativeTaskClock)
            threadState = std::make_unique<FstThreadState>(p, cpu);
        if (externalMeasurement)
            cplOracle.emplace(directory, core);
    }

    std::string
    path() const
    {
        return directory + "/core" + std::to_string(core) +
            ".records.micro.fst";
    }

    std::array<uint64_t, 3>
    retiredMisses() const
    {
        const auto &stats = cpu->memoryLoadRetiredStats;
        return {uint64_t(stats.L1_MISS.value()), uint64_t(stats.L2_MISS.value()),
                uint64_t(stats.L3_MISS.value())};
    }

    void
    open()
    {
        auto &group = groups[directory];
        if (group.empty())
            group.resize(participants);
        fatal_if(group.size() != participants || group[core] ||
                 cpu->fstCaptureMemory, "Duplicate FST stream");
        std::shared_ptr<FstThreadState::Group> schedulerGroup;
        for (const auto *stream : group) {
            fatal_if(stream &&
                     (stream->commonUserTarget != commonUserTarget ||
                      stream->teamMarker != teamMarker ||
                      stream->externalMeasurement != externalMeasurement ||
                      bool(stream->threadState) != bool(threadState) ||
                      stream->nativeTaskClock != nativeTaskClock),
                     "Inconsistent FST common target or measurement mode");
            if (stream && stream->threadState)
                schedulerGroup = stream->threadState->group();
        }
        group[core] = this;
        cpu->coreFunctionalObservation = !referenceOnly;
        if (!teamMarker)
            collecting = externalMeasurement;
        if (referenceOnly)
            return;
        if (threadState)
            threadState->open(schedulerGroup);
        if (threadState && externalMeasurement) {
            perf_cache_native::observer().prepare(core);
            retirementBoundaries.open(directory, core);
        }
        cpu->fstCaptureMemory = true;
        fst::capture::enable(directory, core, mirror);
        header.core = depsHeader.core_id = rolesHeader.core_id = core;
        hot = openMember(path());
        deps = openMember(path() + ".deps");
        roles = openMember(path() + ".mreq");
        write(hot.get(), header);
        write(deps.get(), depsHeader);
        write(roles.get(), rolesHeader);
        if (functionalRetirement) {
            header.features |= fst::kFunctionalRetirement |
                fst::kRetiredFrontendFacts | fst::kStaticUopFacts;
            retirementHeader.core_id = core;
            semantics = openMember(path() + ".fsem");
            write(semantics.get(), retirementHeader);
            frontend = std::make_unique<fst::RetiredFrontendWriter>(
                path() + ".ffe.gz", core);
            staticUops = std::make_unique<fst::StaticUopWriter>(
                path() + ".uops.gz", core, fst::kStaticUopPolicySha256);
            if (teamMarker || externalMeasurement) {
                header.features |= fst::kDynamicTranslations | (1ull << 12);
                addresses.emplace(path(), core, translationOrigins,
                                  fst::kStaticUopPolicySha256);
                instructionMap.emplace(core);
            }
            if (teamMarker) {
                header.features |= fst::kCoreFunctionalFacts;
                fst::CoreFunctionalHeader coreHeader;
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
        }
    }

    void
    noteKernelEntry(const KernelEntryEvent &event)
    {
        if (functionalRetirement && collecting && !ended &&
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
        if (retirementBoundaries.opened()) {
            // Attribute the complete hardware entry to the kernel even when
            // its first members retire before the architectural CPL switch.
            member.user = user && !retirementLedger.isHardwareEntry(member);
            member.measured = measuring;
            member.owner = threadState->retirementOwner(
                inst, header.records, measuring, member.user);
            if (measuring && !member.owner)
                ++retirementOwnerUnknown;
            member.software_prefetch = si.isDataPrefetch();
            member.read = !member.software_prefetch &&
                (si.isLoad() || si.isAtomic());
            member.write = !member.software_prefetch &&
                (si.isStore() || si.isAtomic());
            member.unsupported = (member.read || member.write) &&
                (!inst->readPredicate() || !inst->readMemAccPredicate());
            const bool open = retirementLedger.hasOpen(member.context);
            if (debugPrefix || member.rom_entry ||
                (member.first && open) || (!member.first && !open)) {
                retirementBoundaries.record(header.records, member.context,
                    member.pc, member.first || member.rom_entry,
                    member.rom_entry, debugPrefix, open);
            }
        }
        retirementLedger.commit(member);
        if (member.measured && member.read && !member.hardware_entry &&
            !retirementLedger.lastHardwareEntry()) {
            const auto native = TaoTraceNativeAccessRegistry::snapshot(
                member.context, member.sequence);
            const auto request = inst->savedRequest ?
                inst->savedRequest->mainReq() : nullptr;
            const auto extension = request ?
                request->getExtension<TaoTraceRubyResponseExtension>() : nullptr;
            if (native.found && !native.resolved() &&
                (native.responses < native.admissions ||
                 native.bypassResponses < native.bypassAccepted)) {
                TaoTraceNativeAccessRegistry::holdFstRetirement(
                    member.context, member.sequence);
                pendingNativeRetirements.emplace_back(member.context,
                                                       member.sequence);
            } else {
                auto facts = fst_oracle::nativeFacts(native, native.resolved());
                if (!native.found && extension && extension->resolved()) {
                    facts = fst_oracle::nativeFacts(*extension, true);
                } else if (extension && extension->resolved() &&
                           !facts.retiredMiss.seen) {
                    facts.retiredMiss = extension->retiredMiss;
                }
                // Missing or malformed terminal facts remain unknown. Only
                // an observed outstanding response participates in the drain.
                retirementLedger.resolveNative(member.context, member.sequence,
                                               facts);
            }
        }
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
        if (coreFacts)
            coreFacts->append_macro(pendingMacro);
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
            pendingMacro.semantic_identity = kFrontendHashSeed;
        }
        auto &m = pendingMacro;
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
        if (si.isControl() && !si.isCondCtrl())
            m.flags |= kFrontendUnconditionalBranch;
        if (si.isControl() && si.isMicroop() && !si.isLastMicroop())
            m.flags &= ~kFrontendDsbEligible;
        fatal_if(m.observed_uops == UINT32_MAX,
                 "FST macro at PC %#x exceeds frontend span width", row.pc);
        ++m.observed_uops;
        m.end_record = header.records + 1;
        frontend->observe_record(&row);
        if (coreFacts) {
            auto facts = collectCoreFunctionalFacts(
                si, macro, inst->coreFunctionalFacts.get(), pseudo);
            facts.row.macro_begin = m.begin_record;
            facts.row.pc = m.pc;
            facts.row.code_identity = m.code_identity;
            facts.row.semantic_prefix_identity = m.semantic_identity;
            facts.row.micro_pc = pc.microPC();
            coreFacts->observe(&row, facts.row, facts.operands);
        }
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
    sample(const DynInstPtr &inst)
    {
        candidate.reset();
        if (!collecting || ended || inst->notAnInst() || privilege(inst) != 3)
            return;
        auto &pending = groups.at(directory).front()->pendingReturns;
        const auto *macro = dynamic_cast<const X86ISA::X86StaticInst *>(
            inst->macroop.get());
        const bool entry = macro && inst->staticInst->isFirstMicroop() &&
            inst->macroop->getName() == "syscall" &&
            macro->machInst.mode.submode == X86ISA::SixtyFourBitMode;
        if (!entry && pending.empty())
            return;
        auto *tc = inst->tcBase();
        const Addr pc = inst->pcState().instAddr();
        const Addr asid = root(inst);
        const auto rsp = tc->getReg(X86ISA::int_reg::Rsp);
        const auto rax = tc->getReg(X86ISA::int_reg::Rax);
        const ReturnKey key{asid, rsp, pc};
        if (!entry && pending.find(key) == pending.end())
            return;
        candidate.emplace();
        candidate->current = key;
        candidate->rax = rax;
        if (!entry)
            return;
        candidate->gatewayReturn = ReturnKey{
            asid, rsp, pc + macro->size()};
        auto &row = candidate->syscall;
        row.number = rax;
        row.preCpu = core;
        row.valid = 1 << 6;
        const auto count = argCounts.find(rax);
        if (count != argCounts.end()) {
            const std::array argRegs{
                X86ISA::int_reg::Rdi, X86ISA::int_reg::Rsi,
                X86ISA::int_reg::Rdx, X86ISA::int_reg::R10,
                X86ISA::int_reg::R8, X86ISA::int_reg::R9};
            row.argc = count->second;
            row.valid |= 1;
            for (unsigned i = 0; i < row.argc; ++i)
                row.args[i] = tc->getReg(argRegs[i]);
        }
    }

    void
    confirmSyscall()
    {
        if (!candidate)
            return;
        auto &pending = groups.at(directory).front()->pendingReturns;
        const auto [first, end] = pending.equal_range(candidate->current);
        if (first != end && std::next(first) == end) {
            const auto [owner, index] = first->second;
            auto &row = owner->syscalls[index];
            row.result = candidate->rax;
            row.postCpu = core;
            row.valid |= (1 << 1) | (1 << 2) | (1 << 7);
            const auto result = static_cast<int64_t>(row.result);
            if (result < 0 && result >= -4095) {
                row.flags |= 1;
                row.error = -result;
                row.valid |= 1 << 3;
            }
        }
        pending.erase(first, end);
        if (candidate->gatewayReturn) {
            auto &row = candidate->syscall;
            row.record = header.records;
            row.ordinal = syscalls.size();
            pending.emplace(*candidate->gatewayReturn,
                            std::make_pair(this, syscalls.size()));
            syscalls.push_back(row);
        }
        candidate.reset();
    }

    void
    emit(const DynInstPtr &inst)
    {
        const auto &si = *inst->staticInst;
        const auto architectural_cpl = privilege(inst);
        retirement::Member retired;
        if (functionalRetirement)
            retired = accountRetirement(inst, architectural_cpl == 3);
        const bool hardware_entry =
            functionalRetirement && retirementLedger.lastHardwareEntry();
        const auto cpl = hardware_entry ? 0 : architectural_cpl;
        const bool completesMacro = !si.isMicroop() || si.isLastMicroop();
        if (cplOracle)
            cplOracle->retirement(cpl == 3, completesMacro);
        if (completesMacro)
            ++macros;
        if (cpl == 3) {
            ++userRecords;
            if (completesMacro)
                ++userMacros;
        }
        if (referenceOnly) {
            ++header.records;
            return;
        }
        Record row;
        fatal_if(cpl != 0 && cpl != 3, "Unsupported FST privilege %u", cpl);
        const auto op = fstOpClassNumbers.at(si.opClass());
        fatal_if(op < 0, "Unsupported FST OpClass at PC %#x",
                 inst->pcState().instAddr());
        row.op = cpl == 0 ? -(op + 2) : op;
        row.pc = inst->pcState().instAddr();
        if (si.isMicroop())
            row.flags |= Micro | (si.isLastMicroop() ? LastMicro : 0);
        if (si.isControl()) {
            std::unique_ptr<PCStateBase> next(inst->pcState().clone());
            si.advancePC(*next);
            row.nextPc = next->instAddr();
            row.flags |= Branch | Outcome;
            if (si.isCondCtrl()) row.flags |= Conditional;
            if (si.isIndirectCtrl()) row.flags |= Indirect;
            if (si.isCall()) row.flags |= Call;
            if (si.isReturn()) row.flags |= Return;
            if (inst->pcState().branching()) {
                row.flags |= Taken;
                row.target = row.nextPc;
            }
        }
        if (si.isSerializing() || si.isReadBarrier() || si.isWriteBarrier())
            row.flags |= Serialize;

        auto role = fst::MemoryRequestRole::Data;
        if (si.isMemRef() && inst->readPredicate() &&
            inst->readMemAccPredicate()) {
            const auto &memory = inst->fstMemory;
            fatal_if(!memory.representable ||
                     memory.size > std::numeric_limits<uint16_t>::max() ||
                     (memory.discontiguous && (!addresses || memory.noAccess)),
                     "FST core %u sequence %llu PC %#x has an unrepresentable"
                     " memory access (fragments, mask, or absent request)",
                     core, inst->seqNum, row.pc);
            row.flags |= Physical;
            if (si.isLoad()) row.flags |= Load;
            if (si.isStore()) row.flags |= Store;
            if (si.isAtomic()) row.flags |= Atomic;
            row.address = memory.physical;
            row.size = memory.size;
            if (memory.noAccess)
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
        if (staticUops) {
            fatal_if(si.numSrcRegs() > 256,
                     "FST static UOP source count exceeds wire width");
            operands.resize(si.numSrcRegs());
        }
        for (unsigned i = 0; i < si.numSrcRegs(); ++i) {
            const auto &reg = si.srcRegIdx(i);
            const int cls = registerClass(reg);
            if (staticUops)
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
            if (staticUops) {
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

        confirmSyscall();
        const Addr asid = root(inst);
        fatal_if(!asid, "FST core %u cannot identify address space at PC %#x",
                 core, row.pc);
        uint32_t token = 0;
        if (addresses && row.size) {
            fatal_if(!inst->effAddrValid(),
                     "FST translated request lacks its committed VA");
            token = addresses->token(header.records, asid, inst->effAddr,
                                     row.address, row.size);
            if (token) {
                row.flags |= FstAddressObservation::TokenFlag;
                row.packed |= token;
                header.features |= FstAddressObservation::TokenFeature;
            }
        }
        if (addressSpaces.empty() || addressSpaces.back().root != asid)
            addressSpaces.push_back({header.records, asid});
        write(hot.get(), row);
        const auto hash = fst::dependency_record_hash(&row);
        if (frontend) {
            observeFrontend(inst, row, asid, retired);
            observeStaticUop(inst, row, asid, operands);
        }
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
        if (addresses && row.size)
            addresses->observe(header.records, &row, token, asid,
                               inst->effAddr, row.size,
                               inst->functionalTranslations,
                               inst->fstMemory.discontiguous);
        if (role != fst::MemoryRequestRole::Data) {
            const fst::MemoryRequestRow relation{
                header.records, hash, uint32_t(inst->pcState().microPC()), role};
            write(roles.get(), relation);
            ++rolesHeader.row_count;
        }
        if (cpl == 3 && completesMacro && si.isCondCtrl() &&
            !si.isIndirectCtrl())
            branches.observe(header.records, row.pc, row.nextPc, asid,
                             inst->tcBase());
        if (threadState)
            threadState->observe(inst, header.records, measuring, cpl == 3,
                                 completesMacro, hardware_entry);
        if (instructionMap)
            instructionMap->observe(asid, inst);
        ++header.records;
    }

    void
    freezeOracles()
    {
        if (oraclesFrozen)
            return;
        oraclesFrozen = true;
        if (cplOracle)
            cplOracle->finish(commonEndTick);
        if (threadState && !referenceOnly)
            threadState->finish(header.records, rolesHeader.stream_hash,
                                commonEndTick);
    }

    void
    writeBoundary() const
    {
        const auto filename = teamMarker || externalMeasurement ?
            "functional-boundary-core" + std::to_string(core) + ".json" :
            "core" + std::to_string(core) + ".boundary.json";
        std::ofstream boundary(directory + "/" + filename);
        boundary << "{\"core\":" << core << ",\"records\":" << header.records
                 << ",\"macros\":" << macros
                 << ",\"user_records\":" << userRecords
                 << ",\"user_macros\":" << userMacros;
        if (teamMarker) {
            const auto &start = *teamStart;
            const auto &end = *teamEnd;
            boundary << ",\"core_id\":" << core
                     << ",\"source_cpu_id\":" << cpu->cpuId()
                     << ",\"trace_scope\":\"user-plus-kernel\""
                     << ",\"measurement_policy\":\"team-marker-v1\""
                     << ",\"measurement_started\":true"
                     << ",\"measurement_closed\":true"
                     << ",\"stop_reason\":\"team-marker-complete\""
                     << ",\"participant_count\":" << participants
                     << ",\"capture_start_tick\":" << teamCaptureStartTick
                     << ",\"clock_period\":" << cpu->clockPeriod()
                     << ",\"address_space_root\":" << start.event.addressSpace
                     << ",\"measurement_start_tick\":" << start.event.tick
                     << ",\"measurement_end_tick\":" << end.event.tick
                     << ",\"measurement_complete_tick\":"
                     << end.event.tick
                     << ",\"measurement_start_pc\":" << start.event.pc
                     << ",\"measurement_end_pc\":" << end.event.pc
                     << ",\"measurement_complete_pc\":" << end.event.pc
                     << ",\"start_anchor_ordinal\":" << start.ordinal
                     << ",\"end_anchor_ordinal\":" << end.ordinal
                     << ",\"completion_anchor_ordinal\":" << end.ordinal
                     << ",\"measurement_start_ordinal\":" << start.ordinal + 1
                     << ",\"measurement_end_ordinal_exclusive\":"
                     << end.ordinal + 1
                     << ",\"execution_end_ordinal_exclusive\":"
                     << teamExecutionEnd
                     << ",\"total_records\":" << header.records
                     << ",\"warmup_records\":" << warmupRecords
                     << ",\"warmup_instructions\":" << warmupMacros
                     << ",\"warmup_user_records\":" << warmupUserRecords
                     << ",\"warmup_user_instructions\":" << warmupUserMacros
                     << ",\"measurement_records\":"
                     << end.ordinal - start.ordinal
                     << ",\"measurement_instructions\":"
                     << teamEndMacros - warmupMacros
                     << ",\"measurement_user_records\":"
                     << teamEndUserRecords - warmupUserRecords
                     << ",\"measurement_user_instructions\":"
                     << teamEndUserMacros - warmupUserMacros
                     << ",\"static_uop_policy_sha256\":\"";
            constexpr char hex[] = "0123456789abcdef";
            for (const auto byte : fst::kStaticUopPolicySha256)
                boundary << hex[byte >> 4] << hex[byte & 15];
            boundary << '"';
        } else if (externalMeasurement) {
            boundary << ",\"core_id\":" << core
                     << ",\"trace_scope\":\"user-plus-kernel\""
                     << ",\"measurement_policy\":"
                     << "\"first-core-target-common-end-v1\""
                     << ",\"measurement_started\":true"
                     << ",\"measurement_closed\":true"
                     << ",\"stop_reason\":\"first-core-user-target\""
                     << ",\"target_records\":" << commonUserTarget
                     << ",\"participant_count\":" << participants
                     << ",\"target_reached\":"
                     << (core == triggerCore ? "true" : "false")
                     << ",\"measurement_start_tick\":" << measurementStartTick
                     << ",\"total_records\":" << header.records
                     << ",\"warmup_records\":" << warmupRecords
                     << ",\"warmup_instructions\":" << warmupMacros
                     << ",\"warmup_user_records\":" << warmupUserRecords
                     << ",\"warmup_user_instructions\":" << warmupUserMacros
                     << ",\"measurement_records\":"
                     << header.records - warmupRecords
                     << ",\"measurement_instructions\":" << macros - warmupMacros
                     << ",\"measurement_user_records\":"
                     << userRecords - warmupUserRecords
                     << ",\"measurement_user_instructions\":"
                     << userMacros - warmupUserMacros;
        } else {
            boundary << ",\"work\":" << work
                     << ",\"workid\":" << workIds[core];
        }
        if (commonUserTarget) {
            boundary << ",\"common_end_tick\":" << commonEndTick
                     << ",\"trigger_core\":" << triggerCore
                     << ",\"target_user_records\":" << commonUserTarget;
            const auto misses = retiredMisses();
            boundary << ",\"retired_load_miss\":{\"policy\":\""
                     << retired_load::Policy << "\",\"l1\":"
                     << misses[0] - retiredMissesAtStart[0] << ",\"l2\":"
                     << misses[1] - retiredMissesAtStart[1] << ",\"l3\":"
                     << misses[2] - retiredMissesAtStart[2] << '}';
        }
        boundary << "}\n";
        boundary.close();
        fatal_if(!boundary, "Cannot write FST boundary for core %u", core);
    }

    void
    finish()
    {
        freezeOracles();
        if (!teamMarker)
            writeBoundary();
        if (referenceOnly)
            return;

        if (retirementBoundaries.opened()) {
            const auto name = path().substr(directory.size() + 1);
            const bool complete = measuring && commonEndTick && cplOracle;
            retirementBoundaries.finish(name, header.records, warmupRecords,
                                        complete);
            fst_oracle::write({core, directory, name, header.records,
                warmupRecords, measurementStartTick, commonEndTick,
                macros - warmupMacros, retirementOwnerUnknown, complete},
                *threadState, retirementLedger);
        }

        if (!syscalls.empty()) {
            header.features |= 1 << 3;
            header.metadataOffset = sizeof(Header) +
                sizeof(Record) * header.records;
            header.syscallCount = syscalls.size();
            header.syscallWidth = sizeof(Syscall);
            for (const auto &row : syscalls)
                write(hot.get(), row);
        }
        depsHeader.record_count = rolesHeader.record_count = header.records;
        closeMember(hot, header);
        closeMember(deps, depsHeader);
        closeMember(roles, rolesHeader);
        if (frontend) {
            flushFrontend(false);
            frontend->finish(header.records);
            staticUops->finish(header.records);
            if (coreFacts)
                coreFacts->finish(header.records);
            retirementHeader.record_count = header.records;
            retirementHeader.stream_hash = rolesHeader.stream_hash;
            closeMember(semantics, retirementHeader);
        }
        if (addresses)
            addresses->finish(header.records, rolesHeader.stream_hash);
        if (instructionMap)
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

        branches.finish(header.records);
        fst::capture::finish(directory, core);
        if (teamMarker)
            writeBoundary();
    }

    void
    startTeamCapture()
    {
        // A restored HANDOFF arms the listener before gem5 startup opens
        // the output streams. Both happen before the first O3 event.
        fatal_if(!teamMarker || collecting || ended,
                 "FST Team Marker capture cannot start on core %u",
                 core);
        CalibrationMarker::setTeamEndpointListener(cpu,
            [this](const EndpointEvent &event) {
                fatal_if(pendingTeamEndpoint,
                         "Unapplied FST Team Marker endpoint on CPU %u", core);
                pendingTeamEndpoint = event;
            });
        teamCaptureStartTick = curTick();
        collecting = true;
    }

    void
    bindTeamEndpoint(const DynInstPtr &inst)
    {
        if (!pendingTeamEndpoint)
            return;
        const auto event = *pendingTeamEndpoint;
        pendingTeamEndpoint.reset();
        fatal_if(event.sequence != inst->seqNum || !lastTeamRecord ||
                 *lastTeamRecord != inst->seqNum,
                 "FST Team Marker endpoint has no retired row on core %u",
                 core);
        const TeamAnchor anchor{event, header.records - 1};
        switch (event.endpoint) {
          case Endpoint::Start:
            fatal_if(teamStart,
                     "Duplicate FST Team Marker START on core %u", core);
            teamStart = anchor;
            warmupRecords = header.records;
            warmupMacros = macros;
            warmupUserRecords = userRecords;
            warmupUserMacros = userMacros;
            break;
          case Endpoint::End:
            fatal_if(!teamStart || teamEnd ||
                     teamStart->event.addressSpace != event.addressSpace,
                     "Invalid FST Team Marker END on core %u", core);
            teamEnd = anchor;
            teamEndMacros = macros;
            teamEndUserRecords = userRecords;
            teamEndUserMacros = userMacros;
            break;
        }
    }

    void
    finishTeamCapture()
    {
        fatal_if(!teamMarker || !hot || !collecting || ended || pendingTeamEndpoint ||
                 !teamStart || !teamEnd,
                 "FST Team Marker did not complete on core %u", core);
        CalibrationMarker::setTeamEndpointListener(cpu, {});
        collecting = false;
        ended = true;
        finish();
    }

    void
    finishTeam()
    {
        for (auto *stream : groups.at(directory))
            stream->finish();
        if (inParallelMode)
            exitSimulationLoopClassic("FST team END");
        else
            exitSimulationLoopClassicNow("FST team END");
    }

    void
    pollNativeDrain()
    {
        const auto &group = groups.at(directory);
        bool pending = false;
        for (auto *stream : group) {
            auto &remaining = stream->pendingNativeRetirements;
            for (auto it = remaining.begin(); it != remaining.end();) {
                const auto [context, sequence] = *it;
                const auto native = TaoTraceNativeAccessRegistry::snapshot(
                    context, sequence);
                if (!native.resolved()) {
                    ++it;
                    continue;
                }
                stream->retirementLedger.resolveNative(context, sequence,
                    fst_oracle::nativeFacts(native, true));
                TaoTraceNativeAccessRegistry::erase(context, sequence);
                it = remaining.erase(it);
            }
            pending |= !remaining.empty();
        }
        if (!pending) {
            finishTeam();
            return;
        }
        constexpr unsigned MaxPolls = 1 << 15;
        if (++nativeDrainPolls == MaxPolls) {
            warn("FST native retirement drain timed out; oracle stays incomplete");
            for (auto *stream : group) {
                for (auto [context, sequence] : stream->pendingNativeRetirements)
                    TaoTraceNativeAccessRegistry::erase(context, sequence);
            }
            finishTeam();
            return;
        }
        auto *event = new EventFunctionWrapper(
            [this] { pollNativeDrain(); }, "FST native retirement drain", true);
        cpu->schedule(event, curTick() + 64 * cpu->clockPeriod());
    }

    void
    beginMeasurement()
    {
        fatal_if(inParallelMode,
                 "FST common end requires one event queue");
        for (auto *stream : groups.at(directory)) {
            fatal_if(!stream || stream->measuring || stream->ended,
                     "FST measurement needs an open participant group");
            fatal_if(stream->cpu->memoryObservationActive,
                     "FST common window already has a memory observer");
        }
        for (auto *stream : groups.at(directory)) {
            stream->warmupRecords = stream->header.records;
            stream->warmupMacros = stream->macros;
            stream->warmupUserRecords = stream->userRecords;
            stream->warmupUserMacros = stream->userMacros;
            stream->measurementStartTick = curTick();
            stream->retiredMissesAtStart = stream->retiredMisses();
            stream->cpu->beginMemoryObservation();
            if (stream->retirementBoundaries.opened())
                perf_cache_native::observer().open(stream->core, curTick());
            if (stream->cplOracle) {
                const auto cycle = stream->cpu->observeCycleCounter();
                stream->cplOracle->begin(curTick(), stream->cpu->clockPeriod(),
                    stream->cpu->inUserMode(0), cycle.was_sleeping);
            }
            if (stream->threadState)
                stream->threadState->begin(stream->warmupRecords);
            stream->collecting = true;
            stream->measuring = true;
        }
    }

    void
    retire(const DynInstPtr &inst)
    {
        if (inst->notAnInst())
            return;
        if (teamMarker) {
            if (collecting && CalibrationMarker::withinExecution(cpu, inst->seqNum)) {
                emit(inst);
                lastTeamRecord = inst->seqNum;
                if (!inst->isMicroop() || inst->isLastMicroop())
                    teamExecutionEnd = header.records;
            }
            return;
        }
        const Addr pc = inst->pcState().instAddr();
        const auto begin = std::find(begins.begin(), begins.end(), pc);
        const auto end = std::find(ends.begin(), ends.end(), pc);
        const bool marker = privilege(inst) == 3 &&
            (!inst->isMicroop() || inst->isLastMicroop()) &&
            (begin != begins.end() || end != ends.end());
        if (marker) {
            const bool opening = begin != begins.end();
            const size_t worker = opening ? begin - begins.begin() :
                                           end - ends.begin();
            auto *tc = inst->tcBase();
            const auto asid = root(inst);
            const auto workId = tc->getReg(X86ISA::int_reg::Rdi);
            const auto workerId = tc->getReg(X86ISA::int_reg::Rsi);
            const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(
                inst->staticInst.get());
            const bool nop = x86 && x86->machInst.iform == XED_IFORM_NOP_90 &&
                             inst->pcState().as<X86ISA::PCState>().size() == 1;
            fatal_if(!nop || worker != core || !asid ||
                     workId != workIds[core] || workerId != core ||
                     (opening ? started : !started || ended ||
                                                       workerRoot != asid),
                     "Invalid FST Marker at PC %#x on core %u: expected "
                     "worker %u and work ID %llu, got worker %llu and work "
                     "ID %llu, CR3 %#x, NOP %d", pc, core, unsigned(worker),
                     workIds[core], workerId, workId, asid, nop);
            if (opening) {
                started = true;
                workerRoot = asid;
                if (!commonUserTarget) {
                    collecting = true;
                } else {
                    const auto &group = groups.at(directory);
                    if (std::all_of(group.begin(), group.end(),
                                    [](auto *s) { return s && s->started; }))
                        beginMeasurement();
                }
                return;
            }
            fatal_if(commonUserTarget,
                     "Worker %u exited before the common FST target", core);
            fatal_if(header.records == 0, "Empty FST window on core %u", core);
            emit(inst);
            work = tc->getReg(X86ISA::int_reg::Rdx);
            ended = true;
            const auto &group = groups.at(directory);
            if (std::all_of(group.begin(), group.end(),
                            [](auto *s) { return s && s->ended; }))
                finishTeam();
        } else if (collecting && !ended) {
            fatal_if(commonUserTarget && !externalMeasurement &&
                     privilege(inst) == 3 &&
                     root(inst) != workerRoot,
                     "Foreign user address space in FST common window on core %u",
                     core);
            emit(inst);
            const bool macro_end = !inst->isMicroop() || inst->isLastMicroop();
            if (measuring && userRecords - warmupUserRecords >= commonUserTarget
                && (!externalMeasurement || macro_end)) {
                for (auto *stream : groups.at(directory)) {
                    stream->ended = true;
                    stream->commonEndTick = curTick();
                    stream->triggerCore = core;
                    stream->freezeOracles();
                    if (stream->retirementBoundaries.opened())
                        perf_cache_native::observer().close(
                            stream->core, curTick());
                    stream->cpu->endMemoryObservation();
                }
                pollNativeDrain();
            }
        }
    }
};

FstCapture::FstCapture(const FstCaptureParams &p)
    : ProbeListenerObject(p), stream(std::make_unique<Stream>(p))
{
}

FstCapture::~FstCapture() = default;

void
FstCapture::startup()
{
    ProbeListenerObject::startup();
    stream->open();
}

void
FstCapture::startFunctionalMeasurement()
{
    fatal_if(!stream->externalMeasurement,
             "FST Marker capture opens measurement at its BEGIN");
    stream->beginMeasurement();
}

void
FstCapture::startTeamCapture()
{
    stream->startTeamCapture();
}

void
FstCapture::finishTeamCapture()
{
    stream->finishTeamCapture();
}

void
FstCapture::regProbeListeners()
{
    using Listener = ProbeListenerArg<FstCapture, DynInstPtr>;
    connectListener<Listener>(this, "PreCommit", &FstCapture::preCommit);
    connectListener<Listener>(this, "Commit", &FstCapture::commit);
    if (stream->teamMarker || stream->cplOracle)
        connectListener<Listener>(this, "CommitMiscRegsApplied",
                                  &FstCapture::postCommit);
    if (stream->functionalRetirement) {
        using KernelListener = ProbeListenerArg<FstCapture, KernelEntryEvent>;
        connectListener<KernelListener>(
            this, "KernelEntry", &FstCapture::kernelEntry);
    }
    if (stream->nativeTaskClock || stream->cplOracle) {
        using SleepingListener = ProbeListenerArg<FstCapture, bool>;
        connectListener<SleepingListener>(this, "Sleeping",
                                          &FstCapture::taskClockSleeping);
    }
    if (stream->nativeTaskClock) {
        using CycleListener = ProbeListenerArg<FstCapture, uint64_t>;
        connectListener<CycleListener>(this, "ActiveCycles",
                                       &FstCapture::taskClockActive);
        connectListener<CycleListener>(this, "Cycles",
                                       &FstCapture::taskClockCycles);
    }
}

void
FstCapture::preCommit(const DynInstPtr &inst)
{
    stream->sample(inst);
}

void
FstCapture::commit(const DynInstPtr &inst)
{
    stream->retire(inst);
}

void
FstCapture::postCommit(const DynInstPtr &inst)
{
    // Both Commit listeners have run, regardless of their registration order.
    if (stream->teamMarker)
        stream->bindTeamEndpoint(inst);
    if (stream->cplOracle)
        stream->cplOracle->privilege(curTick(), privilege(inst) == 3);
}

void
FstCapture::kernelEntry(const KernelEntryEvent &event)
{
    stream->noteKernelEntry(event);
}

void
FstCapture::taskClockActive(const uint64_t &delta)
{
    stream->threadState->onTaskClockActive(delta);
}

void
FstCapture::taskClockSleeping(const bool &sleeping)
{
    if (stream->nativeTaskClock)
        stream->threadState->onTaskClockSleeping(sleeping);
    if (stream->cplOracle && !stream->ended)
        stream->cplOracle->sleeping(curTick(), sleeping);
}

void
FstCapture::taskClockCycles(const uint64_t &delta)
{
    stream->threadState->onTaskClockCycles(delta);
}

} // namespace gem5::o3
