/*
 * Copyright (c) 2007 The Hewlett-Packard Development Company
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __ARCH_X86_TLB_HH__
#define __ARCH_X86_TLB_HH__

#include <array>
#include <functional>
#include <optional>
#include <list>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "arch/generic/tlb.hh"
#include "arch/x86/adjacent_page.hh"
#include "arch/x86/pagetable.hh"
#include "base/trie.hh"
#include "mem/request.hh"
#include "params/X86TLB.hh"
#include "sim/stats.hh"
#include "sim/full_system.hh"

namespace gem5
{

class BaseCPU;
class RepCopyAccess;
class ThreadContext;

namespace X86ISA
{
    class Walker;

    class TLB : public BaseTLB
    {
      protected:
        friend class Walker;

        typedef std::list<TlbEntry *> EntryList;

        uint32_t configAddress;

      public:

        typedef X86TLBParams Params;
        TLB(const Params &p);

        void takeOverFrom(BaseTLB *otlb) override { functional_mmu::lifecycle(this); }

        TlbEntry *lookup(Addr va, bool update_lru = true,
                         BaseMMU::Mode mode = BaseMMU::Read,
                         bool timed_issue = false);
        bool knownWriteBackAccess(ThreadContext *tc, Addr address,
                                  unsigned bytes, BaseMMU::Mode mode);

        void setConfigAddress(uint32_t addr);
        // Put the context above the 48-bit VA, outside every page offset.
        static Addr concAddrPcid(Addr vpn, uint64_t pcid)
        {
            return FullSystem ? (vpn & mask(48)) | ((pcid & mask(12)) << 48)
                              : vpn;
        }

      protected:

        EntryList::iterator lookupIt(Addr va, bool update_lru = true);

        Walker * walker;

      public:
        Walker *getWalker();

        void flushAll() override;
        void onCodeInvalidation(std::function<void()> callback)
        { codeInvalidation = std::move(callback); }
        void onCodeReplacement(std::function<void(Addr, unsigned)> callback)
        { codeReplacement = std::move(callback); }
        using SharedFill = std::function<void(Addr, unsigned, unsigned,
                                              Addr, uint64_t)>;
        void onSharedFill(SharedFill callback)
        { sharedFill = std::move(callback); }

        void flushNonGlobal(int pcid = -1);
        void contextChanged();
        void invalidatePage(Addr va, uint16_t pcid, bool include_global,
                            bool page_fault = false);

        void demapPage(Addr va, uint64_t asn) override;
        bool sprData() const { return splitL1 && type() == TypeTLB::data; }
        uint64_t generation() const { return invalidationGeneration; }

      protected:
        std::function<void()> codeInvalidation;
        std::function<void(Addr, unsigned)> codeReplacement;
        SharedFill sharedFill;
        uint64_t invalidationGeneration = 0;
        uint32_t size;
        uint32_t baseSize;
        uint32_t smallPageWays;
        bool sharedDomains;
        bool splitL1;
        const bool sprItlb;
        const Cycles itlb4kReuseCycles;
        uint64_t itlbProtectedSince = 0;
        std::array<unsigned, 8> largePageTree{};
        std::array<unsigned, 16> smallPageNextPair{};
        unsigned storeTreeState = 0;
        bool
        usesStoreTree(unsigned log_bytes) const
        {
            return sprData() && (log_bytes == 12 || log_bytes == 21);
        }
        const Cycles store4kExtraCycles;
        const Cycles store4kForwardCycles;
        // Per physical write slot. The response can precede the first
        // cycle on which a different write may hit this translation.
        std::array<Tick, 16> storeReady{};
        AdjacentPage adjacentPage;
        uint64_t lastCopySource = 0;
        uint64_t lastCopyDestination = 0;
        struct AdjacentTarget
        {
            Addr page;
            const TlbEntry *resident;
        };
        std::optional<AdjacentTarget> adjacentTarget(
            ThreadContext *tc, Addr va, uint64_t pcid,
            std::optional<uint64_t> cycle = {},
            const RepCopyAccess *source = nullptr);
        void scheduleAdjacentHit(ThreadContext *tc, const RequestPtr &source,
            const AdjacentTarget &target, uint64_t pcid);
        const Cycles loadWalkTail;
        const unsigned readProbes;
        bool recordReadHits = false;
        Tick nextStoreIssue = 0;
        Tick lastStoreIssue = MaxTick;
        struct PendingStore
        {
            RequestPtr req;
            ThreadContext *tc;
            BaseMMU::Translation *translation;
            Tick since;
        };
        std::list<PendingStore> pendingStores;
        EventFunctionWrapper storeIssueEvent;
        bool offerStoreHitToLoad(const TlbEntry &leaf, uint64_t pcid);
        void serviceStoreLookups();
        void issueStore(const RequestPtr &req, ThreadContext *tc,
                        BaseMMU::Translation *translation);
        void issueTiming(const RequestPtr &req, ThreadContext *tc,
                         BaseMMU::Translation *translation, BaseMMU::Mode mode,
                         bool returned = false);
        Cycles nextLevelHitLatency;
        Cycles nextLevelMissLatency;
        struct StlbResponse
        {
            RequestPtr req;
            ThreadContext *tc;
            BaseMMU::Translation *translation;
            BaseMMU::Mode mode;
            std::optional<TlbEntry> leaf;
            uint64_t pcid, localGeneration, sharedGeneration;
            uint64_t cr3, cr4, efer;
            Tick storeReadyAt;
            bool dataProbe;
            bool cancelled = false;
            // An adjacent read has no instruction waiting for delivery.
            bool adjacent() const { return !translation; }
        };
        // A single event serves a whole edge. Requests without an O3
        // sequence retain issue order, as do fragments of one instruction.
        std::map<Tick, std::vector<StlbResponse>> nextLevelResponses;
        EventFunctionWrapper nextLevelResponseEvent;
        BaseCPU *nextLevelResponseCpu = nullptr;
        bool servingNextLevelResponses = false;
        Fault resolveLookup(const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Translation *translation, BaseMMU::Mode mode,
            Addr key, uint64_t pcid, bool timing, bool returned,
            TlbEntry *&entry, bool &delayed);
        const TlbEntry *pendingRead(ThreadContext *tc, Addr key,
                                    Cycles latency) const;
        bool resumeReadProbe(const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Translation *translation, uint64_t pcid, Cycles waited);
        bool resumeStoreProbe(const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Translation *translation, const TlbEntry &walked);
        void scheduleResponse(const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Translation *translation, BaseMMU::Mode mode,
            const TlbEntry *leaf, uint64_t pcid, Cycles latency,
            bool sharedProbe = true);
        void queueNextLevelResponse(BaseCPU *cpu, Tick when, StlbResponse item);
        bool validResponse(const StlbResponse &item) const;
        void cancelAdjacentFills(ThreadContext *tc);
        void deliverNextLevel(StlbResponse &item);
        void serviceNextLevelResponses();

        std::vector<TlbEntry> tlb;
        unsigned sharedSet(Addr vpn, unsigned log_bytes) const;
        // In tree mode, the slot number identifies both set and way.
        static constexpr unsigned SharedWays = 16;
        std::array<unsigned, 128> sharedTreeState{};
        unsigned sharedTreeSlot(Addr vpn, unsigned log_bytes) const;
        void removeEntry(TlbEntry *entry);
        void replaceEntry(TlbEntry *victim);

        EntryList freeList;

        TlbEntryTrie trie;
        TlbEntryTrie storeTrie;
        uint64_t lruSeq;

        AddrRange m5opRange;

        struct TlbStats : public statistics::Group
        {
            TlbStats(statistics::Group *parent);

            statistics::Scalar rdAccesses;
            statistics::Scalar wrAccesses;
            statistics::Scalar exAccesses;
            statistics::Scalar rdMisses;
            statistics::Scalar wrMisses;
            statistics::Scalar exMisses;
            statistics::Scalar stlbResponses;
            statistics::Scalar stlbSquashes;
            statistics::Scalar stlbRestarts;
        } stats;

        struct ItlbMissStats : public statistics::Group
        {
            explicit ItlbMissStats(statistics::Group *parent);
            statistics::Scalar STLB_HIT;
            statistics::Scalar protectionReleases;
        };
        std::unique_ptr<ItlbMissStats> itlbMissStats;

        struct DtlbMissStats : public statistics::Group
        {
            DtlbMissStats(statistics::Group *parent, const char *name);
            void countHit(ThreadContext *tc);
            statistics::Scalar STLB_HIT;
            statistics::Scalar userHits, kernelHits;
            statistics::Scalar followerHits;
        };
        struct DtlbLoadMissStats : public DtlbMissStats
        {
            explicit DtlbLoadMissStats(statistics::Group *parent);
            statistics::Scalar joinedHits;
        };
        std::unique_ptr<DtlbLoadMissStats> dtlbLoadMissStats;
        struct DtlbStoreMissStats : public DtlbMissStats
        {
            explicit DtlbStoreMissStats(statistics::Group *parent);
            statistics::Scalar stlbLoadFills;
            statistics::Scalar stlbLoadRefreshes;
            statistics::Scalar queuedLookups;
            statistics::Scalar cancelledLookups;
            statistics::Scalar lookupWaitCycles;
        };
        std::unique_ptr<DtlbStoreMissStats> dtlbStoreMissStats;

        Fault translateInt(bool read, RequestPtr req, ThreadContext *tc);

        Fault translate(const RequestPtr &req, ThreadContext *tc,
                BaseMMU::Translation *translation, BaseMMU::Mode mode,
                bool &delayedResponse, bool timing,
                bool nextLevelLookupCompleted = false);

      public:

        void evictLRU();

        uint64_t
        nextSeq()
        {
            return ++lruSeq;
        }

        Fault translateAtomic(
            const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Mode mode) override;
        Fault translateFunctional(
            const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Mode mode) override;
        void translateTiming(
            const RequestPtr &req, ThreadContext *tc,
            BaseMMU::Translation *translation, BaseMMU::Mode mode) override;

        /**
         * Do post-translation physical address finalization.
         *
         * Some addresses, for example requests going to the APIC,
         * need post-translation updates. Such physical addresses are
         * remapped into a "magic" part of the physical address space
         * by this method.
         *
         * @param req Request to updated in-place.
         * @param tc Thread context that created the request.
         * @param mode Request type (read/write/execute).
         * @return A fault on failure, NoFault otherwise.
         */
        Fault finalizePhysical(const RequestPtr &req, ThreadContext *tc,
                               BaseMMU::Mode mode) const override;

        TlbEntry *insert(Addr vpn, const TlbEntry &entry, uint64_t pcid,
                         bool fillNextLevel = true,
                         BaseMMU::Mode mode = BaseMMU::Read,
                         Tick store_ready = 0);

        // Replay one prefix translation. Only a real walk changes the
        // page-structure cache and produces requests for Ruby.
        enum class WarmupSource { L1, Shared, Walk };
        struct WarmupResult
        {
            WarmupSource source;
            bool offeredRead = false;
            bool refreshedRead = false;
        };
        void observeReadHits(bool enable) { recordReadHits = enable; }
        std::map<Addr, Addr> readPages4K(uint16_t pcid) const;
        WarmupResult warmupAccess(ThreadContext *tc, Addr va,
                                  const TlbEntry &leaf, BaseMMU::Mode mode,
                                  std::vector<Addr> &ptes);
        bool warmupAdjacentEnabled() const { return adjacentPage.enabled(); }
        static bool usesWriteBack(ThreadContext *tc, const TlbEntry &leaf);
        std::optional<Addr> warmupAdjacentRead(ThreadContext *tc, Addr va,
            const TlbEntry &leaf, std::vector<Addr> &ptes);

        // Each pair holds the START leaf and its first ROI use.
        using ReadCandidate = std::pair<const TlbEntry *, uint64_t>;
        size_t supplementReads(const std::vector<ReadCandidate> &rows);

        // Checkpointing
        void serialize(CheckpointOut &cp) const override;
        void unserialize(CheckpointIn &cp) override;

        /**
         * Get the table walker port. This is used for
         * migrating port connections during a CPU takeOverFrom()
         * call. For architectures that do not have a table walker,
         * NULL is returned, hence the use of a pointer rather than a
         * reference. For X86 this method will always return a valid
         * port pointer.
         *
         * @return A pointer to the walker port
         */
        Port *getTableWalkerPort() override;
    };

} // namespace X86ISA
} // namespace gem5

#endif // __ARCH_X86_TLB_HH__
