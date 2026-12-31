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

#ifndef __ARCH_X86_PAGE_TABLE_WALKER_HH__
#define __ARCH_X86_PAGE_TABLE_WALKER_HH__

#include <limits>
#include <map>
#include <vector>

#include "arch/generic/mmu.hh"
#include "arch/x86/faults.hh"
#include "arch/x86/pagetable.hh"
#include "arch/x86/paging_structure_cache.hh"
#include "arch/x86/tlb.hh"
#include "base/sml/service_slot.hh"
#include "base/sml/walk_progress.hh"
#include "base/types.hh"
#include "mem/packet.hh"
#include "params/X86PagetableWalker.hh"
#include "sim/clocked_object.hh"
#include "sim/faults.hh"
#include "sim/system.hh"

namespace gem5
{

class ThreadContext;

namespace X86ISA
{
    // A speculative write can discover a clean leaf. Only the oldest
    // instruction can authorize changing it. The retry rechecks permissions,
    // so a remap or a fault during the update cannot authorize the store.
    struct DirtyPageReplay : public ReExec, public BaseMMU::Translation
    {
        Walker *const walker;
        const Addr va, pa;
        const uint16_t pcid;
        const bool user;
        bool issued = false;
        bool done = false;

        DirtyPageReplay(Walker *w, Addr va, Addr pa, uint16_t pcid, bool user)
          : walker(w), va(va), pa(pa), pcid(pcid), user(user)
        {}

        void markDelayed() override {}
        void finish(const Fault &, const RequestPtr &, ThreadContext *,
                    BaseMMU::Mode) override { done = true; }
    };

    // Unlike D-bit service this check cannot authorize a store. A mapping
    // installed while the fault was speculative requires a fresh execution.
    struct PendingDataFault : public PageFault, public BaseMMU::Translation
    {
        Walker *const walker;
        const BaseMMU::Mode mode;
        const bool rmw;
        bool issued = false;
        Fault result;

        PendingDataFault(Walker *w, Addr va, BaseMMU::Mode access, bool modify)
          : PageFault(va, false, modify ? BaseMMU::Write : access, true, false),
            walker(w), mode(access), rmw(modify)
        {}

        void markDelayed() override {}
        void finish(const Fault &fault, const RequestPtr &, ThreadContext *,
                    BaseMMU::Mode) override
        {
            result = fault ? fault : std::make_shared<ReExec>();
        }
    };

    class Walker : public ClockedObject
    {
      protected:
        // Port for accessing memory
        class WalkerPort : public RequestPort
        {
          public:
            WalkerPort(const std::string &_name, Walker * _walker) :
                  RequestPort(_name), walker(_walker)
            {}

          protected:
            Walker *walker;

            bool recvTimingResp(PacketPtr pkt);
            void recvReqRetry();
        };

        friend class WalkerPort;
        WalkerPort port;

        // State to track each walk of the page table
        class WalkerState
        {
          friend class Walker;
          private:
            // Address decoding only. Timing follows the live packet,
            // the borrowed slot and the SML service transitions.
            enum Level
            {
                NoLevel,
                // Long mode
                LongPML4, LongPDP, LongPD, LongPTE,
                // PAE legacy mode
                PAEPDP, PAEPD, PAEPTE,
                // Non PAE legacy mode with and without PSE
                PSEPD, PD, PTE
            };

