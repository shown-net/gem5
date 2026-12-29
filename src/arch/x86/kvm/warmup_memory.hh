// SPDX-License-Identifier: BSD-3-Clause
// Read-only guest view while the user worker is drained. No access here
// changes a guest PTE, faults a guest page in, or warms a target TLB.
#pragma once

#include <array>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arch/x86/regs/misc.hh"
#include "arch/x86/warmup.hh"
#include "base/loader/image_file_data.hh"
#include "cpu/thread_context.hh"
#include "mem/physical.hh"
#include "sim/system.hh"

namespace gem5::X86ISA::warmup
{

class FrozenMemory
{
    static constexpr Addr PteAddr = 0x000ffffffffff000ULL;
    // In the order returned by the CPU collector's kernel_layout().
    enum Field {
        InitTask, Tasks, Mm, Pgd, Mmap, Start, End, Next, Flags, Ops,
        Offset, File, Uffd, Inode, Fields
    };

    struct Area
    {
        Addr end, flags, ops, offset, file, uffd;
    };
    struct Page
    {
        Addr pa = 0;
        unsigned bits = 0;
        bool empty = false;
        const uint8_t *data = nullptr;
    };
    const std::vector<memory::BackingStoreEntry> ram;
    const std::vector<uint64_t> &layout;
    const loader::ImageFileData &image;
    const Addr cr3, marker;
    std::map<Addr, Area> areas;
    Addr program = 0;
    std::unordered_map<Addr, Page> pages;
    Addr last = MaxAddr;
    Page *cached = nullptr;

    const uint8_t *
    physical(Addr pa, unsigned bytes) const
    {
        for (const auto &region : ram) {
            if (region.kvmMap && region.pmem && region.range.contains(pa) &&
                region.range.contains(pa + bytes - 1))
                return region.pmem + (pa - region.range.start());
        }
        return nullptr;
    }

    Page
    walk(Addr va, bool user) const
    {
        Addr table = cr3 & PteAddr;
        for (unsigned shift : {39, 30, 21, 12}) {
            const auto *ptr = physical(table + ((va >> shift) & 511) * 8, 8);
            if (!ptr)
                return {};
            Addr pte;
            std::memcpy(&pte, ptr, 8);
            if (!pte)
                return {.empty = true};
            if (!(pte & 1) || (user && !(pte & 4)))
                return {};
            table = pte & PteAddr;
            if (shift == 12 || (shift != 39 && (pte & 128))) {
                const Addr mask = (Addr(1) << shift) - 1;
                Addr pa = ((table & ~mask) | (va & mask)) & ~PageMask4K;
                auto *data = physical(pa, 4096);
                if ((pte & 16) || !data)
                    return {};
                return {pa, shift, false, data};
            }
        }
        return {};
    }

    uint64_t
    kernel(Addr va) const
    {
        auto leaf = walk(va, false);
        fatal_if((va >> 47) != 0x1ffff || !leaf.data || (va & 7),
                 "Cannot read guest VMA metadata at %#x", va);
        uint64_t value;
        std::memcpy(&value, leaf.data + (va & PageMask4K), 8);
        return value;
    }

