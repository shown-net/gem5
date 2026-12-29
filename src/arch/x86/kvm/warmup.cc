// SPDX-License-Identifier: BSD-3-Clause
// Continue a drained KVM HANDOFF up to a verified instruction boundary.

#include "arch/x86/kvm/warmup.hh"

#include <linux/kvm.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "arch/x86/kvm/warmup_exec.hh"
#include "arch/x86/kvm/x86_cpu.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/kvm/warmup_memory.hh"
#include "base/cprintf.hh"
#include "base/loader/image_file_data.hh"
#include "base/logging.hh"
#include "cpu/thread_context.hh"
#include "mem/physical.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"

namespace gem5
{

using namespace X86ISA::warmup;

namespace
{
using Clock = std::chrono::steady_clock;

uint64_t
execute(ThreadContext &tc, Addr stop, FrozenMemory &view,
        const Emit &emit, bool preview)
{
    return executeUntil(tc, stop,
        [&](Addr va) { return view.resolve(va); },
        [&](Addr va, Addr pc, unsigned n, bool code) {
            return view.input(va, pc, n, code);
        }, emit, preview);
}

template<class T>
void
writeRecords(std::ofstream &out, const std::vector<T> &rows)
{
    if (!rows.empty())
        out.write(reinterpret_cast<const char *>(rows.data()),
                  rows.size() * sizeof(T));
}
} // anonymous namespace

struct KvmWarmup::History
{
    const Addr begin;
    const loader::ImageFileData image;
    const std::vector<uint64_t> layout;
    FrozenMemory handoff;
    std::vector<uint64_t> words;
    uint64_t steps = 0;
    double seconds = 0;

    History(ThreadContext &tc, Addr stop, const std::string &path,
            const std::vector<uint64_t> &offsets)
        : begin(tc.pcState().instAddr()), image(path, false), layout(offsets),
          handoff(tc, layout, image)
    {
        const auto before = Clock::now();
        size_t instruction = 0;
        steps = execute(tc, stop, handoff,
            [&](Kind k, Addr va, unsigned bytes, uint64_t) {
                if (k == Kind::Fetch)
                    instruction = words.size();
                const auto word = encode(va, k, bytes);
                if (k > Kind::Flush)
                    words[instruction] = word;
                else
                    words.push_back(word);
            }, false);
        seconds = std::chrono::duration<double>(Clock::now() - before).count();
    }
};

KvmWarmup::KvmWarmup(ThreadContext &tc, Addr target,
                     const std::string &executable,
                     const std::vector<uint64_t> &layout)
    : start(target), cr3(tc.readMiscRegNoEffect(X86ISA::misc_reg::Cr3))
{
    X86ISA::SegAttr cs = tc.readMiscRegNoEffect(X86ISA::misc_reg::CsAttr);
    fatal_if(!cs.longMode || cs.dpl != 3 || !start ||
             tc.pcState().instAddr() == start,
             "START takeover requires a preceding x86 user HANDOFF");
    if (!executable.empty())
        history = std::make_unique<History>(tc, start, executable, layout);
}

KvmWarmup::~KvmWarmup() = default;

std::string
KvmWarmup::save(ThreadContext &tc, Addr end, const std::string &path,
                const std::string &identity)
{
    fatal_if(!history || identity.size() != 32 || !end || end == start ||
             tc.pcState().instAddr() != start ||
             tc.readMiscRegNoEffect(X86ISA::misc_reg::Cr3) != cr3,
             "Inconsistent START for warmup");
    auto &h = *history;
    FrozenMemory view(tc, h.layout, h.image);
    h.handoff.checkMappings(view);
    const auto before = Clock::now();
    std::vector<Target> targets;
    std::unordered_set<uint64_t> unique;
    std::unordered_set<Addr> seenLines, seenReads;
    std::unordered_map<Addr, size_t> data, translations;
    auto observe = [&](Kind k, Addr va, unsigned bytes, uint64_t first) {
        if (k > Kind::Flush) {
            targets.push_back({key(va, Kind::BranchPC), first});
            return;
        }
        fatal_if(!bytes || va > AddressMask - (bytes - 1),
                 "Invalid ROI range at %#x", va);
        for (Addr line = va & ~LineMask64; line < va + bytes; line += 64) {
            auto id = key(line, k);
            if (!unique.insert(id).second)
                continue;
            const auto &mapping = view.mapping(line);
            const Addr page = line & ~PageMask4K;
            if (mapping.bits == 12) {
                const Addr pa = mapping.pa | (line & PageMask4K);
                if (seenLines.insert(pa).second &&
                    (k == Kind::Read || k == Kind::Write)) {
                    id |= DataProbe;
                    data.emplace(pa, targets.size());
                }
                if ((k == Kind::Read || k == Kind::Flush) &&
                    seenReads.insert(page).second && k == Kind::Read) {
                    id |= ReadProbe;
                    translations.emplace(page, targets.size());
                }
            }
            targets.push_back({id, first});
        }
    };
    const auto roiSteps = execute(tc, end, view, observe, true);
    const double elapsed =
        std::chrono::duration<double>(Clock::now() - before).count();

    // Only the producer resolves physical aliases for probe eligibility.
    // No translation or response from after START is consulted.
    for (const auto word : h.words) {
        const Kind k = kind(word);
        const Addr va = address(word);
        for (Addr line = va & ~LineMask64; line < va + width(word);
             line += 64) {
            const auto &mapping = view.mapping(line);
            fatal_if(!mapping.data, "Missing prefix mapping %#x at START", line);
            const Addr pa = mapping.pa | (line & PageMask4K);
            if (auto it = data.find(pa); it != data.end()) {
                targets[it->second].key &= ~DataProbe;
                data.erase(it);
            }
            if (k == Kind::Read || k == Kind::Flush) {
                auto it = translations.find(line & ~PageMask4K);
                if (it != translations.end()) {
                    targets[it->second].key &= ~ReadProbe;
                    translations.erase(it);
                }
            }
        }
    }
    std::vector<PageSignature> signatures;
    std::unordered_set<Addr> signedPages;
    for (const auto &target : targets) {
        if (!(target.key & ProbeMask))
            continue;
        const Addr page = address(target.key) & ~PageMask4K;
        if (!signedPages.insert(page).second)
            continue;
        uint64_t sig = 14695981039346656037ULL;
        const auto *bytes = view.mapping(page).data;
        for (unsigned i = 0; i < 4096; ++i)
            sig = (sig ^ bytes[i]) * 1099511628211ULL;
        signatures.push_back({page, sig});
    }
    Header header{{}, cr3, h.begin, start, end, h.words.size(),
                  targets.size(), signatures.size()};
    std::memcpy(header.identity, identity.data(), identity.size());
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(&header), sizeof(header));
    writeRecords(out, h.words);
    writeRecords(out, targets);
    writeRecords(out, signatures);
    out.close();
    fatal_if(!out || targets.empty(), "Cannot save warmup trace %s", path);
    std::ostringstream info;
    info << "{\"user_steps\":" << h.steps << ",\"words\":" << h.words.size()
         << ",\"functional_seconds\":" << h.seconds
         << ",\"file_inputs\":" << h.handoff.fileInputs
         << ",\"anonymous_inputs\":" << h.handoff.anonInputs
         << ",\"preview_steps\":" << roiSteps
         << ",\"preview_seconds\":" << elapsed
         << ",\"preview_file_inputs\":" << view.fileInputs
         << ",\"preview_anonymous_inputs\":" << view.anonInputs
         << ",\"targets\":" << targets.size()
         << ",\"probe_lines\":" << data.size()
         << ",\"probe_pages\":" << translations.size() << "}";
    return info.str();
}