          protected:
            Walker *walker;
            ThreadContext *tc;
            RequestPtr req;
            Level level;
            Level nextLevel;
            int dataSize;
            bool enableNX;
            bool enableGlobal;
            unsigned inflight;
            TlbEntry entry;
            unsigned observedLeafLogBytes = 0;
            PacketPtr read;
            PacketPtr update = nullptr;
            Fault timingFault;
            BaseMMU::Translation * translation;
            BaseMMU::Mode mode;
            bool functional;
            bool timing;
            // A probe has no callback of its own and never writes a PTE.
            // After slot allocation, ordinary demands can wait for its leaf.
            bool adjacent = false;
            Tick withdrawProbeAt = MaxTick;
            bool demandWaiting = false;
            bool absentLeaf = false;
            bool leafReady = false;
            std::shared_ptr<DirtyPageReplay> dirtyOwner;
            std::shared_ptr<PendingDataFault> faultOwner;
            bool fromUser = false;
            sml::ServiceSlot *serviceSlot = nullptr;
            bool faultPresent = false;
            bool faultReserved = false;
            bool prefixHit = false;
            bool cacheablePrefix = true;
            // Same-cycle read/write arbitration may exchange the callbacks.
            // Retain the sequence which acquired this subpage's position.
            InstSeqNum admissionSeq = std::numeric_limits<InstSeqNum>::max();
            Cycles queuedAt{0};
            Cycles readAcceptedAt{0};
            unsigned physicalAddressBits = 48;
            uint64_t translationGeneration = 0;
            uint64_t walkCr3 = 0;
            uint64_t walkCr4 = 0;
            uint64_t walkEfer = 0;
            sml::WalkProgress progress;

            // A follower owns a callback and a permission check. The
            // leader alone needs packets, a page-table path and a slot.
            struct Follower
            {
                RequestPtr req;
                BaseMMU::Translation *translation;
                BaseMMU::Mode mode;
                Cycles queuedAt;
                sml::WalkProgress progress;
                Fault fault;

                Follower(const RequestPtr &request,
                         BaseMMU::Translation *callback,
                         BaseMMU::Mode access, Cycles now)
                    : req(request), translation(callback), mode(access),
                      queuedAt(now)
                {
                    progress.merge();
                }
            };
            std::vector<Follower> followers;
          public:
            WalkerState(Walker * _walker, BaseMMU::Translation *_translation,
                        const RequestPtr &_req, bool _isFunctional = false) :
                walker(_walker), req(_req), level(NoLevel),
                nextLevel(NoLevel), inflight(0), read(nullptr),
                translation(_translation),
                functional(_isFunctional), timing(false)
            {
            }
            void initState(ThreadContext * _tc, BaseMMU::Mode _mode,
                           bool _isTiming = false);
            Fault startAtomic();
            Fault startFunctional(Addr &addr, unsigned &logBytes,
                                  TlbEntry *leaf, std::vector<Addr> *warmPtes);
            void beginTiming(sml::ServiceSlot &slot);
            bool advance();
            void recvPacket(PacketPtr pkt);
            bool wasStarted() const { return serviceSlot != nullptr; }
            bool currentContext() const;
            bool hasLiveUsers() const;
            void finishWithdrawn(bool completed = false);
            std::string name() const {return walker->name();}

          private:
            void setupWalk(Addr vaddr, bool warm = false);
            Fault stepWalk(PacketPtr &write, bool warm = false);
            void checkUpdate(PacketPtr pkt);
            void discardUnsent();
            void countCompleted();
            void finishLeaf();
            void finishFault();
            void sendPrefixResponse();
            void endWalk();
            void releaseFollowers(bool completed, bool shared_fault = false,
                                  bool fill_load = false);
            BaseMMU::Mode pageFaultMode(
                BaseMMU::Mode access_mode, const RequestPtr &request) const;
            Fault pageFault(bool present, bool reserved = false);
        };

        friend class WalkerState;
        // Only leaders compete for service. Callbacks can add leaders
        // while the service event processes its snapshot.
        std::vector<WalkerState *> leaders;
        std::vector<WalkerState *> serviceBatch;
        // State for functional accesses (only need one of these per walker)
        WalkerState funcState;
        // One data-side assist can own the conditional update at a time.
        WalkerState *accessedOwner = nullptr;
        Tick accessedReady = 0;
        void releaseAssist(WalkerState *walk);

        struct WalkerSenderState : public Packet::SenderState
        {
            WalkerState * senderWalk;
            WalkerSenderState(WalkerState * _senderWalk) :
                senderWalk(_senderWalk) {}
        };

      public:

