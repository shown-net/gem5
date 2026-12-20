/*
 * Copyright (c) 2020-2021,2023 ARM Limited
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
 * Copyright (c) 1999-2008 Mark D. Hill and David A. Wood
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

/*
 * These are the functions that exported to slicc from ruby.
 */

#ifndef __MEM_RUBY_SLICC_INTERFACE_RUBYSLICC_UTIL_HH__
#define __MEM_RUBY_SLICC_INTERFACE_RUBYSLICC_UTIL_HH__

#include <cassert>
#include <climits>

#include "debug/RubyProtocol.hh"
#include "debug/RubySlicc.hh"
#include "mem/packet.hh"
#include "mem/ferrer_coherence_observation.hh"
#include "mem/taotrace_response.hh"
#include "mem/prefetch_lineage_oracle.hh"
#include "mem/perf_cache_native.hh"
#include "mem/llc_fill_audit.hh"
#include "mem/ruby/common/Address.hh"
#include "mem/ruby/common/BoolVec.hh"
#include "mem/ruby/common/MachineID.hh"
#include "mem/ruby/common/DataBlock.hh"
#include "mem/ruby/common/TypeDefines.hh"
#include "mem/ruby/common/WriteMask.hh"
#include "mem/ruby/protocol/RubyAccessRole.hh"
#include "mem/ruby/protocol/RubyRequestType.hh"
#include "mem/ruby/protocol/PrefetchBit.hh"

