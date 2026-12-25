/*
 * Copyright (c) 2011-2012, 2014, 2018-2019, 2021 ARM Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
 * All rights reserved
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
 * Copyright (c) 2004-2006 The Regents of The University of Michigan
 * All rights reserved.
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

#ifndef __CPU_O3_LSQ_HH__
#define __CPU_O3_LSQ_HH__

#include <cassert>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <vector>

#include "arch/generic/mmu.hh"
#include "arch/generic/tlb.hh"
#include "base/flags.hh"
#include "base/sml/memory_progress.hh"
#include "base/sml/service_wait.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/edge_timing.hh"
#include "cpu/o3/physical_byte_coverage.hh"
#include "cpu/utils.hh"
#include "dyn_inst_ptr.hh"
#include "enums/SMTQueuePolicy.hh"
#include "mem/l1_data_access.hh"
#include "mem/port.hh"
#include "mem/taotrace_response.hh"
#include "sim/sim_object.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

class CPU;
class IEW;
class LSQUnit;

/** Memory operation metadata.
 * This class holds the information about a memory operation. It lives
 * from initiateAcc to resource deallocation at commit or squash.
 * LSQRequest objects are owned by the LQ/SQ Entry in the LSQUnit that
 * holds the operation. In addition, the LSQRequest is a TranslationState,
 * therefore, upon squash, there must be a defined ownership transferal
 * in case the LSQ resources are deallocated before the TLB is done using
 * the TranslationState.
 * If that happens, the LSQRequest will be self-owned, and responsible to
 * detect that its services are no longer required and self-destruct.
 *
 * Lifetime of a LSQRequest:
 *                 +--------------------+
 *                 |LSQ creates and owns|
 *                 +--------------------+
 *                           |
 *                 +--------------------+
 *                 | Initate translation|
 *                 +--------------------+
 *                           |
 *                        ___^___
 *                    ___/       \___
 *             ______/   Squashed?   \
 *            |      \___         ___/
 *            |          \___ ___/
 *            |              v
 *            |              |
 *            |    +--------------------+
 *            |    |  Translation done  |
 *            |    +--------------------+
 *            |              |
 *            |    +--------------------+
 *            |    |     Send packet    |<------+
 *            |    +--------------------+       |
 *            |              |                  |
 *            |           ___^___               |
 *            |       ___/       \___           |
 *            |  ____/   Squashed?   \          |
 *            | |    \___         ___/          |
 *            | |        \___ ___/              |
 *            | |            v                  |
 *            | |            |                  |
 *            | |         ___^___               |
 *            | |     ___/       \___           |
 *            | |    /     Done?     \__________|
 *            | |    \___         ___/
 *            | |        \___ ___/
 *            | |            v
 *            | |            |
 *            | |  +--------------------+
 *            | |  |    Manage stuff    |
 *            | |  |   Free resources   |
 *            | |  +--------------------+
 *            | |
 *            | |  +--------------------+
 *            | |  |    self owned      |
 *            | +->|  on recvTimingResp |
 *            |    |   free resources   |
 *            |    +--------------------+
 *            |
 *            |   +----------------------+
 *            |   |  self owned (Trans)  |
 *            +-->| on TranslationFinish |
 *                |    free resources    |
 *                +----------------------+
 *
 *
 */
class LSQRequest : public BaseMMU::Translation, public Packet::SenderState
{
    friend class LSQ;
    friend class LSQUnit;
    std::optional<unsigned> demandPosition;
    bool queuedForRead = false;
    bool blocksStorePrepare = false;
    Tick walkCompleted = MaxTick;
    // First legal cache offer and earliest cache result, respectively.
    // Neither delays a store-to-load forward.
    Tick readEligible = 0;
    Tick addressMatchReady = 0;
  protected:
    typedef uint8_t FlagsStorage;
    typedef Flags<FlagsStorage> FlagsType;