void
X86KvmCPU::beginWarmup(Addr start, const std::string &executable,
                       const std::vector<uint64_t> &layout)
{
    fatal_if(warmup || tc->status() != ThreadContext::Halted ||
             tc->getSystemPtr()->getHandoffContext() != tc->contextId() ||
             drainState() != DrainState::Drained,
             "START takeover requires the drained HANDOFF owner");
    syncThreadContext();
    warmup = std::make_unique<KvmWarmup>(*tc, start, executable, layout);
    armWarmupDebug();
    getKvmRunState()->kvm_valid_regs = KVM_SYNC_X86_REGS | KVM_SYNC_X86_SREGS;
    tc->activate();
}

void
X86KvmCPU::armWarmupDebug()
{
    kvm_guest_debug debug{};
    debug.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_HW_BP;
    debug.arch.debugreg[0] = warmup->start;
    debug.arch.debugreg[7] = 0x401; // Local execution breakpoint, DR0
    fatal_if(ioctl(KVM_SET_GUEST_DEBUG, &debug) < 0,
             "Cannot arm KVM warmup: %s", strerror(errno));
}

Tick
X86KvmCPU::handleKvmExit()
{
    const auto &run = *getKvmRunState();
    if (!warmup || run.exit_reason != KVM_EXIT_DEBUG)
        return BaseKvmCPU::handleKvmExit();

    kvm_guest_debug debug{};
    fatal_if(ioctl(KVM_SET_GUEST_DEBUG, &debug) < 0,
             "Cannot disarm KVM warmup: %s", strerror(errno));
    getKvmRunState()->kvm_valid_regs = 0;
    _status = Running;
    syncThreadContext();
    checkHandoffRegs(run.s.regs.regs, run.s.regs.sregs);
    tc->halt();
    EventQueue::ScopedMigration migrate(deviceEventQueue());
    exitSimulationLoop(4, ExitPayload(), curTick() + simQuantum);
    return 0;
}

std::string
X86KvmCPU::finishWarmup(Addr end, const std::string &path,
                        const std::string &identity)
{
    fatal_if(!warmup || tc->status() != ThreadContext::Halted,
             "KVM warmup worker was not held");
    auto capture = std::move(warmup);
    return capture->save(*tc, end, path, identity);
}

} // namespace gem5