namespace gem5
{

namespace ruby
{

// Observer-only generation IDs do not participate in protocol decisions.
inline prefetch_lineage::Oracle &prefetchOracle()
{
    return prefetch_lineage::globalOracle();
}
inline Addr prefetchOracleBegin(int core, Addr line)
{
    auto generation = TaoTraceNativeAccessRegistry::retirementObservationActive()
        ? prefetchOracle().begin(core, line) : 0;
    TaoTraceNativeAccessRegistry::retiredPrefetchBegin(generation);
    return generation;
}
inline void prefetchOracleRejectFollower(
    const prefetch_lineage::Follower &follower, unsigned chain,
    TaoTraceParentReject reason)
{
    TaoTraceNativeAccessRegistry::notePrefetchParentRejected(
        follower.context, follower.sequence, chain,
        uint8_t(reason));
}

inline void prefetchOracleRejectFollowers(
    const std::vector<prefetch_lineage::Follower> &followers,
    unsigned chain, TaoTraceParentReject reason)
{
    for (const auto &follower : followers)
        prefetchOracleRejectFollower(follower, chain, reason);
}

inline void prefetchOracleAttach(Addr id, int core, Addr line, bool valid,
                                 int context, Addr seq, Addr attempt)
{
    if (!(id && valid && context >= 0 && attempt)) return;
    prefetch_lineage::Follower previous;
    const auto join = prefetchOracle().attachDiagnosed(
        id, core, line, uint32_t(context), seq, attempt, previous);
    if (join != prefetch_lineage::Join::Ambiguous) return;
    // Conflicting identity or bounded-storage overflow rejects the complete
    // generation. Distinct followers remain individually linked facts.
    const prefetch_lineage::Follower current{
        uint32_t(context), uint64_t(seq), uint64_t(attempt)};
    for (unsigned chain = 0; chain < 2; ++chain) {
        prefetchOracleRejectFollower(current, chain,
            TaoTraceParentReject::Uniqueness);
        prefetchOracleRejectFollowers(
            prefetchOracle().followersOf(id, core, line), chain,
            TaoTraceParentReject::Uniqueness);
    }
}
inline void prefetchOracleLookup(Addr id, MachineID origin, Addr line,
                                 PrefetchBit prefetch, int outcome)
{
    if (!id || origin.type != MachineType_L1Cache ||
        prefetch != PrefetchBit_Yes)
        return;
    TaoTraceNativeAccessRegistry::retiredPrefetchLookup(id, unsigned(outcome));
    const auto edge = prefetchOracle().lookupDiagnosed(
        id, origin.num, line, outcome);
    if (edge != prefetch_lineage::Edge::Ambiguous) return;
    const auto followers = prefetchOracle().followersOf(
        id, origin.num, line);
    for (unsigned chain = 0; chain < 2; ++chain)
        prefetchOracleRejectFollowers(followers, chain,
            TaoTraceParentReject::Uniqueness);
}
inline void prefetchOracleInvalidate(Addr id, int core, Addr line)
{
    if (id) prefetchOracle().invalidate(id, core, line);
}
inline void prefetchOracleResponse(Addr id, int core, Addr line,
                                   MachineID sender, int response_kind)
{
    if (!id) return;
    int kind = 0, sender_id = -1;
    if (sender.type == MachineType_L2Cache) {
        kind = 1;
        sender_id = sender.num;
    } else if (sender.type == MachineType_L1Cache && sender.num != core) {
        kind = 2;
        sender_id = sender.num;
    }
    const auto edge = prefetchOracle().responseDiagnosed(
        id, core, line, kind, sender_id, response_kind);
    if (edge != prefetch_lineage::Edge::Ambiguous) return;
    const auto followers = prefetchOracle().followersOf(id, core, line);
    for (unsigned chain = 0; chain < 2; ++chain)
        prefetchOracleRejectFollowers(followers, chain,
            TaoTraceParentReject::Uniqueness);
}
template <unsigned Chain>
inline void
prefetchOracleFinishChain(Addr id, int core, Addr line)
{
    if (!id) return;
    auto diagnosis = prefetchOracle().finishDiagnosed(id, core, line);
    TaoTraceNativeAccessRegistry::retiredPrefetchFinish(id);
    static_assert(Chain == 0 || Chain == 1, "chain must be 0 (G0) or 1 (G1)");
    for (const auto &w : diagnosis.witnesses) {
        if constexpr (Chain == 1) {
            TaoTraceNativeAccessRegistry::noteL2PrefetchParentLlc(
                w.context, w.sequence, w.attempt,
                unsigned(w.llc_outcome), w.response_sender_kind,
                w.response_sender_id, w.response_kind);
        } else {
            TaoTraceNativeAccessRegistry::noteL1PrefetchParentLlc(
                w.context, w.sequence, w.attempt,
                unsigned(w.llc_outcome), w.response_sender_kind,
                w.response_sender_id, w.response_kind);
        }
    }
    if (diagnosis.responseAmbiguous) {
        // Legacy witness contract still reports the zeroed witness; the
        // estimated rule must reject it as a uniqueness failure.
        prefetchOracleRejectFollowers(diagnosis.followers, Chain,
            TaoTraceParentReject::Uniqueness);
    }
    TaoTraceParentReject reason = TaoTraceParentReject::None;
    if (diagnosis.reject == prefetch_lineage::Reject::StaleInvalidated)
        reason = TaoTraceParentReject::StaleInvalidated;
    else if (diagnosis.reject == prefetch_lineage::Reject::Uniqueness)
        reason = TaoTraceParentReject::Uniqueness;
    if (reason != TaoTraceParentReject::None)
        prefetchOracleRejectFollowers(diagnosis.followers, Chain, reason);
}
inline void prefetchOracleFinish(Addr id, int core, Addr line)
{
    prefetchOracleFinishChain<1>(id, core, line);
}
// L1D (L0 controller) begun generation; its witness population is kept
// independent of the private-L2-begun chain.  Called from the L0 TBE
// deallocation so the late demand attach at L0 can never race an L1 finish.
inline void prefetchOracleFinishL1Parent(Addr id, int core, Addr line)
{
    prefetchOracleFinishChain<0>(id, core, line);
}

// Actual LLC response/eviction only; no functional trace labels are read.
inline void
llcFillAuditComplete(Addr address, RubyAccessRole role, MachineID origin,
                     bool valid, int context, Addr sequence)
{
    llc_fill_audit::observer().fill(address, static_cast<int>(role),
        origin.type == MachineType_L1Cache ? origin.num : -1,
        valid, context, sequence, uint64_t(curTick()));
}
inline void llcFillAuditEvict(Addr address) {
    llc_fill_audit::observer().evict(address,uint64_t(curTick()));
}

// Physical controller facts, independent of TraceValid and retirement joins.
inline void retiredL1Resident(Addr transaction)
{
    TaoTraceNativeAccessRegistry::retiredLookup(transaction, 0, 0);
}
inline void retiredAliasUnclassified(RequestPtr req, int category)
{
    TaoTraceNativeAccessRegistry::retiredAliasUnclassified(req, unsigned(category));
}
inline Addr retiredPrepareBegin(int core, Addr line, bool pending_fill)
{ return TaoTraceNativeAccessRegistry::retiredPrepareBegin(core,line,pending_fill); }
inline void retiredPrepareFollow(RequestPtr req, int core, Addr line)
{ TaoTraceNativeAccessRegistry::retiredPrepareFollow(req,core,line); }
inline void retiredPrepareData(Addr generation)
{ TaoTraceNativeAccessRegistry::retiredPrepareData(generation); }
inline void retiredPrepareClose(Addr generation)
{ TaoTraceNativeAccessRegistry::retiredPrepareClose(generation); }
inline void retiredPrepareInvalidate(int core, Addr line, int reason)
{ TaoTraceNativeAccessRegistry::retiredPrepareInvalidate(core,line,unsigned(reason)); }
inline void retiredPrepareLeader(Addr id, Addr generation)
{ TaoTraceNativeAccessRegistry::retiredMarkPrepareLeader(id,generation); }

inline void
perfCacheNativeLookup(Addr transaction, int origin, PrefetchBit prefetch,
                      int level, int outcome)
{
    TaoTraceNativeAccessRegistry::retiredLookup(transaction, unsigned(level),
                                            unsigned(outcome));
    auto &observer = perf_cache_native::observer();
    if (transaction) {
        observer.lookup(transaction,unsigned(level),
            perf_cache_native::Outcome(outcome),uint64_t(curTick()),origin);
    } else {
        auto kind=perf_cache_native::Kind::Unknown;
        if(prefetch==PrefetchBit_Yes) kind=perf_cache_native::Kind::HardwarePrefetch;
        else if(prefetch==PrefetchBit_L1_HW) kind=perf_cache_native::Kind::HardwarePrefetchL1;
        else if(prefetch==PrefetchBit_L2_HW) kind=perf_cache_native::Kind::HardwarePrefetchL2;
        observer.unidentifiedLookup(origin, kind, unsigned(level),
            perf_cache_native::Outcome(outcome),uint64_t(curTick()));
    }
}
inline void retiredServiceRetain(Addr id)
{
    TaoTraceNativeAccessRegistry::retiredRetain(id);
}
inline void retiredServiceRelease(Addr id)
{
    TaoTraceNativeAccessRegistry::retiredRelease(id);
}
inline void retiredServiceFollow(Addr id, Addr parent)
{
    TaoTraceNativeAccessRegistry::retiredFollow(id, parent);
}
inline void retiredPrefetchFollow(Addr id, Addr generation)
{
    TaoTraceNativeAccessRegistry::retiredPrefetchFollow(id, generation);
}
inline void retiredAliasAdmission(RequestPtr req, int outcome, bool rmw)
{
    if (rmw) TaoTraceNativeAccessRegistry::retiredAliasRmwAdmission(req, unsigned(outcome));
    else TaoTraceNativeAccessRegistry::retiredAliasAdmission(req, unsigned(outcome));
}
inline void
perfCacheNativeLookupFromRequestor(Addr transaction, MachineID origin,
                                   PrefetchBit prefetch, int level, int outcome)
{
    // MESI_Three_Level private L2 controllers are MachineType_L1Cache.
    // Other origins remain unqualified rather than being assigned to a core.
    if (origin.type != MachineType_L1Cache) {
        perf_cache_native::observer().unassignedOrigin();
        return;
    }
    perfCacheNativeLookup(transaction,origin.num,prefetch,level,outcome);
}
inline void
perfCacheNativeWriteback(int origin, int level, bool dirty)
{
    perf_cache_native::observer().writebackAt(
        origin,unsigned(level),dirty,uint64_t(curTick()));
}
// LLC slice evictions carry no core requestor in the trigger transition.
inline void
perfCacheNativeWritebackGlobal(int level, bool dirty)
{
    perf_cache_native::observer().globalWriteback(unsigned(level),dirty);
}
inline void
perfCacheNativeInvalidation(int origin, int level)
{
    perf_cache_native::observer().invalidation(
        origin,unsigned(level),uint64_t(curTick()));
}

inline void
taotraceCacheOutcomeByIdentity(bool valid, int context_id, Addr seq_num,
                               int level, int outcome)
{
    if (!valid || context_id < 0 ||
        level < 0 || level >= int(TaoTraceNativeHierarchyFacts::Levels) ||
        outcome < int(TaoTraceNativeCacheOutcome::Hit) ||
        outcome > int(TaoTraceNativeCacheOutcome::RemoteSupply)) {
        return;
    }
    TaoTraceNativeAccessRegistry::noteHierarchy(
        uint32_t(context_id), uint64_t(seq_num), unsigned(level),
        TaoTraceNativeCacheOutcome(outcome));
}

inline void
taotraceAttemptCacheOutcome(bool valid, int context_id, Addr seq_num,
                           Addr attempt, int level, int outcome)
{
    if (!valid || context_id < 0 || level < 0 || level >= 3 ||
        outcome < 0 || outcome > 4) return;
    TaoTraceNativeAccessRegistry::noteAttemptHierarchy(
        uint32_t(context_id), uint64_t(seq_num), uint64_t(attempt),
        unsigned(level), TaoTraceNativeCacheOutcome(outcome));
}

inline void
taotraceLatePrefetchByIdentity(bool valid, int context_id, Addr seq_num, int level)
{
    if (!valid || context_id < 0 || level < 0 ||
        level >= int(TaoTraceNativeHierarchyFacts::Levels)) return;
    TaoTraceNativeAccessRegistry::noteLatePrefetch(
        uint32_t(context_id), uint64_t(seq_num), unsigned(level));
}

inline void
nativeCacheOutcome(const RequestPtr &req, bool valid, int context_id,
                   Addr seq_num, int level, int outcome)
{
    if (level < 0 || level >= int(TaoTraceNativeHierarchyFacts::Levels) ||
        outcome < int(TaoTraceNativeCacheOutcome::Hit) ||
        outcome > int(TaoTraceNativeCacheOutcome::RemoteSupply))
        return;
    if (req) {
        TaoTraceNativeAccessRegistry::noteHierarchy(
            req, unsigned(level), TaoTraceNativeCacheOutcome(outcome));
    } else {
        taotraceCacheOutcomeByIdentity(valid, context_id, seq_num, level,
                                      outcome);
    }
}

inline void
ferrerForwardStart(const RequestPtr &req, bool exclusive)
{
    if (!req) return;
    if (!exclusive) {
        const auto ext = req->getExtension<TaoTraceRubyResponseExtension>();
        if (ext && !ext->forwardTick) ext->forwardTick = curTick();
    }
    if (const auto phase = req->getExtension<FerrerCoherenceObservation>())
        phase->beginForward(exclusive ? FerrerCoherenceObservation::ForwardGetX :
                                       FerrerCoherenceObservation::ForwardGetS);
}

inline void
ferrerForwardEnd(const RequestPtr &req)
{
    if (!req) return;
    if (const auto phase = req->getExtension<FerrerCoherenceObservation>())
        phase->endForward();
}

inline void
ferrerInvalidationsStart(const RequestPtr &req, int count)
{
    if (!req || count <= 0) return;
    if (const auto phase = req->getExtension<FerrerCoherenceObservation>())
        phase->beginInvalidations(unsigned(count));
}

// A recycled request can revisit the lookup while waiting for cache space.
// Record the first confirmed L1I miss on the original request exactly once.
inline void
nativeInstructionMiss(const RequestPtr &req)
{
    if (!req) return;
    const auto facts = req->getExtension<TaoTraceRubyResponseExtension>();
    if (!facts || !facts->hasL1MissTick)
        TaoTraceNativeAccessRegistry::noteHierarchy(
            req, 0, TaoTraceNativeCacheOutcome::TagMiss);
}

inline void
taotraceUniqueFillByIdentity(bool valid, int context_id, Addr seq_num)
{
    if (!valid || context_id < 0) return;
    TaoTraceNativeAccessRegistry::noteUniqueFill(
        uint32_t(context_id), uint64_t(seq_num));
}

inline void
taotraceRubyMemoryFetchByIdentity(bool valid, int context_id, Addr seq_num)
{
    if (!valid || context_id < 0) return;
    TaoTraceNativeAccessRegistry::noteRubyMemoryFetch(
        uint32_t(context_id), uint64_t(seq_num));
}

inline Cycles zero_time() { return Cycles(0); }

inline Cycles intToCycles(int c) { return Cycles(c); }

inline int
cyclesToInt(Cycles c)
{
    return (int)c;
}

inline Tick intToTick(int c) { return c; }

inline NodeID
intToID(int nodenum)
{
    NodeID id = nodenum;
    return id;
}

inline int
IDToInt(NodeID id)
{
    int nodenum = id;
    return nodenum;
}

inline int
addressToInt(Addr addr)
{
    assert(!(addr & 0xffffffff00000000));
    return addr;
}

inline Addr
intToAddress(int addr)
{
    assert(!(addr & 0xffffffff00000000));
    return addr;
}

inline int
mod(int val, int mod)
{
    return val % mod;
}

inline int max_tokens()
{
  return 1024;
}

inline bool
isWriteRequest(RubyRequestType type)
{
    if ((type == RubyRequestType_ST) ||
        (type == RubyRequestType_ATOMIC) ||
        (type == RubyRequestType_RMW_Read) ||
        (type == RubyRequestType_RMW_Write) ||
        (type == RubyRequestType_Store_Conditional) ||
        (type == RubyRequestType_Locked_RMW_Read) ||
        (type == RubyRequestType_Locked_RMW_Write) ||
        (type == RubyRequestType_STREAM_WRITE) ||
        (type == RubyRequestType_FLUSH)) {
            return true;
    } else {
            return false;
    }
}

inline bool
isDataReadRequest(RubyRequestType type)
{
    if ((type == RubyRequestType_LD) ||
        (type == RubyRequestType_Load_Linked)) {
            return true;
    } else {
            return false;
    }
}

inline bool
isReadRequest(RubyRequestType type)
{
    if (isDataReadRequest(type) ||
        (type == RubyRequestType_IFETCH)) {
            return true;
    } else {
            return false;
    }
}

inline bool
isHtmCmdRequest(RubyRequestType type)
{
    if ((type == RubyRequestType_HTM_Start)  ||
        (type == RubyRequestType_HTM_Commit) ||
        (type == RubyRequestType_HTM_Cancel) ||
        (type == RubyRequestType_HTM_Abort)) {
            return true;
    } else {
            return false;
    }
}

inline bool
isTlbiCmdRequest(RubyRequestType type)
{
    if ((type == RubyRequestType_TLBI)  ||
        (type == RubyRequestType_TLBI_SYNC) ||
        (type == RubyRequestType_TLBI_EXT_SYNC) ||
        (type == RubyRequestType_TLBI_EXT_SYNC_COMP)) {
            return true;
    } else {
            return false;
    }
}

inline RubyRequestType
htmCmdToRubyRequestType(const Packet *pkt)
{
    if (pkt->req->isHTMStart()) {
        return RubyRequestType_HTM_Start;
    } else if (pkt->req->isHTMCommit()) {
        return RubyRequestType_HTM_Commit;
    } else if (pkt->req->isHTMCancel()) {
        return RubyRequestType_HTM_Cancel;
    } else if (pkt->req->isHTMAbort()) {
        return RubyRequestType_HTM_Abort;
    }
    else {
        panic("invalid ruby packet type\n");
    }
}

inline RubyRequestType
tlbiCmdToRubyRequestType(const Packet *pkt)
{
    if (pkt->req->isTlbi()) {
        return RubyRequestType_TLBI;
    } else if (pkt->req->isTlbiSync()) {
        return RubyRequestType_TLBI_SYNC;
    } else if (pkt->req->isTlbiExtSync()) {
        return RubyRequestType_TLBI_EXT_SYNC;
    } else if (pkt->req->isTlbiExtSyncComp()) {
        return RubyRequestType_TLBI_EXT_SYNC_COMP;
    } else {
        panic("invalid ruby packet type\n");
    }
}

inline int
addressOffset(Addr addr, Addr base)
{
    assert(addr >= base);
    Addr offset = addr - base;
    // sanity checks if fits in an int
    assert(offset < INT_MAX);
    return offset;
}

/**
 * This function accepts an address, a data block and a packet. If the address
 * range for the data block contains the address which the packet needs to
 * read, then the data from the data block is written to the packet. True is
 * returned if the data block was read, otherwise false is returned.
 *
 * This is used during a functional access "search the world" operation. The
 * functional access looks in every place that might hold a valid data block
 * and, if it finds one, checks to see if it is holding the address the access
 * is searching for. During the access check, the WriteMask could be in any
 * state, including empty.
 */
inline bool
testAndRead(Addr addr, DataBlock& blk, Packet *pkt)
{
    int block_size_bits = floorLog2(blk.getBlockSize());
    Addr pktLineAddr = makeLineAddress(pkt->getAddr(), block_size_bits);
    Addr lineAddr = makeLineAddress(addr, block_size_bits);

    if (pktLineAddr == lineAddr) {
        uint8_t *data = pkt->getPtr<uint8_t>();
        unsigned int size_in_bytes = pkt->getSize();
        unsigned startByte = pkt->getAddr() - lineAddr;

        for (unsigned i = 0; i < size_in_bytes; ++i) {
            data[i] = blk.getByte(i + startByte);
        }
        return true;
    }
    return false;
}

/**
 * This function accepts an address, a data block, a write mask and a packet.
 * If the valid address range for the data block contains the address which
 * the packet needs to read, then the data from the data block is written to
 * the packet. True is returned if any part of the data block was read,
 * otherwise false is returned.
 */
inline bool
testAndReadMask(Addr addr, DataBlock& blk, WriteMask& mask, Packet *pkt)
{
    assert(blk.getBlockSize() == mask.getBlockSize());
    int block_size_bits = floorLog2(blk.getBlockSize());
    Addr pktLineAddr = makeLineAddress(pkt->getAddr(), block_size_bits);
    Addr lineAddr = makeLineAddress(addr, block_size_bits);

    if (pktLineAddr == lineAddr) {
        uint8_t *data = pkt->getPtr<uint8_t>();
        unsigned int size_in_bytes = pkt->getSize();
        unsigned startByte = pkt->getAddr() - lineAddr;
        bool was_read = false;

        for (unsigned i = 0; i < size_in_bytes; ++i) {
            if (mask.test(i + startByte)) {
                was_read = true;
                data[i] = blk.getByte(i + startByte);
            }
        }
        return was_read;
    }
    return false;
}

/**
 * This function accepts an address, a data block and a packet. If the address
 * range for the data block contains the address which the packet needs to
 * write, then the data from the packet is written to the data block. True is
 * returned if the data block was written, otherwise false is returned.
 */
inline bool
testAndWrite(Addr addr, DataBlock& blk, Packet *pkt)
{
    int block_size_bits = floorLog2(blk.getBlockSize());
    Addr pktLineAddr = makeLineAddress(pkt->getAddr(), block_size_bits);
    Addr lineAddr = makeLineAddress(addr, block_size_bits);

    if (pktLineAddr == lineAddr) {
        const uint8_t *data = pkt->getConstPtr<uint8_t>();
        unsigned int size_in_bytes = pkt->getSize();
        unsigned startByte = pkt->getAddr() - lineAddr;

        for (unsigned i = 0; i < size_in_bytes; ++i) {
            blk.setByte(i + startByte, data[i]);
        }
        return true;
    }
    return false;
}

inline int
countBoolVec(BoolVec bVec)
{
    int count = 0;
    for (const bool e: bVec) {
        if (e) {
            count++;
        }
    }
    return count;
}

inline RequestorID
getRequestorID(RequestPtr req)
{
    return req->requestorId();
}

} // namespace ruby
} // namespace gem5

#endif //__MEM_RUBY_SLICC_INTERFACE_RUBYSLICC_UTIL_HH__