    enum Flag : FlagsStorage
    {
        IsLoad = 0x01,
        /** True if this request needs to writeBack to register.
         * Will be set in case of load or a store/atomic
         * that writes registers (SC)
         */
        WriteBackToRegister = 0x02,
        IsSplit = 0x04,
        IsAtomic = 0x08,
        WritebackPending = 0x10
    };
    FlagsType flags;
    sml::MemoryProgress progress;
    sml::PacketProgress packets;
    std::optional<sml::ServiceWait> splitReservation;

    uint32_t numInTranslationFragments = 0;

    void markDelayed() override;
    void beginTranslation();
    bool finishTranslationFragment();
    void sendFragmentToTranslation(RequestPtr fragment);

  public:
    LSQUnit &_port;
    const DynInstPtr _inst;
    PacketDataPtr _data;
    uint64_t *_res;
    const Addr _addr;
    const uint32_t _size;
    const Request::Flags _flags;
    AtomicOpFunctorPtr _amo_op;
    bool _hasStaleTranslation;

  protected:
    LSQRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad,
               const Addr &addr, const uint32_t &size,
               const Request::Flags &flags_, PacketDataPtr data = nullptr,
               uint64_t *res = nullptr, AtomicOpFunctorPtr amo_op = nullptr,
               bool stale_translation = false);

    bool
    isLoad() const
    { return flags.isSet(Flag::IsLoad); }

    bool
    isAtomic() const
    { return flags.isSet(Flag::IsAtomic); }

    /** Install the request in the LQ/SQ. */
    void install();

    bool squashed() const override;

    /** Release the LSQRequest.
     * Notify the sender state that the request it points to is not valid
     * anymore. Understand if the request is orphan (self-managed) and if
     * so, mark it as freed, else destroy it, as this means
     * the end of its life cycle.
     * An LSQRequest is orphan when its resources are released
     * but there is any in-flight translation request to the TLB or access
     * request to the memory.
     */
    void releaseSplitResource();
    void release();
    void finishDetached();

    // An entirely disabled fragment makes no translation or packet.
    RequestPtr makeFragment(Addr addr, const std::vector<bool> &enable);
    using OwnedPacket = std::unique_ptr<Packet>;
    virtual std::span<const OwnedPacket> builtPackets() const = 0;

    /** Destructor.
     * The LSQRequest owns the request. If the packet has already been
     * sent, the sender state will be deleted upon receiving the reply.
     */
    virtual ~LSQRequest();

  public:
    /** Convenience getters/setters. */
    /** @{ */
    /** Set up Context numbers. */
    void
    setContext(const ContextID &context_id)
    { req()->setContext(context_id); }

    const DynInstPtr &
    instruction()
    { return _inst; }

    bool
    hasStaleTranslation() const
    { return _hasStaleTranslation; }

    // Require complete translation for the physical byte coverage.
    bool physicalLineMasks(PhysicalLineCoverage::Lines &lines) const;

    virtual void markAsStaleTranslation();

    /** Set up virtual request.
     * For a previously allocated Request objects.
     */
    void
    setVirt(Addr vaddr, unsigned size, Request::Flags flags_,
            RequestorID requestor_id, Addr pc)
    { req()->setVirt(vaddr, size, flags_, requestor_id, pc); }

    ContextID contextId() const;

    // Physical fragments are fixed before any translation callback.
    // Their size can differ from both line count and packet count.
    virtual std::span<const RequestPtr> fragments() const = 0;

    // The trace producer probes split accesses by index and handles
    // an absent fragment as incomplete evidence, even in gem5.fast.
    const RequestPtr &
    req(size_t index = 0) const
    {
        const auto parts = fragments();
        if (index >= parts.size())
            throw std::out_of_range("Missing LSQ fragment");
        return parts[index];
    }

    Addr getVaddr(size_t index = 0) const { return req(index)->getVaddr(); }
    virtual void initiateTranslation(const std::vector<bool> &enable) = 0;

    PacketPtr
    packet(size_t index = 0) const
    {
        const auto built = builtPackets();
        if (index >= built.size())
            throw std::out_of_range("Missing LSQ packet");
        return built[index].get();
    }
    bool hasBuiltPackets() const { return !builtPackets().empty(); }

    virtual PacketPtr mainPacket() = 0;
    virtual const RequestPtr &mainReq() const = 0;

    void
    noteNativeIssuanceClosed()
    {
        if (!fragments().empty())
            TaoTraceNativeAccessRegistry::noteIssuanceClosed(mainReq());
    }

    void
    noteNativeTerminal(TaoTraceNativeTerminalReason reason)
    {
        if (!fragments().empty()) {
            TaoTraceNativeAccessRegistry::noteIssuanceClosed(mainReq());
            TaoTraceNativeAccessRegistry::noteTerminal(mainReq(), reason);
        }
    }

    /**
     * Test if there is any in-flight translation or mem access request
     */
    bool
    isAnyOutstandingRequest() const
    {
        return numInTranslationFragments > 0 || outstandingPackets() > 0 ||
               flags.isSet(Flag::WritebackPending);
    }

    /**
     * Test if the LSQRequest has been released, i.e. self-owned.
     * An LSQRequest manages itself when the resources on the LSQ are freed
     * but the translation is still going on and the LSQEntry was freed.
     */
    bool isReleased() const { return progress.detached(); }

    bool
    isSplit() const
    { return flags.isSet(Flag::IsSplit); }

    bool waitingForSplitResource() const
    {
        return splitReservation && splitReservation->contending();
    }

    bool
    needWBToRegister() const
    { return flags.isSet(Flag::WriteBackToRegister); }
    /** @} */
    virtual bool recvTimingResp(PacketPtr pkt) = 0;
    void sendPacketToCache();
    virtual void buildPackets() = 0;

    /**
     * Memory mapped IPR accesses
     */
    virtual Cycles handleLocalAccess(gem5::ThreadContext *thread,
                                     PacketPtr pkt) = 0;

    /**
     * Test if the request accesses a particular cache line.
     */
    virtual bool isCacheBlockHit(Addr blockAddr, Addr cacheBlockMask) = 0;

    bool isComplete() const { return progress.returned(); }

    uint32_t outstandingPackets() const { return packets.outstanding(); }
    bool hasReturnedData() const { return isComplete() || packets.hasReply(); }

    bool isTranslationComplete() const
    {
        return progress.started() && !progress.translating() && !isReleased();
    }

    bool isSent() const { return progress.issued(); }
    bool retrying() const { return progress.retrying(); }
    virtual bool isPartialFault() const { return false; }
    bool isMemAccessRequired() const { return progress.maySend(); }

    // A snoop prevents further sends. Previously accepted packets retain
    // their return path. DynInst owns the precise ReExec fault.
    void
    invalidate()
    {
        if (progress.maySend())
            progress.fault();
    }

    /**
     * The LSQ entry is cleared
     */
    void
    freeLSQEntry()
    { release(); }

    /**
     * The request is discarded (e.g. partial store-load forwarding)
     */
    void
    discard()
    { release(); }

    void
    packetReplied()
    {
        packets.finishResponse();
        if (isReleased())
            finishDetached();
    }

    void
    writebackScheduled()
    {
        assert(!flags.isSet(Flag::WritebackPending));
        flags.set(Flag::WritebackPending);
    }

    void
    writebackDone()
    {
        flags.clear(Flag::WritebackPending);
        if (isReleased())
            finishDetached();
    }

    void completeLocalAccess();

    virtual std::string
    name() const
    { return "LSQRequest"; }
};