        PagingStructureCache *pagingStructureCache;
        const Cycles prefixHitLatency;
        const unsigned prefixReplayWidth;
        const Cycles pteResponseLatency;
        const Cycles rootResponseLatency;
        const Cycles accessedAssistCycles;
        const bool confirmDataFault;
        const Cycles entryCheckCycles, pageFaultGuardCycles;
        // Kick off the state machine.
        Fault start(ThreadContext * _tc, BaseMMU::Translation *translation,
                const RequestPtr &req, BaseMMU::Mode mode);
        Fault startFunctional(ThreadContext * _tc, Addr &addr,
                unsigned &logBytes, BaseMMU::Mode mode,
                TlbEntry *leaf = nullptr,
                std::vector<Addr> *warmPtes = nullptr);
        void probePage(ThreadContext *tc, Addr page);
        bool warmupProbe(ThreadContext *tc, Addr page,
                         std::vector<Addr> &ptes);
        Port &getPort(const std::string &if_name,
                      PortID idx=InvalidPortID) override;
        void squashTiming(ThreadContext *tc, bool internal);

      protected:
        // The TLB we're supposed to load.
        TLB * tlb;
        System * sys;
        RequestorID requestorId;

        // The number of outstanding walks that can be squashed per cycle.
        unsigned numSquashable;
        // Fixed storage. Only live timing leaders borrow a slot.
        std::vector<sml::ServiceSlot> walkSlots;
        // The entry microprogram streams checks through one walker. It
        // never installs a translation or fabricates page-table traffic.
        struct {
            unsigned remaining = 0;
            sml::ServiceSlot *slot = nullptr;
            Tick due = MaxTick;
            Cycles guard{0};
        } entryService;
        bool advanceEntryService();
        const Cycles slotReuseLatency;
        const Cycles adjacentIssueCycles, adjacentFillCycles;
        bool portBlocked = false;
        std::map<Tick, std::vector<PacketPtr>> responses;
        Tick squashEdge = MaxTick;
        unsigned squashedThisEdge = 0;

        struct ItlbStats : statistics::Group
        {
            explicit ItlbStats(Walker *owner);
            void preDumpStats() override;
            void resetStats() override;
            Walker *owner;
            statistics::Scalar WALK_COMPLETED_4K, WALK_COMPLETED_2M_4M, WALK_COMPLETED;
            statistics::Scalar WALK_COMPLETED_1G, unclassifiedCompleted;
            statistics::Scalar faultCompleted;
            statistics::Scalar WALK_ACTIVE, WALK_PENDING;
            statistics::Scalar COALESCED_REQUESTS;
        } itlbStats;
        struct DtlbWalkStats : statistics::Group
        {
            DtlbWalkStats(Walker *owner, const char *name, BaseMMU::Mode mode);
            void preDumpStats() override;
            void resetStats() override;
            Walker *owner;
            statistics::Scalar WALK_COMPLETED, WALK_COMPLETED_4K;
            statistics::Scalar WALK_COMPLETED_2M_4M, WALK_COMPLETED_1G;
            statistics::Scalar unclassifiedCompleted;
            statistics::Scalar faultCompleted;
            statistics::Scalar userCompleted, kernelCompleted;
            statistics::Scalar faultRechecks, dirtyCompleted, entryChecks;
            statistics::Scalar WALK_ACTIVE, WALK_PENDING;
            statistics::Scalar WALK_PENDING_GE_2, WALK_PENDING_GE_3;
            statistics::Scalar WALK_PENDING_GE_4, WALK_PENDING_GE_5;
            statistics::Scalar pteReadCycles, responseDelayCycles;
            statistics::Scalar slotReleaseCycles;
            void account(unsigned active, uint64_t elapsed);
            statistics::Scalar COALESCED_REQUESTS;
            statistics::Scalar oppositeModeJoins, oppositeModeResponses;
            statistics::Scalar oppositeModeQueued, oppositeModeSameCycle;
            statistics::Scalar unrequestedLoadFills;
            statistics::Scalar leadersQueued, leadersStarted, queueCyclesToStart;
            statistics::Value queuedLeaders, activeLeaders;
            statistics::Scalar pteReadResponses;
            statistics::Scalar pteReadRequests;
            statistics::Scalar cancelledQueued, cancelledStarted;
            statistics::Scalar sharedFaultRequests;
        } dtlbLoadStats, dtlbStoreStats;
        struct DtlbLoadWalkOutcomeStats : statistics::Group
        {
            explicit DtlbLoadWalkOutcomeStats(Walker *owner);
            statistics::Scalar faultSquashed, faultNotSquashed;
            statistics::Scalar noFaultSquashed, noFaultNotSquashed;
            statistics::Scalar squashedLeaderWithLiveFollower;
        } dtlbLoadWalkOutcomeStats;
        struct PageTableStats : statistics::Group
        {
            explicit PageTableStats(Walker *parent);
            statistics::Scalar reads, replies, accessedWrites, accessedReplies;
            statistics::Scalar dirtyWrites, dirtyReplies, dirtyReplays;
            statistics::Scalar updateRestarts;
            statistics::Scalar accessedReplays;
        } pageTableStats;
        unsigned activeInstructionWalks = 0;
        uint64_t lastInstructionWalkCycle = 0;
        void accountInstructionWalks();
        unsigned activeDataLoads = 0, activeDataStores = 0;
        bool storeTurn = false;
        void arbitrateDataPair(WalkerState &walk);
        uint64_t lastDataWalkCycle = 0;
        void accountDataWalks();
        unsigned queuedDataWalks(BaseMMU::Mode mode) const;

