// SPDX-License-Identifier: BSD-3-Clause
// Build only stable MESIF states, once, before the first timing event.
// No sequencer requests, clock rewind, speculative data or pending messages.

#include "mem/ruby/system/SprWarmup.hh"

#include <algorithm>
#include <chrono>
#include <map>
#include <tuple>
#include <unordered_map>

#include "base/logging.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "sim/system.hh"

#if SPR_WARMUP_MESIF
#include "mem/cache/replacement_policies/lru_rp.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/Directory_Entry.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/L1Cache_DataEntry.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/L1Cache_Entry.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/L2Cache_DataEntry.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/L2Cache_Entry.hh"
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "mem/ruby/slicc_interface/RubySlicc_ComponentMapping.hh"
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/structures/DirectoryMemory.hh"
#include "params/MESIF_Three_Level_Directory_Controller.hh"
#include "params/MESIF_Three_Level_L1Cache_Controller.hh"
#include "params/MESIF_Three_Level_L2Cache_Controller.hh"
#endif

namespace gem5::ruby
{

bool
snapshotSprHome(RubySystem &ruby, std::unordered_map<Addr, uint8_t> &tags)
{
#if SPR_WARMUP_MESIF
    using namespace MESIF_Three_Level;
    if (!ruby.getProtocolInfo().isMesifThreeLevel() ||
        ruby.getBlockSizeBytes() != 64)
        return false;
    using Params = MESIF_Three_Level_L2Cache_ControllerParams;
    for (const auto &[id, controller] :
         ruby.m_abstract_controls.at(MachineType_L2Cache)) {
        auto &cache = *static_cast<const Params &>(
            controller->params()).L2cache;
        if (!cache.directorySize())
            continue;
        auto record = [&](Addr pa) {
            const auto *data =
                static_cast<const L2Cache_DataEntry *>(cache.lookup(pa));
            const auto *dir = static_cast<const L2Cache_Entry *>(
                cache.lookupDirectory(pa));
            if (!dir || !data || !data->getDataValid())
                return;
            const auto state = dir->getCacheState();
            const bool exclusive = state == L2Cache_State_MT;
            const bool stable = exclusive || state == L2Cache_State_SS ||
                                state == L2Cache_State_M;
            tags.emplace(pa >> 6, 1 | (data->getReused() << 1) |
                         (exclusive << 2) | (dir->getDirty() << 3) |
                         (!stable << 4));
        };
        for (int i = 0; i < cache.getNumBlocks(); ++i) {
            if (Addr pa = cache.getAddressAtIdx(i))
                record(pa);
        }
        record(0);
    }
    return true;
#else
    return false;
#endif
}

WarmupResidency
primeSprCaches(RubySystem &ruby, System &system, int cpu,
               const Replay &replay, const std::unordered_set<Addr> *targets,
               bool mappingsComplete, const std::unordered_set<Addr> &pteLines,
               const std::unordered_set<Addr> &codePages,
               const std::vector<CacheSupplement> &supplements)
{
#if SPR_WARMUP_MESIF
    using namespace MESIF_Three_Level;
    fatal_if(!ruby.getProtocolInfo().isMesifThreeLevel() ||
             ruby.getBlockSizeBytes() != 64 || !ruby.getWarmupEnabled() ||
             !ruby.m_cache_recorder || ruby.m_cache_recorder->getTraceSize(),
             "Warmup requires an empty MESIF KVM checkpoint");

    const auto &controllers = ruby.m_abstract_controls;
    auto *worker = controllers.at(MachineType_L1Cache).at(cpu);
    using PrivateParams = MESIF_Three_Level_L1Cache_ControllerParams;
    using DirParams = MESIF_Three_Level_Directory_ControllerParams;
    const auto &p = static_cast<const PrivateParams &>(worker->params());
    struct Copies
    {
        // Number of live private data ways (I, D and L2). A long
        // stream leaves mostly LLC-only or fully displaced lines.
        uint8_t privateWays = 0;
        bool shared = false;
        bool written = false;
        bool writtenHere = false;
        bool homeDirty = false;
    };
    std::unordered_map<Addr, Copies> seen;

    WarmupResidency result;
    // Rank accesses below START without advancing gem5's clock. Reserve
    // stamps 0 and 1 for invalid and BIP cold entries, 2 for additions.
    const Tick now = curTick();
    Tick stamp = 2;
    auto remember = [&](CacheMemory &cache, AbstractCacheEntry *entry) {
        const auto &cfg = static_cast<const RubyCacheParams &>(cache.params());
        auto *lru = dynamic_cast<const replacement_policy::LRU *>(
            cfg.replacement_policy);
        if (lru)
            lru->restoreTouch(entry->replacementData, now, stamp);
        entry->setLastAccess(stamp);
    };
    auto hit = [&](CacheMemory &cache, AbstractCacheEntry *entry) {
        cache.setMRU(entry);
        remember(cache, entry);
    };
    auto bankOf = [&](Addr pa) {
        return mapAddressToModulo(pa, MachineType_L2Cache,
            ruby.getBlockSizeBits(), p.l2_select_num_banks, p.cluster_id,
            p.index_xor_shift1, p.index_xor_shift2);
    };
    auto homeOf = [&](Addr pa) -> const auto & {
        auto bank = bankOf(pa);
        return static_cast<const MESIF_Three_Level_L2Cache_ControllerParams &>(
            controllers.at(bank.type).at(bank.num)->params());
    };
    using Clock = std::chrono::steady_clock;
    using Seconds = std::chrono::duration<double>;
    // Mirror ha_profileRequest in the home controller. Walks and
    // instruction reads compete for data but do not train reuse.
    auto demand = [&](CacheMemory &cache, L2Cache_DataEntry *data) {
        ++result.homeDemands;
        cache.observeHomeReuse(data != nullptr, data && data->getReused());
        if (data) {
            data->getReused() = true;
            ++result.homeHits;
        }
    };
    auto fillHome = [&](Addr pa, bool returning) {
        const auto &cfg = homeOf(pa);
        auto &cache = *cfg.L2cache;
        auto *entry = cache.lookup(pa);
        bool bypass = false;
        // SS and DS acknowledge the last code PUTX without claiming a
        // way. In particular a former SS way may already have been lost.
        const bool sharedReturn = returning && seen.at(pa).shared;
        if (!sharedReturn && !entry && !cache.cacheAvail(pa)) {
            auto victim = cache.cacheProbe(pa);
            // DT + PUTX can bypass a full home set. Code fills cannot.
            auto *old = static_cast<L2Cache_DataEntry *>(cache.lookup(victim));
            bypass = returning && cfg.victim_bypass &&
                !cache.replaceVictim(old->getReused(), cfg.insertion_pct);
            if (!bypass) {
                // A shared writeback makes memory current (SS -> DS).
                // An exclusive owner keeps its responsibility (MT -> DT).
                auto &displaced = seen.at(victim);
                if (displaced.shared)
                    displaced.homeDirty = false;
                cache.deallocate(victim);
            }
        }
        // Every PUTX advances the phase, including a bypass or an
        // existing MT/SS data way. Decide before advancing the phase.
        if (returning) {
            ++result.homeReturns;
            cache.acceptVictim(cfg.insertion_pct);
        }
        if (bypass) {
            ++result.bypassed;
        } else if (!entry && !sharedReturn) {
            remember(cache, cache.allocate(pa, new L2Cache_DataEntry));
        } else if (!returning) {
            hit(cache, entry);
        }
    };
    auto drop = [](CacheMemory &cache, Addr pa) {
        if (cache.lookup(pa))
            cache.deallocate(pa);
    };
    auto dropPrivate = [&](Addr pa) {
        drop(*p.Icache, pa);
        drop(*p.Dcache, pa);
        drop(*p.L2cache, pa);
        seen.at(pa).privateWays = 0;
        homeOf(pa).L2cache->sfRelease(pa);
    };
    auto allocate = [&](CacheMemory &cache, Addr pa) {
        remember(cache, cache.allocate(pa, new L1Cache_DataEntry));
    };

    // Reserve data ways and snoop-filter credits in access order. Only
    // off-core fills need a fresh credit. A private hit never promotes
    // another level that did not serve it.
    std::vector<Addr> lastI(p.Icache->getNumBlocks() /
                            p.Icache->getCacheAssoc(), MaxAddr);
    std::vector<Addr> lastD(p.Dcache->getNumBlocks() /
                            p.Dcache->getCacheAssoc(), MaxAddr);
    auto access = [&](Addr pa, RubyRequestType type, bool pageWalk) {
        ++stamp;
        fatal_if(stamp >= now, "Insufficient pre-START ticks for LRU");
        if (type == RubyRequestType_FLUSH) {
            ++result.replayed;
            auto &copies = seen[pa];
            if (copies.privateWays)
                dropPrivate(pa);
            drop(*homeOf(pa).L2cache, pa);
            copies = {};
            return;
        }

        const bool code = type == RubyRequestType_IFETCH;
        auto &l1 = code ? *p.Icache : *p.Dcache;
        auto *entry = l1.lookup(pa);
        {
            // A read of the same MRU way after accesses to *other*
            // sets leaves LRU and LRU3PLRU4 unchanged. Require a real
            // tag hit: L2, SF, stores or flushes can revoke the copy.
            auto &last = (code ? lastI : lastD)[l1.addressToCacheSet(pa)];
            if (entry && pa == last && type != RubyRequestType_ST) {
                ++result.redundant;
                return;
            }
            last = pa;
        }
        ++result.replayed;
        auto [state, fresh] = seen.try_emplace(pa);
        auto &copies = state->second;
        if (entry) {
            hit(l1, entry);
        } else {
            if (!l1.cacheAvail(pa)) {
                const Addr victim = l1.cacheProbe(pa);
                l1.deallocate(victim);
                auto &displaced = seen.at(victim);
                if (!code)
                    displaced.writtenHere = false;
                assert(displaced.privateWays);
                if (--displaced.privateWays == 0) {
                    homeOf(victim).L2cache->sfRelease(victim);
                    // A local shared I/D replacement after its L2 way
                    // has gone does not issue a redundant code PUTX.
                    if (!displaced.shared)
                        fillHome(victim, true);
                }
            }
            if (!copies.privateWays) {
                auto &home = *homeOf(pa).L2cache;
                if (!p.L2cache->cacheAvail(pa)) {
                    const Addr victim = p.L2cache->cacheProbe(pa);
                    // A shared line may keep a sibling L1 copy. E/M
                    // victims surrender all private ways to the home.
                    auto &displaced = seen.at(victim);
                    if (displaced.shared) {
                        p.L2cache->deallocate(victim);
                        assert(displaced.privateWays);
                        if (--displaced.privateWays == 0) {
                            homeOf(victim).L2cache->sfRelease(victim);
                            fillHome(victim, true);
                        }
                    } else {
                        dropPrivate(victim);
                        fillHome(victim, true);
                    }
                }
                if (!home.sfHasSpace(pa)) {
                    const Addr victim = home.sfVictim(pa);
                    dropPrivate(victim);
                    drop(home, victim);
                    ++result.sfDropped;
                }
                home.sfAllocate(pa);
                allocate(*p.L2cache, pa);
                auto *data = fresh ? nullptr :
                    static_cast<L2Cache_DataEntry *>(home.lookup(pa));
                if (!code && !pageWalk)
                    demand(home, data);
                const bool dirty = data && (copies.homeDirty || copies.written);
                copies = {};
                copies.privateWays = 1;
                copies.homeDirty = dirty;
                copies.shared = code;
                if (code)
                    fillHome(pa, false);
                else if (data)
                    hit(home, data);
            } else if (auto *l2 = p.L2cache->lookup(pa)) {
                hit(*p.L2cache, l2);
            }
            allocate(l1, pa);
            ++copies.privateWays;
        }
        if (type == RubyRequestType_ST) {
            if (copies.shared) {
                auto &home = *homeOf(pa).L2cache;
                home.sfTouch(pa);
                auto *data = static_cast<L2Cache_DataEntry *>(home.lookup(pa));
                demand(home, data);
                if (data)
                    hit(home, data);
            }
            copies.shared = false;
            copies.written = copies.writtenHere = true;
            if (p.Icache->lookup(pa)) {
                p.Icache->deallocate(pa);
                --copies.privateWays;
            }
        }
    };
    if (replay)
        replay(access);

    // A measured tier supplies one data way. No speculative fills of
    // other levels, no replacement and no revival of a flushed alias.
    stamp = 2;
    std::vector<const CacheSupplement *> selected;
    for (const auto &row : supplements) {
        if ((targets && !targets->contains(row.pa)) || seen.contains(row.pa))
            ++result.conflicts;
        else
            selected.push_back(&row);
    }
    if (targets && !selected.empty()) {
        // Reserve slots in evidence order without touching replacement
        // state. A private line needs both a data way and an SF way.
        std::stable_sort(selected.begin(), selected.end(),
            [](auto *a, auto *b) {
                return std::tie(a->level, a->first) <
                       std::tie(b->level, b->first);
            });
        std::map<std::tuple<CacheMemory *, bool, size_t>, unsigned> slots;
        auto room = [&](CacheMemory &cache, Addr pa, bool sf) -> unsigned & {
            const size_t set = sf ? cache.addressToSfSet(pa) :
                cache.addressToCacheSet(pa);
            auto [it, fresh] = slots.try_emplace(std::make_tuple(&cache, sf, set));
            if (fresh)
                it->second = cache.warmupSlots(pa, sf);
            return it->second;
        };
        auto reject = [&](const CacheSupplement *row) {
            const auto pa = row->pa;
            auto &home = *homeOf(pa).L2cache;
            auto &cache = row->level == WarmupLevel::L1D ? *p.Dcache :
                row->level == WarmupLevel::L2 ? *p.L2cache : home;
            auto &data = room(cache, pa, false);
            if (!data)
                return true;
            if (&cache != &home && home.sfEnabled()) {
                auto &sf = room(home, pa, true);
                if (!sf)
                    return true;
                --sf;
            }
            --data;
            return false;
        };
        // Only membership is affected by the first-use ordinal. All
        // accepted rows are installed in their original survey order.
        auto end = std::remove_if(selected.begin(), selected.end(), reject);
        result.conflicts += selected.end() - end;
        selected.erase(end, selected.end());
        std::sort(selected.begin(), selected.end());
    }
    for (const auto *row : selected) {
        const auto pa = row->pa;
        const auto level = row->level;
        auto &home = *homeOf(pa).L2cache;
        if (level == WarmupLevel::LLC) {
            if (!home.cacheAvail(pa)) {
                ++result.conflicts;
                continue;
            }
            fillHome(pa, false);
            ++result.addedLlc;
        } else {
            const bool l1 = level == WarmupLevel::L1D;
            auto &cache = l1 ? *p.Dcache : *p.L2cache;
            if (!cache.cacheAvail(pa) || !home.sfHasSpace(pa)) {
                ++result.conflicts;
                continue;
            }
            home.sfAllocate(pa);
            allocate(cache, pa);
            if (l1)
                ++result.addedL1d;
            else
                ++result.addedL2;
        }
        seen[pa].privateWays = level != WarmupLevel::LLC;
    }

    const auto selecting = Clock::now();
    std::unordered_map<const CacheMemory *, std::unordered_set<int64_t>> banks;
    result.filtering = targets && mappingsComplete;
    if (result.filtering) {
        for (const auto *group : {targets, &pteLines}) {
            for (Addr pa : *group) {
                auto *home = homeOf(pa).L2cache;
                banks[home].insert(home->addressToCacheSet(pa));
            }
        }
        // A miss on a target can evict a *different* private line. Its
        // PUTX observes availability, bypass and an eventual dirty
        // eviction in the victim's own home set. Speculation and
        // translation can displace private copies outside the committed
        // footprint. Protect all current owners before discarding ways.
        for (const auto &[pa, copies] : seen) {
            if (!copies.privateWays)
                continue;
            auto *home = homeOf(pa).L2cache;
            result.homeVictimSets += banks[home].insert(
                home->addressToCacheSet(pa)).second;
        }
        // Fetch credits bound concurrent requests, not the number of
        // distinct blocks fetched between two committed branches. A
        // predicted fetch can fill a new home way anywhere on the same
        // code page. Only retain existing occupants of those home sets.
        for (Addr page : codePages) {
            for (Addr off = 0; off < 4096; off += 64) {
                const Addr pa = (page << 12) | off;
                auto *home = homeOf(pa).L2cache;
                result.homeCodeSets += banks[home].insert(
                    home->addressToCacheSet(pa)).second;
            }
        }
    }
    const auto installing = Clock::now();
    result.selectionSeconds = Seconds(installing - selecting).count();
    for (const auto &[pa, copies] : seen) {
        const bool owner = copies.privateWays != 0;
        assert(copies.privateWays == int(p.Icache->lookup(pa) != nullptr) +
                                     int(p.Dcache->lookup(pa) != nullptr) +
                                     int(p.L2cache->lookup(pa) != nullptr));
        auto *llc = homeOf(pa).L2cache;
        auto *data = static_cast<L2Cache_DataEntry *>(llc->lookup(pa));
        if (!owner && !data)
            continue;
        // No private copy, directory, memory owner or pending packet
        // exists for an omitted way. START RAM already has its bytes.
        // Keep all ways of each target set, including non-target victims.
        if (!owner && result.filtering &&
            !banks[llc].contains(llc->addressToCacheSet(pa))) {
            llc->deallocate(pa);
            ++result.homeOmitted;
            continue;
        }
        const auto bank = bankOf(pa);
        auto *home = controllers.at(bank.type).at(bank.num);
        const auto mem = home->mapAddressToMachine(pa, MachineType_Directory);
        auto *dir = static_cast<const DirParams &>(
            controllers.at(mem.type).at(mem.num)->params()).directory;
        fatal_if(!dir->isPresent(pa) || dir->lookup(pa) ||
                 llc->lookupDirectory(pa) || p.L2cache->lookupDirectory(pa),
                 "Nonempty or misrouted warmup line %#x", pa);
        uint8_t bytes[64];
        auto req = std::make_shared<Request>(pa, sizeof(bytes), 0,
                                              Request::funcRequestorId);
        Packet read(req, MemCmd::ReadReq);
        read.dataStatic(bytes);
        system.getPhysMem().functionalAccess(&read);

        // Read misses get exclusive clean ownership. An observed store
        // grants M with matching bytes already present in checkpoint RAM.
        const bool shared = copies.shared;
        if (owner) {
            auto *i = static_cast<L1Cache_DataEntry *>(p.Icache->lookup(pa));
            auto *d = static_cast<L1Cache_DataEntry *>(p.Dcache->lookup(pa));
            auto *l2 = static_cast<L1Cache_DataEntry *>(p.L2cache->lookup(pa));
            auto *priv = new L1Cache_Entry;
            p.L2cache->allocateDirectory(pa, priv);
            priv->getCacheState() = shared ? L1Cache_State_S :
                copies.written ? L1Cache_State_M : L1Cache_State_E;
            priv->getDirty() = copies.written;
            const auto perm =
                L1Cache_State_to_permission(priv->getCacheState());
            priv->changePermission(perm);
            if (i) {
                i->getDataBlk().setData(bytes, 0, sizeof(bytes));
                p.Icache->setL1Permission(i, perm);
                ++result.l1i;
            }
            if (d) {
                d->getDataBlk().setData(bytes, 0, sizeof(bytes));
                d->getWrittenHere() = copies.writtenHere;
                p.Dcache->setL1Permission(d, perm);
                ++result.l1d;
            }
            if (l2) {
                l2->getDataBlk().setData(bytes, 0, sizeof(bytes));
                l2->getInstructionFill() = shared;
                l2->changePermission(perm);
                ++result.l2;
            }
        }

        auto *entry = new L2Cache_Entry;
        llc->allocateDirectory(pa, entry);
        // A private E reload of dirty home data leaves writeback
        // responsibility at the home, even if its data way is lost.
        entry->getDirty() = copies.homeDirty || (!owner && copies.written);
        result.homeDirty += entry->getDirty();
        if (!owner) {
            entry->getCacheState() = L2Cache_State_M;
            ++result.victims;
        } else {
            entry->getSharers().add(worker->getMachineID());
            if (shared) {
                entry->getForwarder().add(worker->getMachineID());
                entry->getCacheState() = data ? L2Cache_State_SS :
                                                L2Cache_State_DS;
            } else {
                entry->getExclusive() = worker->getMachineID();
                entry->getCacheState() = data ? L2Cache_State_MT :
                                                L2Cache_State_DT;
                result.homeExclusiveData += data != nullptr;
            }
        }
        auto permission = L2Cache_State_to_permission(entry->getCacheState());
        entry->changePermission(permission);
        if (data) {
            data->getDataBlk().setData(bytes, 0, sizeof(bytes));
            data->getDataValid() = true;
            result.homeReused += data->getReused();
            data->changePermission(permission);
            ++result.llc;
        }
        auto *memory = new Directory_Entry;
        dir->allocate(pa, memory);
        memory->getDirectoryState() = Directory_State_M;
        memory->getOwner() = bank;
        memory->changePermission(AccessPermission_Maybe_Stale);
    }
    result.installSeconds = Seconds(Clock::now() - installing).count();
    return result;
#else
    fatal("SPR cache warmup requires MESIF_Three_Level");
#endif
}

} // namespace gem5::ruby