class SingleDataRequest : public LSQRequest
{
  protected:
    RequestPtr fragment;
    OwnedPacket outgoing;
    std::span<const OwnedPacket> builtPackets() const override
    { return {&outgoing, outgoing ? 1u : 0u}; }

  public:
    std::span<const RequestPtr> fragments() const override
    { return {&fragment, fragment ? 1u : 0u}; }
    const RequestPtr &mainReq() const override { return fragment; }
    PacketPtr mainPacket() override { return outgoing.get(); }

    SingleDataRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad,
                      const Addr &addr, const uint32_t &size,
                      const Request::Flags &flags_,
                      PacketDataPtr data = nullptr, uint64_t *res = nullptr,
                      AtomicOpFunctorPtr amo_op = nullptr)
        : LSQRequest(port, inst, isLoad, addr, size, flags_, data, res,
                     std::move(amo_op))
    {}

    void initiateTranslation(const std::vector<bool> &enable) override;
    virtual void finish(const Fault &fault, const RequestPtr &req,
                        gem5::ThreadContext *tc, BaseMMU::Mode mode);
    virtual bool recvTimingResp(PacketPtr pkt);
    virtual void buildPackets();
    virtual Cycles handleLocalAccess(gem5::ThreadContext *thread,
                                     PacketPtr pkt);
    virtual bool isCacheBlockHit(Addr blockAddr, Addr cacheBlockMask);
    virtual std::string
    name() const
    { return "SingleDataRequest"; }
};

