// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/probe/fst_branch_observation.hh"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "arch/x86/isa.hh"
#include "arch/x86/pagetable.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/thread_context.hh"
#include "sim/byteswap.hh"
#include "sim/system.hh"

namespace gem5::o3
{
namespace
{
struct FunctionalShadowAnchor {
    uint64_t ordinal, branch, actual, asid;
};

struct FunctionalPageWalk {
    uint64_t physical;
    std::array<uint64_t, 4> entries;
};

// Values 0-8 are shared by D and T. The remaining values are only used by T.
enum class FunctionalPageStatus : unsigned {
    Success = 0,
    InvalidAddress,
    PageTableOutsideMemory,
    PageTableReadFailed,
    NotPresent,
    SupervisorOnly,
    CacheAttributes,
    LargePage,
    TargetOutsideMemory,
    ReservedBits,
    Unsupported1GiB,
    UnsupportedPagingMode,
};

struct FunctionalPageDiagnostic {
    FunctionalPageStatus status = FunctionalPageStatus::Success;
    unsigned shift = 0;
    uint64_t entry = 0;
    uint64_t entry_address = 0;
    uint64_t root = 0;
};

struct FunctionalTypedPageWalk {
    FunctionalPageWalk walk;
    unsigned page_shift;
    unsigned phys_bits;
    unsigned flags;
};

std::optional<FunctionalTypedPageWalk>
readTypedFunctionalPage(gem5::ThreadContext* tc, uint64_t address, unsigned size,
                        FunctionalPageDiagnostic& diagnostic)
{
    constexpr uint64_t page_mask = (1ULL << 12) - 1;
    constexpr uint64_t address_field = ((1ULL << 52) - 1) & ~page_mask;
    constexpr uint64_t unsupported_cr4 = (1ULL << 12) | // LA57
                                        (1ULL << 22) | // PKE
                                        (1ULL << 24);  // PKS
    const X86ISA::CR0 cr0 = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr0);
    const X86ISA::CR3 cr3 = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3);
    const X86ISA::CR4 cr4 = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr4);
    const X86ISA::Efer efer = tc->readMiscRegNoEffect(X86ISA::misc_reg::Efer);
    uint64_t table = uint64_t(cr3) & address_field;
    diagnostic.root = table;
    auto reject = [&diagnostic](FunctionalPageStatus status, unsigned shift = 0,
                                uint64_t entry = 0, uint64_t entry_address = 0)
        -> std::optional<FunctionalTypedPageWalk> {
        diagnostic.status = status;
        diagnostic.shift = shift;
        diagnostic.entry = entry;
        diagnostic.entry_address = entry_address;
        return std::nullopt;
    };
    if (!size || address < 4096 || address >= (1ULL << 47))
        return reject(FunctionalPageStatus::InvalidAddress);
    if (!cr0.pe || !cr0.pg || !cr4.pae || !efer.lma ||
        (uint64_t(cr4) & unsupported_cr4))
        return reject(FunctionalPageStatus::UnsupportedPagingMode);

    auto* isa = dynamic_cast<X86ISA::ISA*>(tc->getIsaPtr());
    X86ISA::CpuidResult width;
    X86ISA::CpuidResult features;
    if (!isa || !isa->cpuid->doCpuid(tc, 0x80000008, 0, width) ||
        !isa->cpuid->doCpuid(tc, 0x80000001, 0, features))
        return reject(FunctionalPageStatus::UnsupportedPagingMode);
    const unsigned phys_bits = width.rax & 0xff;
    if (phys_bits < 32 || phys_bits > 52)
        return reject(FunctionalPageStatus::UnsupportedPagingMode);
    const unsigned flags = (features.rdx >> 26) & 1; // PDPE1GB
    const uint64_t physical_mask = (1ULL << phys_bits) - 1;
    if (uint64_t(cr3) & ~physical_mask)
        return reject(FunctionalPageStatus::ReservedBits, 0, uint64_t(cr3));
    const uint64_t pat = tc->readMiscRegNoEffect(X86ISA::misc_reg::Pat);
    if (cr0.cd || (!cr4.pcide && (cr3.pcd || cr3.pwt)) || (pat & 0xff) != 6)
        return reject(FunctionalPageStatus::CacheAttributes);

    auto* system = tc->getSystemPtr();
    // The global RAM backing ranges cover interleaved controllers without
    // admitting devices from System::isMemAddr's external memory ranges.
    const auto ram = system->getPhysMem().getBackingStore();
    const auto is_ram = [&ram](uint64_t physical, unsigned length) {
        const AddrRange target(physical, physical + length);
        return std::any_of(ram.begin(), ram.end(), [&](const auto& region) {
            return region.inAddrMap && region.confTableReported && region.pmem &&
                   target.isSubset(region.range);
        });
    };

    FunctionalTypedPageWalk result{};
    result.phys_bits = phys_bits;
    result.flags = flags;
    unsigned level = 0;
    for (unsigned shift : {39, 30, 21, 12}) {
        const uint64_t pte = table + ((address >> shift) & 511u) * 8;
        if (!is_ram(pte, 8))
            return reject(FunctionalPageStatus::PageTableOutsideMemory, shift, 0, pte);
        uint64_t bytes = 0;
        if (!system->physProxy.tryReadBlob(pte, &bytes, sizeof(bytes)))
            return reject(FunctionalPageStatus::PageTableReadFailed, shift, 0, pte);
        const uint64_t raw = letoh(bytes);
        const X86ISA::PageTableEntry entry = raw;
        if (!entry.p)
            return reject(FunctionalPageStatus::NotPresent, shift, raw, pte);
        if (!entry.u)
            return reject(FunctionalPageStatus::SupervisorOnly, shift, raw, pte);
        if ((raw & address_field & ~physical_mask) || (entry.nx && !efer.nxe) ||
            (shift == 39 && entry.ps))
            return reject(FunctionalPageStatus::ReservedBits, shift, raw, pte);
        if (shift == 30 && entry.ps && !flags)
            return reject(FunctionalPageStatus::Unsupported1GiB, shift, raw, pte);

        const bool leaf = shift == 12 || entry.ps;
        const bool pat_selected = shift == 12 ? bool(entry.ps) : leaf && (raw & (1ULL << 12));
        if (entry.pcd || entry.pwt || pat_selected)
            return reject(FunctionalPageStatus::CacheAttributes, shift, raw, pte);
        result.walk.entries[level++] = raw;
        table = raw & address_field;
        if (!leaf)
            continue;

        const uint64_t leaf_mask = (1ULL << shift) - 1;
        constexpr uint64_t low_13_bits = (1ULL << 13) - 1;
        if (shift > 12 && (raw & leaf_mask & ~low_13_bits))
            return reject(FunctionalPageStatus::ReservedBits, shift, raw, pte);
        const uint64_t offset = address & leaf_mask;
        if (size > leaf_mask + 1 - offset)
            return reject(FunctionalPageStatus::InvalidAddress, shift, raw, pte);
        result.walk.physical = (table & ~leaf_mask) | offset;
        if (!is_ram(result.walk.physical, size))
            return reject(FunctionalPageStatus::TargetOutsideMemory, shift, raw, pte);
        result.page_shift = shift;
        return result;
    }
    return reject(FunctionalPageStatus::UnsupportedPagingMode);
}


