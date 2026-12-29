// SPDX-License-Identifier: BSD-3-Clause
// Rebuild long-lived state on the switched-in CPU, before it can fetch.

#include "cpu/o3/probe/calibration_marker.hh"

#include <algorithm>
#include <chrono>
#include <array>
#include <tuple>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arch/x86/decoder.hh"
#include "arch/x86/insts/macroop.hh"
#include "arch/x86/mmu.hh"
#include "arch/x86/pcstate.hh"
#include "arch/x86/pagetable.hh"
#include "sim/byteswap.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/warmup_file.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/pred/bpred_unit.hh"
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/system/SprWarmup.hh"
#include "params/BaseO3CPU.hh"
#include "params/CalibrationMarker.hh"
#include "sim/system.hh"

namespace gem5::o3
{

using namespace X86ISA::warmup;
using ruby::WarmupLevel;

namespace
{

struct Instruction
{
    Addr pc;
    unsigned bytes;
    Kind kind;
};

struct Targets
{
    std::unordered_set<Addr> lines, fetches, reads, writes, branches;
    size_t translations() const
    {
        return fetches.size() + reads.size() + writes.size();
    }
};

class Mapping
{
    gem5::ThreadContext *tc;
    std::unordered_map<Addr, X86ISA::TlbEntry> pages;

  public:
    explicit Mapping(gem5::ThreadContext *context) : tc(context) {}

    const X86ISA::TlbEntry *
    lookup(Addr va, BaseMMU::Mode mode)
    {
        if (va >> 47)
            return nullptr;
        const Addr page = va >> 12;
        auto it = pages.find(page);
        if (it == pages.end()) {
            X86ISA::TlbEntry leaf;
            Addr pa = va;
            unsigned bits;
            auto *tlb = static_cast<X86ISA::TLB *>(tc->getMMUPtr()->dtb);
            auto fault = tlb->getWalker()->startFunctional(
                tc, pa, bits, mode, &leaf);
            if (fault != NoFault || !leaf.user || leaf.uncacheable ||
                (bits != 12 && bits != 21 && bits != 30))
                return nullptr;
            it = pages.emplace(page, leaf).first;
        }
        auto &leaf = it->second;
        if ((mode == BaseMMU::Execute && leaf.noExec) ||
            (mode == BaseMMU::Write && !leaf.writable))
            return nullptr;
        return &leaf;
    }

    static Addr
    address(const X86ISA::TlbEntry &leaf, Addr va)
    {
        return leaf.paddr | (va & mask(leaf.logBytes));
    }

    StaticInstPtr
    instruction(const Instruction &event)
    {
        uint8_t bytes[15];
        if (!event.bytes || event.bytes > sizeof(bytes))
            return nullptr;
        unsigned n = 0;
        while (n < event.bytes) {
            const Addr va = event.pc + n;
            const auto *leaf = lookup(va, BaseMMU::Execute);
            if (!leaf)
                return nullptr;
            const Addr pa = address(*leaf, va);
            unsigned length = std::min<unsigned>(
                event.bytes - n, 4096 - (pa & 4095));
            if (!tc->getSystemPtr()->isMemAddr(pa))
                return nullptr;
            tc->getSystemPtr()->physProxy.readBlob(pa, bytes + n, length);
            n += length;
        }
        auto *decoder = static_cast<X86ISA::Decoder *>(tc->getDecoderPtr());
        X86ISA::PCState pc(event.pc);
        decoder->reset();
        decoder->supplyBytes(pc, bytes, n, true);
        auto inst = decoder->decode(pc);
        decoder->reset();
        return inst && pc.size() == n ? inst : nullptr;
    }

    StaticInstPtr
    branch(const Instruction &event)
    {
        auto inst = instruction(event);
        if (!inst)
            return nullptr;
        if (inst->isMacroop())
            inst = inst->fetchMicroop(inst->functionalMicroops() - 1);
        return inst && inst->isControl() ? inst : nullptr;
    }

    // Skip the whole repeated move
    // conservatively, including any scalar tail. Decode each PC once.
    bool ordinaryRead(const Instruction &fetch)
    {
        auto inst = instruction(fetch);
        if (!inst || !inst->isMacroop())
            return bool(inst);
        const auto form = static_cast<const X86ISA::MacroopBase *>(
            inst.get())->getExtMachInst().iform;
        return form != XED_IFORM_REP_MOVSB && form != XED_IFORM_REP_MOVSQ;
    }
};

} // anonymous namespace

std::string
CalibrationMarker::seedHandoffLlc(uint64_t capacity)
{
    const auto &cfg = static_cast<const CalibrationMarkerParams &>(params());
    auto *tc = heldOwner();
    auto &system = *tc->getSystemPtr();
    constexpr Addr page = X86ISA::PageBytes;
    constexpr Addr line = 64;
    fatal_if(!cfg.warmup_ruby ||
             system.cacheLineSize() != line || capacity < page ||
             (tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr4) & (1ULL << 12)),
             "Handoff LLC estimation needs four-level paging and empty MESIF");