// This class extends SingleDataRequest for the purpose
// of allowing special requests (eg Hardware transactional memory, TLB
// shootdowns) to bypass irrelevant system elements like translation &
// squashing.
class UnsquashableDirectRequest : public SingleDataRequest
{
  public:
    UnsquashableDirectRequest(LSQUnit *port, const DynInstPtr &inst,
                              const Request::Flags &flags_);
    void initiateTranslation(const std::vector<bool> &enable) override;
    virtual void markAsStaleTranslation();
    virtual void finish(const Fault &fault, const RequestPtr &req,
                        gem5::ThreadContext *tc, BaseMMU::Mode mode);
    virtual std::string
    name() const
    { return "UnsquashableDirectRequest"; }
};

class SplitDataRequest : public LSQRequest
{
  protected:
    std::vector<RequestPtr> _reqs;
    std::vector<OwnedPacket> _packets;
    std::span<const OwnedPacket> builtPackets() const override
    { return _packets; }

    std::vector<Fault> _fault;
    size_t translatedPrefix = 0;
    RequestPtr _mainReq;
    OwnedPacket _mainPacket;

  public:
    SplitDataRequest(LSQUnit *port, const DynInstPtr &inst, bool isLoad,
                     const Addr &addr, const uint32_t &size,
                     const Request::Flags &flags_,
                     PacketDataPtr data = nullptr, uint64_t *res = nullptr)
        : LSQRequest(port, inst, isLoad, addr, size, flags_, data, res,
                     nullptr)
    { flags.set(Flag::IsSplit); }
    std::span<const RequestPtr> fragments() const override { return _reqs; }
    bool isPartialFault() const override
    {
        return translatedPrefix && translatedPrefix < _reqs.size() &&
               !progress.faulted();
    }
    virtual void finish(const Fault &fault, const RequestPtr &req,
                        gem5::ThreadContext *tc, BaseMMU::Mode mode);
    virtual bool recvTimingResp(PacketPtr pkt);
    void initiateTranslation(const std::vector<bool> &enable) override;
    virtual void buildPackets();

    virtual Cycles handleLocalAccess(gem5::ThreadContext *thread,
                                     PacketPtr pkt);
    virtual bool isCacheBlockHit(Addr blockAddr, Addr cacheBlockMask);

    const RequestPtr &mainReq() const override { return _mainReq; }
    PacketPtr mainPacket() override { return _mainPacket.get(); }
    virtual std::string
    name() const
    { return "SplitDataRequest"; }
};

class LSQ
{
    friend class LSQRequest;
    friend class LSQUnit;

  public:
    struct StoreBufferSenderState : public Packet::SenderState
    {
        StoreBufferSenderState(ThreadID thread, uint64_t entry)
            : threadId(thread), entryId(entry) {}
        ThreadID threadId;
        uint64_t entryId;
    };