class ShadowBridge
{
  private:
    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    File input{nullptr, &std::fclose};
    File output{nullptr, &std::fclose};

    void flush()
    {
        if (std::fflush(output.get()) || std::ferror(output.get()))
            throw std::runtime_error("failed writing functional shadow bridge");
    }

  public:
    explicit ShadowBridge(const char *path)
    {
        sockaddr_un target{};
        target.sun_family = AF_UNIX;
        if (!path || !*path || std::strlen(path) >= sizeof(target.sun_path))
            throw std::runtime_error("invalid functional shadow socket");
        std::strcpy(target.sun_path, path);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            throw std::runtime_error("cannot open functional shadow socket");
        if (::connect(fd, reinterpret_cast<sockaddr *>(&target), sizeof(target))) {
            ::close(fd);
            throw std::runtime_error("cannot connect functional shadow socket");
        }
        output.reset(::fdopen(fd, "w"));
        if (!output) {
            ::close(fd);
            throw std::runtime_error("cannot open functional shadow output");
        }
        const int input_fd = ::dup(fd);
        if (input_fd < 0)
            throw std::runtime_error("cannot duplicate functional shadow socket");
        input.reset(::fdopen(input_fd, "r"));
        if (!input) {
            ::close(input_fd);
            throw std::runtime_error("cannot open functional shadow input");
        }
    }