        // One ordered service point for slot reuse, delayed replies,
        // unaccepted packets, retries and cancellations.
        void queueLeader(WalkerState *walk);
        void requestService(Tick when);
        void serviceWalks();
        void retireWalk(WalkerState *walk);
        EventFunctionWrapper serviceEvent;
        bool recvTimingResp(PacketPtr pkt);
        void queueResponse(PacketPtr pkt, Tick when);
        void consumeResponses();
        void recvReqRetry();
        bool sendTiming(WalkerState * sendingState, PacketPtr pkt);

      public:

        void startDirty(ThreadContext *tc,
                        const std::shared_ptr<DirtyPageReplay> &owner);
        void confirmFault(ThreadContext *tc, InstSeqNum seq,
                          const std::shared_ptr<PendingDataFault> &owner);
        void beginPrivilegeEntry(bool page_fault);
        Cycles adjacentIssueDelay() const { return adjacentIssueCycles; }

        void setTLB(TLB * _tlb)
        {
            tlb = _tlb;
        }

        using Params = X86PagetableWalkerParams;

        Walker(const Params &params) :
            ClockedObject(params), port(name() + ".port", this),
            funcState(this, NULL, NULL, true),
            pagingStructureCache(params.paging_structure_cache),
            prefixHitLatency(params.prefix_hit_latency),
            prefixReplayWidth(params.prefix_replay_width),
            pteResponseLatency(params.pte_response_latency),
            rootResponseLatency(params.root_response_latency),
            accessedAssistCycles(params.accessed_assist_cycles),
            confirmDataFault(params.confirm_data_fault),
            entryCheckCycles(params.entry_check_cycles),
            pageFaultGuardCycles(params.page_fault_guard_cycles),
            tlb(NULL), sys(params.system),
            requestorId(sys->getRequestorId(this)),
            numSquashable(params.num_squash_per_cycle),
            walkSlots(params.max_active_walks),
            slotReuseLatency(params.slot_reuse_latency),
            adjacentIssueCycles(params.adjacent_issue_cycles),
            adjacentFillCycles(params.adjacent_fill_cycles),
            itlbStats(this),
            dtlbLoadStats(this, "DTLB_LOAD_MISSES", BaseMMU::Read),
            dtlbStoreStats(this, "DTLB_STORE_MISSES", BaseMMU::Write),
            dtlbLoadWalkOutcomeStats(this),
            pageTableStats(this),
            serviceEvent([this]{ serviceWalks(); }, name() + ".service",
                         false, Event::Default_Pri + 2)
        {
            fatal_if(walkSlots.empty(), "Page walker needs an active walk slot");
            fatal_if(pagingStructureCache && !prefixHitLatency,
                     "Prefix-cache service needs a positive latency");
        }
    };

} // namespace X86ISA
} // namespace gem5

#endif // __ARCH_X86_PAGE_TABLE_WALKER_HH__