    // A cache-only read outlives any squash or reuse of the LQ slot.
    struct AddressWaitSenderState : public Packet::SenderState
    {
        explicit AddressWaitSenderState(ThreadID tid) : threadId(tid) {}
        ThreadID threadId;
    };

    /**
     * DcachePort class for the load/store queue.
     */
    class DcachePort : public RequestPort
    {
      protected:
        /** Pointer to LSQ. */
        LSQ *lsq;
        CPU *cpu;

      public:
        /** Default constructor. */
        DcachePort(LSQ *_lsq, CPU *_cpu);

        struct DcachePortStats : public statistics::Group
        {
            DcachePortStats(CPU *cpu);

            /* Number of recieved responses */
            statistics::Scalar numRecvResp;

            /* Number of recieved response bytes */
            statistics::Scalar numRecvRespBytes;

            /* Average bandwidth of received responses */
            statistics::Formula recvRespAvgBW;

            /* Average pkt size per received response */
            statistics::Formula recvRespAvgSize;

            /* Average rate of received responses per cycle */
            statistics::Formula recvRespAvgRate;

            statistics::Scalar loadCompletionQueued;
            statistics::Scalar loadCompletionDelivered;
            statistics::Scalar loadCompletionCancelled;
            statistics::Value loadCompletionLive;
            statistics::Scalar loadCompletionBeforeSelection;
            statistics::Scalar loadCompletionAfterSelection;
            statistics::Scalar loadCompletionBlockedCycles;
            statistics::Scalar walkReadGrants, walkToGrantCycles;
        } dcachePortStats;

      protected:
        /** Timing version of receive.  Handles writing back and
         * completing the load or store that has returned from
         * memory. */
        virtual bool recvTimingResp(PacketPtr pkt);
        virtual void recvTimingSnoopReq(PacketPtr pkt);

        virtual void
        recvFunctionalSnoop(PacketPtr pkt)
        {
            // @todo: Is there a need for potential invalidation here?
        }

        /** Handles doing a retry of the previous send. */
        virtual void recvReqRetry();

        /**
         * As this CPU requires snooping to maintain the load store queue
         * change the behaviour from the base CPU port.
         *
         * @return true since we have to snoop
         */
        virtual bool
        isSnooping() const
        { return true; }
    };

    LSQ(CPU *cpu_ptr, IEW *iew_ptr, const BaseO3CPUParams &params);
    ~LSQ();

    /** Returns the name of the LSQ. */
    std::string name() const;

    /** Sets the pointer to the list of active threads. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;
    /** Has the LSQ drained? */
    bool isDrained() const;
    /** Takes over execution from another CPU's thread. */
    void takeOverFrom();

    /** Number of entries needed for the given amount of threads.*/
    int entryAmount(ThreadID num_threads);

    /** Open width once, then consume live return and translation tickets. */
    void openPorts();
    void serviceReturns();
    Tick nextService() const;

    Tick nextCompletionDeadline() const;
    void deferTranslation(const DynInstPtr &inst);
    void serviceLoads();
    void beginWait();
    void accountWait(uint64_t cycles);
    InstSeqNum oldestPendingLoad(ThreadID tid) const;

    /** Inserts a load into the LSQ. */
    void insertLoad(const DynInstPtr &load_inst);
    /** Inserts a store into the LSQ. */
    void insertStore(const DynInstPtr &store_inst);
    void insertStoreData(const DynInstPtr &store_inst);
    Fault writeStoreData(const DynInstPtr &inst, uint8_t *data, unsigned size);

    /** Executes a load. */
    Fault executeLoad(const DynInstPtr &inst);

    /** Executes a store. */
    Fault executeStore(const DynInstPtr &inst);

    /**
     * Commits loads up until the given sequence number for a specific thread.
     */
    void commitLoads(InstSeqNum &youngest_inst, ThreadID tid);

    /**
     * Commits stores up until the given sequence number for a specific thread.
     */
    void commitStores(InstSeqNum &youngest_inst, ThreadID tid);

    /**
     * Attempts to write back stores until all cache ports are used or the
     * interface becomes blocked.
     */
    void writebackStores();
    /** Same as above, but only for one thread. */
    void writebackStores(ThreadID tid);