    void observe(unsigned core, const FunctionalShadowAnchor &anchor,
                 const std::array<uint64_t, 16> &registers,
                 gem5::ThreadContext *context)
    {
        auto *out = output.get();
        std::fprintf(out, "B %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64,
                     core, anchor.ordinal, anchor.branch, anchor.actual, anchor.asid);
        for (auto value : registers)
            std::fprintf(out, " %" PRIu64, value);
        std::fputc('\n', out);
        flush();

        char buffer[128];
        for (unsigned commands = 0; commands < 512; ++commands) {
            if (!std::fgets(buffer, sizeof(buffer), input.get()))
                throw std::runtime_error("functional shadow bridge closed mid-branch");
            std::istringstream command(buffer);
            char kind;
            uint64_t address;
            std::string extra;
            if (!(command >> kind))
                throw std::runtime_error("empty functional shadow request");
            if (kind == 'E' && !(command >> extra))
                return;
            if (!(command >> address))
                throw std::runtime_error("missing functional shadow address");
            FunctionalPageDiagnostic reason{};
            if (kind == 'T' && !(command >> extra)) {
                constexpr uint64_t page = 4096;
                const auto walk = readTypedFunctionalPage(
                    context, address & ~(page - 1), page, reason);
                std::fprintf(out, "T %u %u %u", walk ? walk->page_shift : 0,
                             walk ? walk->phys_bits : 0, walk ? walk->flags : 0);
                for (unsigned i = 0; i < 4; ++i)
                    std::fprintf(out, " %" PRIu64, walk ? walk->walk.entries[i] : 0);
                std::fprintf(out, " %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                             unsigned(reason.status), reason.shift, reason.entry,
                             reason.entry_address, reason.root);
            } else if (kind == 'W') {
                unsigned size;
                if (!(command >> size) || command >> extra || !size || size > 8)
                    throw std::runtime_error("invalid functional shadow value size");
                const auto walk = readTypedFunctionalPage(context, address, size, reason);
                unsigned char bytes[8]{};
                const bool valid = walk && context->getSystemPtr()->physProxy.tryReadBlob(
                    walk->walk.physical, bytes, size);
                uint64_t value = 0;
                if (valid) {
                    for (unsigned i = 0; i < size; ++i)
                        value |= uint64_t(bytes[i]) << (i * 8);
                }
                std::fprintf(out, "W %u %" PRIu64 "\n", unsigned(valid), value);
            } else {
                throw std::runtime_error("unsupported v26 functional shadow request");
            }
            flush();
        }
        throw std::runtime_error("functional shadow query limit reached");
    }

    void finish(unsigned core)
    {
        std::fprintf(output.get(), "F %u\n", core);
        flush();
    }
};

ShadowBridge &
shadowBridge()
{
    // All M9 participants share the single detailed-core event queue.
    static ShadowBridge bridge(std::getenv("FASTSIM_FUNCTIONAL_SHADOW_SOCKET"));
    return bridge;
}
} // namespace