    void
    loadAreas()
    {
        fatal_if(layout.size() != Fields,
                 "Missing guest Linux layout for warmup input");
        Addr task = layout[InitTask], mm = 0;
        std::unordered_set<Addr> visited;
        while (visited.insert(task).second) {
            mm = kernel(task + layout[Mm]);
            if (mm) {
                const auto pgd = walk(kernel(mm + layout[Pgd]), false);
                if (pgd.data && pgd.pa == (cr3 & PteAddr))
                    break;
            }
            mm = 0;
            task = kernel(task + layout[Tasks]) - layout[Tasks];
        }
        fatal_if(!mm, "No guest task matches warmup CR3 %#x", cr3);
        for (Addr v = kernel(mm + layout[Mmap]); v;
             v = kernel(v + layout[Next])) {
            auto get = [&](Field f) { return kernel(v + layout[f]); };
            const Addr low = get(Start), high = get(End);
            fatal_if(high <= low || (!areas.empty() &&
                     low < areas.rbegin()->second.end),
                     "Invalid guest VMA list");
            const auto file = get(File);
            const auto inode = file ? kernel(file + layout[Inode]) : 0;
            areas.emplace(low, Area{high, get(Flags), get(Ops), get(Offset),
                                    inode, get(Uffd)});
            // The explicit loader is mm->exe_file. The marker's own
            // executable mapping identifies the frozen program instead.
            if (low <= marker && marker < high && (get(Flags) & 4)) {
                const auto offset = (get(Offset) << 12) + marker - low;
                const auto code = walk(marker, true);
                if (inode && code.data && offset < image.len() &&
                    code.data[marker & PageMask4K] == image.data()[offset])
                    program = inode;
            }
        }
    }

  public:
    uint64_t anonInputs = 0, fileInputs = 0;

    FrozenMemory(ThreadContext &tc, const std::vector<uint64_t> &offsets,
                 const loader::ImageFileData &elf)
        : ram(tc.getSystemPtr()->getPhysMem().getBackingStore()),
          layout(offsets), image(elf),
          cr3(tc.readMiscRegNoEffect(misc_reg::Cr3)),
          marker(tc.pcState().instAddr())
    {
        fatal_if(tc.readMiscRegNoEffect(misc_reg::Cr4) & (1ULL << 12),
                 "Warmup requires four-level paging");
    }

    const Page &
    mapping(Addr va)
    {
        const Addr base = va & ~PageMask4K;
        if (base != last) {
            auto [it, fresh] = pages.try_emplace(base);
            if (fresh)
                it->second = walk(base, true);
            cached = &it->second;
            last = base;
        }
        return *cached;
    }

    const uint8_t *
    resolve(Addr va)
    {
        const auto &page = mapping(va);
        return page.data ? page.data + (va & PageMask4K) : nullptr;
    }

    const uint8_t *
    input(Addr va, Addr pc, unsigned bytes, bool code)
    {
        const Addr base = va & ~LineMask64;
        if (areas.empty())
            loadAreas();
        auto it = areas.upper_bound(va);
        fatal_if(!mapping(va).empty || it == areas.begin() ||
                 va >= std::prev(it)->second.end,
                 "Missing or nonempty PTE PC %#x VA %#x width %u",
                 pc, va, bytes);
        const auto &[lo, v] = *std::prev(it);
        // Ordinary private mappings only. Exclude shared, PFNMAP, IO,
        // hugetlb, mixed and userfaultfd-managed mappings.
        constexpr Addr special = 8 | 0x400 | 0x4000 | 0x400000 | 0x10000000;
        fatal_if(v.uffd || (v.flags & special) || !(v.flags & (code ? 4 : 1)),
                 "Unsupported VMA PC %#x VA %#x width %u", pc, va, bytes);
        if (!v.file && !v.ops && !code) {
            static constexpr std::array<uint8_t, 64> zero{};
            ++anonInputs;
            return zero.data();
        }
        const Addr offset = (v.offset << 12) + base - lo;
        fatal_if(!program || v.file != program ||
                 v.offset > (image.len() >> 12) || offset >= image.len() ||
                 image.len() - offset < 64,
                 "Unknown file input PC %#x VA %#x width %u", pc, va, bytes);
        ++fileInputs;
        return image.data() + offset;
    }

    void
    checkMappings(FrozenMemory &start) const
    {
        for (const auto &[va, page] : pages) {
            if (page.data) {
                const auto &current = start.mapping(va);
                fatal_if(!current.data || current.pa != page.pa,
                         "Unstable prefix mapping at %#x", va);
            }
        }
    }
};

} // namespace gem5::X86ISA::warmup