    /**
     * Squash instructions from a thread until the specified sequence number.
     */
    void squash(const InstSeqNum &squashed_num, ThreadID tid);

    /** Returns whether or not there was a memory ordering violation. */
    bool violation();

    /**
     * Returns whether or not there was a memory ordering violation for a
     * specific thread.
     */
    bool violation(ThreadID tid);

    /** Gets the instruction that caused the memory ordering violation. */
    DynInstPtr getMemDepViolator(ThreadID tid);

    /** Returns the head index of the load queue for a specific thread. */
    int getLoadHead(ThreadID tid);

    /** Returns the sequence number of the head of the load queue. */
    InstSeqNum getLoadHeadSeqNum(ThreadID tid);

    /** Returns the head index of the store queue. */
    int getStoreHead(ThreadID tid);

    /** Returns the sequence number of the head of the store queue. */
    InstSeqNum getStoreHeadSeqNum(ThreadID tid);

    /** Returns the number of instructions in all of the queues. */
    int getCount();
    /** Returns the number of instructions in the queues of one thread. */
    int getCount(ThreadID tid);

    /** Returns the total number of loads in the load queue. */
    int numLoads();
    /** Returns the total number of loads for a single thread. */
    int numLoads(ThreadID tid);

    /** Returns the total number of stores in the store queue. */
    int numStores();
    /** Returns the total number of stores for a single thread. */
    int numStores(ThreadID tid);


    // hardware transactional memory

    int numHtmStarts(ThreadID tid) const;
    int numHtmStops(ThreadID tid) const;
    void resetHtmStartsStops(ThreadID tid);
    uint64_t getLatestHtmUid(ThreadID tid) const;
    void setLastRetiredHtmUid(ThreadID tid, uint64_t htmUid);

    /** Returns the number of free load entries. */
    unsigned numFreeLoadEntries();

    /** Returns the number of free store entries. */
    unsigned numFreeStoreEntries();

    /** Returns the number of free entries for a specific thread. */
    unsigned numFreeEntries(ThreadID tid);

    /** Returns the number of free entries in the LQ for a specific thread. */
    unsigned numFreeLoadEntries(ThreadID tid);

    /** Returns the number of free entries in the SQ for a specific thread. */
    unsigned numFreeStoreEntries(ThreadID tid);

    /** Returns if the LSQ is full (either LQ or SQ is full). */
    bool isFull();
    /**
     * Returns if the LSQ is full for a specific thread (either LQ or SQ is
     * full).
     */
    bool isFull(ThreadID tid);

    /** Returns if the LSQ is empty (both LQ and SQ are empty). */
    bool isEmpty() const;
    /** Returns if all of the LQs are empty. */
    bool lqEmpty() const;
    /** Returns if all of the SQs are empty. */
    bool sqEmpty() const;

    /** Returns if any of the LQs are full. */
    bool lqFull();
    /** Returns if the LQ of a given thread is full. */
    bool lqFull(ThreadID tid);

    /** Returns if any of the SQs are full. */
    bool sqFull();
    /** Returns if the SQ of a given thread is full. */
    bool sqFull(ThreadID tid);

    /** Returns whether or not there are any stores to write back to memory. */
    bool hasStoresToWB();

    /** Returns whether or not a specific thread has any stores to write back
     * to memory.
     */
    bool hasStoresToWB(ThreadID tid);
    bool waitForStoreDrain(ThreadID tid, bool fence = false,
                           bool allowBuffered = false);

    bool hasPendingCodeWrite(ThreadID tid, Addr physical_block);
    enum DemandLoadStage : unsigned {
        LoadTranslationStage = 1u << 0,
        LoadAdmissionStage = 1u << 1,
        LoadResponseStage = 1u << 2,
        LoadCompletionStage = 1u << 3,
        LoadStoreAddressWaitStage = 1u << 4,
    };
    unsigned demandLoadStages(ThreadID tid) const;
    bool hasDemandLoadOperandWait(ThreadID tid) const;