struct FstBranchObservation::State
{
    unsigned core;
    std::ofstream snapshots;
    std::vector<FunctionalShadowAnchor> plan;
    size_t next = 0;
    uint64_t rows = 0;
    bool planned = false;

    State(unsigned index, const char *path) : core(index)
    {
        const auto suffix = ".core" + std::to_string(core) + ".tsv";
        snapshots.open(std::string(path) + suffix);
        snapshots << "fastsim-retired-branch-gpr-v1\n";
        if (!snapshots)
            throw std::runtime_error("cannot open functional branch snapshots");
        const auto *prefix = std::getenv("FASTSIM_FUNCTIONAL_SHADOW_PLAN");
        planned = prefix && *prefix;
        if (!planned)
            return;

        std::ifstream input(std::string(prefix) + suffix);
        if (!input)
            throw std::runtime_error("cannot open functional shadow branch plan");
        std::string line;
        while (std::getline(input, line)) {
            std::istringstream row(line);
            FunctionalShadowAnchor anchor{};
            std::string extra;
            if (!(row >> anchor.ordinal >> anchor.branch >> anchor.actual >> anchor.asid)
                || row >> extra || plan.size() == 100000
                || (!plan.empty() && plan.back().ordinal >= anchor.ordinal))
                throw std::runtime_error("invalid functional shadow branch plan");
            plan.push_back(anchor);
        }
        if (!input.eof() || input.bad())
            throw std::runtime_error("cannot read functional shadow branch plan");
    }
};

FstBranchObservation::FstBranchObservation(unsigned core)
{
    const auto *path = std::getenv("FASTSIM_FUNCTIONAL_BRANCH_SNAPSHOT");
    if (path && *path)
        state = std::make_unique<State>(core, path);
    else if (const auto *plan = std::getenv("FASTSIM_FUNCTIONAL_SHADOW_PLAN"); plan && *plan)
        throw std::runtime_error("functional shadow plan requires branch snapshots");
}

FstBranchObservation::~FstBranchObservation() = default;

void
FstBranchObservation::observe(uint64_t ordinal, uint64_t pc, uint64_t next_pc,
                              uint64_t asid, gem5::ThreadContext *context)
{
    if (!state)
        return;
    auto &s = *state;
    if (s.rows == 4000000 || !asid || !context)
        throw std::runtime_error("invalid functional branch snapshot population");
    s.snapshots << ordinal << ' ' << pc << ' ' << next_pc << ' ' << asid;
    using namespace X86ISA::int_reg;
    std::array<uint64_t, 16> registers{};
    size_t index = 0;
    for (const auto &reg : {Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi,
                            R8, R9, R10, R11, R12, R13, R14, R15}) {
        const auto value = context->getReg(reg);
        registers[index++] = value;
        s.snapshots << ' ' << value;
    }
    s.snapshots << '\n';
    if (!s.snapshots)
        throw std::runtime_error("functional branch snapshot write failed");
    ++s.rows;
    if (s.next < s.plan.size() && s.plan[s.next].ordinal <= ordinal) {
        const auto &anchor = s.plan[s.next++];
        if (anchor.ordinal != ordinal || anchor.branch != pc ||
            anchor.actual != next_pc || anchor.asid != asid)
            throw std::runtime_error("functional shadow branch source mismatch");
        shadowBridge().observe(s.core, anchor, registers, context);
    }
}

void
FstBranchObservation::finish(uint64_t records)
{
    if (!state)
        return;
    auto &s = *state;
    if (s.next != s.plan.size())
        throw std::runtime_error("functional shadow plan missed a branch");
    s.snapshots << "end " << s.rows << ' ' << records << '\n';
    s.snapshots.close();
    if (!s.snapshots)
        throw std::runtime_error("functional branch snapshot did not close");
    if (s.planned)
        shadowBridge().finish(s.core);
}

} // namespace gem5::o3