    // The checkpoint's user page tables are the only evidence used here.
    // A/D give no line granularity, age or private ownership. Restrict
    // candidates to ordinary 4 KiB user leaves with both bits set.
    std::vector<Addr> pages;
    std::unordered_set<Addr> seen;
    auto walk = [&](auto &&self, Addr table, int level) -> void {
        const Addr stop = level == 4 ? page / 2 : page;
        for (Addr offset = 0; offset < stop; offset += line) {
            std::array<uint64_t, line / sizeof(uint64_t)> entries;
            auto req = std::make_shared<Request>(
                table + offset, line, 0, Request::funcRequestorId);
            Packet read(req, MemCmd::ReadReq);
            read.dataStatic(reinterpret_cast<uint8_t *>(entries.data()));
            system.getPhysMem().functionalAccess(&read);
            for (const auto raw : entries) {
                const X86ISA::PageTableEntry e = letoh(raw);
                if (!e.p || !e.u || !e.a || e.ps || e.pcd || e.pwt)
                    continue;
                const Addr pa = e.base << X86ISA::PageShift;
                if (!system.isMemAddr(pa) || !system.isMemAddr(pa + page - 1))
                    continue;
                if (level > 1)
                    self(self, pa, level - 1);
                else if (e.d && seen.insert(pa).second)
                    pages.push_back(pa);
            }
        }
    };
    const Addr owner = system.getSourceRoiAddressSpaceId();
    std::unordered_set<Addr> roots{owner};
    walk(walk, owner, 4);
    if (cfg.marker_copies) {
        // The parent stops at HANDOFF after the copies reach READY.
        // Only include active user contexts on the worker CPUs. A
        // pre-fork handoff has no such copies. Deduplicate shared frames.
        for (auto *peer : system.threads) {
            if (peer == tc || peer->status() != gem5::ThreadContext::Active ||
                !peer->getCpuPtr()->cpuId())
                continue;
            const X86ISA::HandyM5Reg mode =
                peer->readMiscRegNoEffect(X86ISA::misc_reg::M5Reg);
            const Addr root = peer->readMiscRegNoEffect(
                X86ISA::misc_reg::Cr3) & ~(page - 1);
            if (mode.mode == X86ISA::LongMode && mode.cpl == 3 &&
                root && system.isMemAddr(root) && roots.insert(root).second)
                walk(walk, root, 4);
        }
    }

    // Stratify across the mapping when the footprint exceeds the CAT
    // budget. Ruby applies its physical set and way limits independently.
    const size_t count = std::min<uint64_t>(pages.size(), capacity / page);
    std::vector<ruby::CacheSupplement> lines;
    lines.reserve(count * (page / line));
    for (size_t i = 0; i < count; ++i) {
        const Addr pa = pages[((2 * i + 1) * pages.size()) / (2 * count)];
        for (Addr offset = 0; offset < page; offset += line)
            lines.push_back({pa + offset, WarmupLevel::LLC});
    }
    const auto state = ruby::primeSprCaches(*cfg.warmup_ruby, system,
        tc->getCpuPtr()->cpuId(), {}, nullptr, false, {}, {}, lines);
    std::ostringstream info;
    info << "{\"address_spaces\":" << roots.size()
         << ",\"dirty_pages\":" << pages.size()
         << ",\"selected_pages\":" << count
         << ",\"llc_lines\":" << state.addedLlc
         << ",\"set_conflicts\":" << state.conflicts << "}";
    return info.str();
}