    /** Returns the number of stores a specific thread has to write back. */
    int numStoresToWB(ThreadID tid);

    /** Returns if the LSQ will write back to memory this cycle. */
    bool willWB();
    /** Returns if the LSQ of a specific thread will write back to memory this
     * cycle.
     */
    bool willWB(ThreadID tid);

    /** Debugging function to print out all instructions. */
    void dumpInsts() const;
    /** Debugging function to print out instructions from a specific thread. */
    void dumpInsts(ThreadID tid) const;

    /** Executes a read operation, using the load specified at the load
     * index.
     */
    Fault read(LSQRequest* request, ssize_t load_idx);

    /** Executes a store operation, using the store specified at the store
     * index.
     */
    Fault write(LSQRequest* request, uint8_t *data, ssize_t store_idx);

    /** Checks if queues have any marked operations left,
     * and sends the appropriate Sync Completion message if not.
     */
    void checkStaleTranslations();

    /**
     * Retry the previous send that failed.
     */
    void recvReqRetry();

    void completeDataAccess(PacketPtr pkt);
    bool usesLoadCompletion(const DynInstPtr &inst,
                            const RequestPtr &request) const;
    void noteAcceptedLoad(const DynInstPtr &inst, const RequestPtr &request);
    bool acquireSplitLoadResource(LSQRequest *request);
    void releaseSplitLoadResource(LSQRequest *request);
    void cancelSplitLoadWait(LSQRequest *request);
    bool usesSplitLoadResources() const { return splitLoadResourceCapacity != 0; }
    size_t splitLoadResourcesInUse() const { return splitLoadResourceCount; }
    void enqueueLoadCompletion(const DynInstPtr &inst, LSQRequest *request,
                               std::unique_ptr<Packet> forwarded = nullptr,
                               bool response = false,
                               Cycles delay = Cycles(0));
    bool usesSplitLoadAssembly() const { return assemblyBudget.width != 0; }
    void enqueueSplitLoadAssembly(const DynInstPtr &inst, LSQRequest *request,
                                  Cycles delay);
    /**
     * Handles writing back and completing the load or store that has
     * returned from memory.
     *
     * @param pkt Response packet from the memory sub-system
     */
    bool recvTimingResp(PacketPtr pkt);

    void recvTimingSnoopReq(PacketPtr pkt);

    Fault pushRequest(const DynInstPtr& inst, bool isLoad, uint8_t *data,
                      unsigned int size, Addr addr, Request::Flags flags,
                      uint64_t *res, AtomicOpFunctorPtr amo_op,
                      const std::vector<bool>& byte_enable);

    /** The CPU pointer. */
    CPU *cpu;

    /** The IEW stage pointer. */
    IEW *iewStage;

    /** Is D-cache blocked? */
    bool cacheBlocked() const;
    /** Set D-cache blocked status */
    void cacheBlocked(bool v);
    /** Is any store port available to use? */
    bool cachePortAvailable(bool is_load, unsigned bytes = 0);
    /** Another store port is in use */
    void cachePortBusy(bool is_load, unsigned bytes = 0);
    bool addressReadCreditAvailable() const;
    bool loadBankAvailable(Addr addr);
    void noteLoadBank(Addr addr);
    void beginSpeculativeL1Lookup(const RequestPtr &request,
                                  const DynInstPtr &inst, unsigned access_size);
    bool usesSpeculativeL1Lookup();

    RequestPort &getDataPort() { return dcachePort; }

  protected:
    /** D-cache is blocked */
    bool _cacheBlocked;
    /** The number of cache ports available each cycle (stores only). */
    int cacheStorePorts;
    /** The number of used cache ports in this cycle by stores. */
    int usedStorePorts;
    /** The number of cache ports available each cycle (loads only). */
    int cacheLoadPorts;
    /** The number of used cache ports in this cycle by loads. */
    int usedLoadPorts;
    uint64_t widthServiceEpoch = 0;
    // Engineering request limiter for zero-byte ownership hints. These are
    // not STD/data actions and never consume the L1 store data budget.
    L1DataAccessResource *cachedL1DataResource = nullptr;
    std::unique_ptr<L1DataAccessBudget> localL1DataResource;
    L1DataAccessResource *l1DataResource();
    // Charge a stage only after selecting a live record.
    EdgeBudget completionBudget;
    EdgeBudget assemblyBudget;
    const unsigned splitLoadResourceCapacity;
    size_t splitLoadResourceCount = 0;
    void grantSplitLoad(LSQRequest *request);
    void serviceSplitWaiters();
    std::deque<LSQRequest *> splitLoadResourceWaiters;
    // Obligations that no longer have a resident SQ/LQ entry.
    unsigned detachedRequests = 0;
    unsigned detachedStaleRequests = 0;
    void finishDrainCallback();
    struct SplitLoadAssembly {
        DynInstPtr inst;
        LSQRequest *request;
        Cycles delay;
    };
    std::deque<SplitLoadAssembly> splitLoadAssemblies;
    struct LoadCompletion {
        Tick ready;
        InstSeqNum sequence;
        DynInstPtr inst;
        // writebackScheduled() pins the request through delivery or
        // cancellation. Only forwarded data has a separately owned packet.
        LSQRequest *request;
        std::unique_ptr<Packet> forwarded;
    };
    std::deque<LoadCompletion> loadCompletions;

    struct TranslationResult
    {
        DynInstPtr inst;
        uint64_t ticket;
    };
    uint64_t translationOrder = 0;
    std::vector<TranslationResult> translated;
    void translationComplete(const DynInstPtr &inst);

    // Only unsent fragments compete. The packet ledger retains responsibility
    // for every accepted response, even after the LQ entry is released.
    struct LoadOffer
    {
        DynInstPtr inst;
        LSQRequest *request;
    };
    std::vector<LoadOffer> readyLoads, blockedLoads, loadRound;
    void offerLoad(LSQRequest *request);
    void cancelOffer(LSQRequest *request);

    /** If the LSQ is currently waiting for stale translations */
    bool waitingForStaleTranslation;
    /** The ID if the transaction that made translations stale */
    Addr staleTranslationWaitTxnId;

    /** The LSQ policy for SMT mode. */
    SMTQueuePolicy lsqPolicy;

    /** Auxiliary function to calculate per-thread max LSQ allocation limit.
     * Depending on a policy, number of entries and possibly number of threads
     * and threshold, this function calculates how many resources each thread
     * can occupy at most.
     */
    static uint32_t
    maxLSQAllocation(SMTQueuePolicy pol, uint32_t entries,
            uint32_t numThreads, uint32_t SMTThreshold)
    {
        if (pol == SMTQueuePolicy::Dynamic) {
            return entries;
        } else if (pol == SMTQueuePolicy::Partitioned) {
            //@todo:make work if part_amt doesnt divide evenly.
            return entries / numThreads;
        } else if (pol == SMTQueuePolicy::Threshold) {
            //Divide up by threshold amount
            //@todo: Should threads check the max and the total
            //amount of the LSQ
            return SMTThreshold;
        }
        return 0;
    }

    /** List of Active Threads in System. */
    std::list<ThreadID> *activeThreads;

    /** Total Size of LQ Entries. */
    unsigned LQEntries;
    /** Total Size of SQ Entries. */
    unsigned SQEntries;

    /** Max LQ Size - Used to Enforce Sharing Policies. */
    unsigned maxLQEntries;

    /** Max SQ Size - Used to Enforce Sharing Policies. */
    unsigned maxSQEntries;

    /** Data port. */
    DcachePort dcachePort;

    /** The LSQ units for individual threads. */
    std::vector<std::unique_ptr<LSQUnit>> thread;

    /** Number of Threads. */
    ThreadID numThreads;
    const unsigned addressWaitReadCredits;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_LSQ_HH__