std::string
CalibrationMarker::restoreWarmup(const std::string &path,
                                 const std::string &identity,
                                 const std::string &observations)
{
    const auto &cfg = static_cast<const CalibrationMarkerParams &>(params());
    auto *tc = heldOwner();
    auto *cpu = dynamic_cast<CPU *>(tc->getCpuPtr());
    const TraceFile in(path, identity);
    const auto &header = in.header;
    auto *system = tc->getSystemPtr();
    fatal_if(!cpu || !cfg.warmup_ruby ||
             header.cr3 != tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) ||
             header.start != tc->pcState().instAddr() ||
             header.start != cfg.marker_start_pc ||
             header.end != cfg.marker_end_pc || system->cacheLineSize() != 64,
             "Warmup trace disagrees with the held window");

    Targets roi;
    Mapping mappings(tc);
    bool missingMapping = false;
    std::unordered_set<Addr> roiPtes, codePages;
    for (uint64_t i = 0; i < header.targets; ++i) {
        const auto [id, first] = in.target(i);
        const auto k = kind(id);
        const Addr va = address(id);
        fatal_if(!first || id >> 53 || (k > Kind::Flush && k != Kind::BranchPC)
                 || ((id & DataProbe) && k != Kind::Read && k != Kind::Write)
                 || ((id & ReadProbe) && k != Kind::Read),
                 "Invalid warmup target");
        if (k == Kind::BranchPC) {
            roi.branches.insert(va);
            continue;
        }
        fatal_if(va & LineMask64, "Unaligned ROI target");
        const auto page = va & ~PageMask4K;
        const bool code = k == Kind::Fetch;
        auto &pages = code ? roi.fetches :
            k == Kind::Write ? roi.writes : roi.reads;
        const bool fresh = pages.insert(page).second;
        const auto *leaf = mappings.lookup(va, code ? BaseMMU::Execute :
            k == Kind::Write ? BaseMMU::Write : BaseMMU::Read);
        if (!leaf || !leaf->functionalTranslation.levels) {
            missingMapping = true;
            continue;
        }
        const auto pa = Mapping::address(*leaf, va);
        roi.lines.insert(pa);
        if (!fresh)
            continue;
        if (code)
            codePages.insert(pa >> 12);
        const auto &walk = leaf->functionalTranslation;
        for (unsigned j = 0; j < walk.levels; ++j)
            roiPtes.insert(walk.pte_addresses[j] & ~LineMask64);
    }
    fatal_if(roi.fetches.empty(), "Missing instruction targets");
    const auto targetLines = roi.lines.size();
    const auto targetPages = roi.translations();
    const auto targetBranches = roi.branches.size();
    auto *dtb = static_cast<X86ISA::TLB *>(tc->getMMUPtr()->dtb);
    auto *pred = cpu->params().branchPred;
    const bool adjacent = dtb->warmupAdjacentEnabled();
    auto observed = in.observations(observations);
    std::vector<ruby::CacheSupplement> supplements;
    uint64_t fills = 0, trained = 0, skipped = 0, requests = 0;
    uint64_t inferredDtlb = 0, addedStlb = 0, unmapped = 0, conflicts = 0;
    size_t coveredPages = 0;
    uint64_t walks = 0, pteReads = 0, stlbHits = 0;
    uint64_t translations = 0, samePage = 0;
    Addr lastI = MaxAddr, lastD = MaxAddr;
    std::vector<Addr> ptes;
    Instruction fetch{};
    std::unordered_map<Addr, bool> ordinary;
    std::unordered_set<Addr> prefetched, offered;
    uint64_t probes = 0, probeFills = 0, probeReads = 0;
    uint64_t storeHits = 0, storeRefreshes = 0, storeWalks = 0;

    // The wire format knows no predictor or Ruby types. The consumer
    // decodes guest instructions only for its own predictor API.
    std::unordered_map<Addr, StaticInstPtr> decoded;
    uint64_t trainedTargets = 0;
    pred->setUserMode(0, true);
    auto trainBranch = [&](const Instruction &event, Addr next) {
        auto [it, fresh] = decoded.try_emplace(event.pc);
        if (fresh)
            it->second = mappings.branch(event);
        const auto &inst = it->second;
        if (!inst) {
            ++skipped;
            return;
        }
        X86ISA::PCState pc(event.pc);
        pc.size(event.bytes);
        pc.npc(event.pc + event.bytes);
        const bool taken = event.kind != Kind::ConditionalFallthrough;
        pred->warmupBranch(inst, ++trained, pc, X86ISA::PCState(next),
                           taken, 0);
        trainedTargets += fresh && roi.branches.contains(event.pc);
    };

    auto replay = [&](const ruby::Access &issue) {
        auto replayPtes = [&] {
            pteReads += ptes.size();
            for (Addr pte : ptes) {
                issue(pte & ~LineMask64, ruby::RubyRequestType_LD, true);
                ++requests;
            }
        };
        auto accessRange = [&](Kind k, Addr va, unsigned size) {
            const bool code = k == Kind::Fetch;
            const bool store = k == Kind::Write;
            const auto access = code ? BaseMMU::Execute :
                store ? BaseMMU::Write : BaseMMU::Read;
            const auto type = code ? ruby::RubyRequestType_IFETCH :
                store ? ruby::RubyRequestType_ST :
                k == Kind::Flush ? ruby::RubyRequestType_FLUSH :
                                   ruby::RubyRequestType_LD;
            while (size) {
                const unsigned bytes = std::min<unsigned>(
                    size, 4096 - (va & PageMask4K));
                const auto *leaf = mappings.lookup(va, access);
                fatal_if(!leaf || !system->isMemAddr(leaf->paddr),
                         "Invalid START mapping for prefix VA %#x", va);
                const Addr pa = Mapping::address(*leaf, va);
                // Each x86 L1 TLB has its own replacement domain. An immediately
                // repeated reference there is already MRU and cannot reach the
                // shared TLB. Never fold a store into a load, even on the same VA.
                const Addr page = va & ~Addr(4095);
                auto &last = code ? lastI : lastD;
                const Addr key = page | Addr(store);
                if (!store && k != Kind::Flush && last == key) {
                    ++samePage;
                } else {
                    ++translations;
                    last = key;
                    auto &needed = code ? roi.fetches : store ? roi.writes : roi.reads;
                    if (needed.erase(page) && !code && !store) {
                        prefetched.erase(page);
                        offered.erase(page);
                    }
                    auto *port = code ?
                        static_cast<X86ISA::TLB *>(tc->getMMUPtr()->itb) : dtb;
                    using Source = X86ISA::TLB::WarmupSource;
                    const auto result = port->warmupAccess(tc, va, *leaf, access, ptes);
                    const auto source = result.source;
                    if (result.offeredRead) {
                        storeHits += source == Source::Shared;
                        storeWalks += source == Source::Walk;
                        storeRefreshes += result.refreshedRead;
                        // An offer can itself be evicted later. Do not revive
                        // the result from a separate observation after replay.
                        if (roi.reads.contains(page))
                            offered.insert(page);
                    }
                    fills += source != Source::L1;
                    stlbHits += source == Source::Shared;
                    walks += source == Source::Walk;
                    replayPtes();
                }
                for (Addr line = pa & ~LineMask64; line < pa + bytes;
                     line += 64) {
                    issue(line, type, false);
                    ++requests;
                }
                size -= bytes;
                va += bytes;
                // Coalescing a demand TLB hit cannot remove a stream sample.
                // Determine the destination from ordered reads alone, even if
                // Q will never consume this page. Its fill can displace another.
                if (adjacent && k == Kind::Read) {
                    auto [it, fresh] = ordinary.try_emplace(fetch.pc);
                    if (fresh)
                        it->second = mappings.ordinaryRead(fetch);
                    if (!it->second)
                        continue;
                    auto next = dtb->warmupAdjacentRead(tc, va - bytes, *leaf, ptes);
                    if (next) {
                        ++probeFills;
                        lastD = MaxAddr;
                        if (roi.reads.contains(*next))
                            prefetched.insert(*next);
                    }
                    if (!ptes.empty()) {
                        ++probes;
                        probeReads += ptes.size();
                        replayPtes();
                    }
                }
            }
        };
        auto finish = [&](Addr next) {
            const bool straight = fetch.kind == Kind::Fetch ||
                fetch.kind == Kind::ConditionalFallthrough;
            fatal_if(straight && fetch.pc + fetch.bytes != next,
                     "Broken prefix successor at %#x", fetch.pc);
            if (fetch.kind != Kind::Fetch)
                trainBranch(fetch, next);
        };
        for (uint64_t i = 0; i < header.words; ++i) {
            const auto word = in.word(i);
            const auto k = kind(word);
            const Addr va = address(word);
            const auto bytes = width(word);
            fatal_if(k > Kind::Return || va > AddressMask - (bytes - 1) ||
                     (k == Kind::Flush && bytes != 1),
                     "Invalid history word %llu", i);
            if (isMemory(k)) {
                fatal_if(!i, "Orphan warmup memory reference");
                accessRange(k, va, bytes);
            } else {
                fatal_if(bytes > 15 || (!i && va != header.begin),
                         "Invalid prefix instruction at %#x", va);
                if (i)
                    finish(va);
                fetch = {va, bytes, k};
                accessRange(Kind::Fetch, va, bytes);
            }
        }
        finish(header.start);
        pred->drainSanityCheck();
        coveredPages = targetPages - roi.translations();

        // Choose between otherwise equal observations only. Keep the
        // original order of accepted fills for replacement state.
        auto *shared = static_cast<X86ISA::TLB *>(dtb->nextLevel());
        std::vector<X86ISA::TLB::ReadCandidate> l1Rows, sharedRows;
        for (const auto &[index, tier] : observed) {
            const auto target = in.target(index);
            const bool data = tier <= Tier::LLC;
            const Addr va = address(target.key) &
                (data ? ~LineMask64 : ~PageMask4K);
            const auto *leaf = mappings.lookup(va, BaseMMU::Read);
            if (!leaf || leaf->logBytes != 12 ||
                !system->isMemAddr(leaf->paddr)) {
                ++unmapped;
                continue;
            }
            if (data) {
                const auto level = tier == Tier::L1D ? WarmupLevel::L1D :
                    tier == Tier::L2 ? WarmupLevel::L2 : WarmupLevel::LLC;
                supplements.push_back({Mapping::address(*leaf, va), level,
                                       target.first});
            } else {
                if (prefetched.contains(va) || offered.contains(va) ||
                    !roi.reads.erase(va)) {
                    ++conflicts;
                    continue;
                }
                auto &rows = tier == Tier::Stlb ? sharedRows : l1Rows;
                rows.emplace_back(leaf, target.first);
            }
        }
        inferredDtlb = dtb->supplementReads(l1Rows);
        addedStlb = shared ? shared->supplementReads(sharedRows) : 0;
        conflicts += l1Rows.size() + sharedRows.size() - inferredDtlb - addedStlb;
    };
    const auto resident = ruby::primeSprCaches(
        *cfg.warmup_ruby, *system, tc->getCpuPtr()->cpuId(), replay,
        &roi.lines, !missingMapping, roiPtes, codePages, supplements);
    captureReadTags(true);
    std::ostringstream info;
    info << "{\"observations\":" << observed.size()
         << ",\"roi_lines\":" << targetLines
         << ",\"roi_translations\":" << targetPages
         << ",\"prefix_translations_matched\":" << coveredPages
         << ",\"adjacent_walks\":" << probes
         << ",\"adjacent_fills\":" << probeFills
         << ",\"adjacent_pte_reads\":" << probeReads
         << ",\"adjacent_roi_fills\":" << prefetched.size()
         << ",\"store_hit_offers\":" << storeHits
         << ",\"store_hit_refreshes\":" << storeRefreshes
         << ",\"store_walk_offers\":" << storeWalks
         << ",\"store_roi_offers\":" << offered.size()
         << ",\"roi_branch_pcs\":" << targetBranches
         << ",\"trained_roi_pcs\":" << trainedTargets
         << ",\"roi_pte_lines\":" << roiPtes.size()
         << ",\"missing_mapping\":" << missingMapping
         << ",\"shared_install_filter\":" << resident.filtering
         << ",\"tlb_replayed\":" << translations
         << ",\"tlb_coalesced\":" << samePage
         << ",\"cache_requests\":" << requests
         << ",\"cache_coalesced\":" << resident.redundant
         << ",\"cache_replayed\":" << resident.replayed
         << ",\"l1i\":" << resident.l1i << ",\"l1d\":" << resident.l1d
         << ",\"l2\":" << resident.l2 << ",\"llc\":" << resident.llc
         << ",\"llc_only\":" << resident.victims
         << ",\"bypassed\":" << resident.bypassed
         << ",\"sf_dropped\":" << resident.sfDropped
         << ",\"home_demands\":" << resident.homeDemands
         << ",\"home_hits\":" << resident.homeHits
         << ",\"home_returns\":" << resident.homeReturns
         << ",\"home_reused\":" << resident.homeReused
         << ",\"home_exclusive_data\":" << resident.homeExclusiveData
         << ",\"home_dirty\":" << resident.homeDirty
         << ",\"home_victim_sets\":" << resident.homeVictimSets
         << ",\"home_code_sets\":" << resident.homeCodeSets
         << ",\"home_omitted\":" << resident.homeOmitted
         << ",\"selection_seconds\":" << resident.selectionSeconds
         << ",\"install_seconds\":" << resident.installSeconds
         << ",\"supplement_l1d\":" << resident.addedL1d
         << ",\"supplement_l2\":" << resident.addedL2
         << ",\"supplement_llc\":" << resident.addedLlc
         << ",\"supplement_inferred_dtlb\":" << inferredDtlb
         << ",\"supplement_stlb\":" << addedStlb
         << ",\"supplement_unmapped\":" << unmapped
         << ",\"cache_conflicts\":" << resident.conflicts
         << ",\"tlb_conflicts\":" << conflicts
         << ",\"stlb_hits\":" << stlbHits << ",\"walks\":" << walks
         << ",\"pte_reads\":" << pteReads
         << ",\"tlb_fills\":" << fills << ",\"trained\":" << trained
         << ",\"skipped_branches\":" << skipped << "}";
    return info.str();
}

} // namespace gem5::o3
