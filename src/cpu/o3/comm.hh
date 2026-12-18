/*
 * Copyright (c) 2011, 2016-2017 ARM Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
 * Copyright (c) 2022-2023 The University of Edinburgh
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

#ifndef __CPU_O3_COMM_HH__
#define __CPU_O3_COMM_HH__

#include <vector>

#include "arch/generic/pcstate.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/limits.hh"
#include "sim/faults.hh"

namespace gem5
{

namespace o3
{

enum class RecoveryCause {
    None, Branch, MemoryOrdering, Snoop, Code, OtherMachine,
    FrontendBranch, UnknownBranch, Microcode
};

/** Struct that defines the information passed from fetch to decode. */
struct FetchStruct
{
    int size;

    DynInstPtr insts[MaxWidth];
    Fault fetchFault;
    InstSeqNum fetchFaultSN;
    bool clearFetchFault;
};

/** One decoded delivery item can refer to several functional members. */
struct DeliveryMemberRef
{
    InstSeqNum sequence = 0;
    unsigned requiredItems = 0;
    InstSeqNum allocationFirst = 0;
    InstSeqNum allocationLast = 0;
};

struct DecodeDelivery
{
    uint64_t itemId = 0;
    ThreadID thread = 0;
    std::vector<DeliveryMemberRef> members;
};

/** Struct that defines the information passed from decode to rename. */
struct DecodeStruct
{
    int size;

    DynInstPtr insts[MaxWidth];
};

/** Struct that defines the information passed from rename to IEW. */
struct RenameStruct
{
    int size;

    DynInstPtr insts[MaxWidth];
};

/** Struct that defines the information passed from IEW to commit. */
struct IEWStruct
{
    int size;

    struct BranchResolution {
        DynInstPtr instruction;
        std::unique_ptr<PCStateBase> target;
        uint64_t predictionVersion;
        bool taken;
    };
    std::vector<BranchResolution> branchResolutions;

    // Completion notifications are not a shared physical writeback port.
    std::vector<DynInstPtr> insts;
    DynInstPtr mispredictInst[MaxThreads];
    Addr mispredPC[MaxThreads];
    InstSeqNum squashedSeqNum[MaxThreads];
    std::unique_ptr<PCStateBase> pc[MaxThreads];

    bool squash[MaxThreads];
    bool branchMispredict[MaxThreads];
    bool branchTaken[MaxThreads];
    bool includeSquashInst[MaxThreads];
    RecoveryCause recoveryCause[MaxThreads]{};

    void clearThread(ThreadID tid);
};

/** Struct that defines all backwards communication. */
struct TimeStruct
{
    struct FetchComm
    {
        bool block;
        InstSeqNum discoveredReturn = 0;
        /** Signals to redirect BAC if something goes wrong. */
        bool squash;
        std::unique_ptr<PCStateBase> nextPC;
    };

    FetchComm fetchInfo[MaxThreads];

    struct BacComm
    {
        InstSeqNum resolvedNoTarget = 0;
        bool holdFetch = false;
        bool holdDecodeOnly = false;
        bool frontendRedirect = false;
        InstSeqNum redirectSequence = 0;
        std::unique_ptr<PCStateBase> redirectTarget;
        DynInstPtr correctionInst;
        std::unique_ptr<PCStateBase> correctionTarget;
        uint64_t correctionVersion = 0;
    };
    BacComm bacInfo[MaxThreads];

    struct DecodeComm
    {
        std::unique_ptr<PCStateBase> nextPC;
        DynInstPtr mispredictInst;
        DynInstPtr squashInst;
        InstSeqNum doneSeqNum = 0;
        Addr mispredPC = 0;
        uint64_t branchAddr = 0;
        unsigned branchCount = 0;
        bool squash = false;
        bool controlMispredict = false;
        bool branchMispredict = false;
        bool branchTaken = false;
    };

    DecodeComm decodeInfo[MaxThreads];

    struct RenameComm
    {
        // Receiver state travels with the existing Rename-to-Fetch delay.
        // It classifies IDQ output; it is not a second resource reservation.
        bool receiverValid = false;
        unsigned receiverCapacity = 0;
        unsigned receiverBlocks = 0;
        unsigned freeSQEntries = 0;
        bool operator==(const RenameComm &) const = default;
    };

    RenameComm renameInfo[MaxThreads];

    struct IewComm
    {
        // Also eventually include skid buffer space.
        unsigned freeIQEntries = 0;
        unsigned freeLQEntries = 0;
        unsigned freeSQEntries = 0;
        unsigned dispatchedToLQ = 0;
        unsigned dispatchedToSQ = 0;

        unsigned iqCount = 0;
        unsigned ldstqCount = 0;

        // Allocation units forwarded by IEW; fused followers cost zero.
        unsigned dispatched = 0;
        bool usedIQ = false;
        bool usedLSQ = false;
        uint64_t archSquashCompleted = 0;
        uint64_t redirectObserved = 0;
    };

    IewComm iewInfo[MaxThreads];

    struct CommitComm
    {
        /////////////////////////////////////////////////////////////////////
        // This code has been re-structured for better packing of variables
        // instead of by stage which is the more logical way to arrange the
        // data.
        // F = Fetch
        // D = Decode
        // I = IEW
        // R = Rename
        // As such each member is annotated with who consumes it
        // e.g. bool variable name // *F,R for Fetch and Rename
        /////////////////////////////////////////////////////////////////////

        /// The pc of the next instruction to execute. This is the next
        /// instruction for a branch mispredict, but the same instruction for
        /// order violation and the like
        std::unique_ptr<PCStateBase> pc; // *F

        /// Provide fetch the instruction that mispredicted, if this
        /// pointer is not-null a misprediction occured
        DynInstPtr mispredictInst;  // *F

        /// Instruction that caused the a non-mispredict squash
        DynInstPtr squashInst; // *F
        bool replayBranch = false;
        Addr replayBranchPC = 0;
        bool replayBranchTaken = false;
        std::unique_ptr<PCStateBase> replayBranchTarget;
        bool predictionCorrection = false;
        bool lateActualCorrection = false;
        std::vector<InstSeqNum> releaseLateSequences;

        /// Hack for now to send back a strictly ordered access to the
        /// IEW stage.
        DynInstPtr strictlyOrderedLoad; // *I

        /// Communication specifically to the IQ to tell the IQ that it can
        /// schedule a non-speculative instruction.
        InstSeqNum nonSpecSeqNum = 0; // *I

        /// Represents the instruction that has either been retired or
        /// squashed.  Similar to having a single bus that broadcasts the
        /// retired or squashed sequence number.
        InstSeqNum doneSeqNum = 0; // *F, I

        // Successful retirement of the fence holding rename.
        InstSeqNum retiredRenameFence = 0; // *R
        InstSeqNum retiredPause = 0; // *R, successful final member only

        /// Tell Rename how many free entries it has in the ROB
        unsigned freeROBEntries = 0; // *R

        bool squash = false; // *F, D, R, I
        uint64_t redirectEpoch = 0;
        bool restoreAllocator = false;
        bool directionMiss = false;
        unsigned revokedGroups = 0;
        bool squashAllArch = false; // *R: TC/trap architectural state update
        uint64_t archSquashEpoch = 0;
        InstSeqNum archRetiredThrough = 0;
        bool robSquashing = false; // *F, D, R, I

        /// Rename should re-read number of free rob entries
        bool usedROB = false; // *R

        /// Notify Rename that the ROB is empty
        bool emptyROB = false; // *R

        /// Was the branch taken or not
        bool branchTaken = false; // *F
        /// If an interrupt is pending and fetch should stall
        bool interruptPending = false; // *F
        /// If the interrupt ended up being cleared before being handled
        bool clearInterrupt = false; // *F
        /// If a trap is pending
        bool trapPending = false; // *F

        /// Hack for now to send back an strictly ordered access to
        /// the IEW stage.
        bool strictlyOrdered = false; // *I

    };

    CommitComm commitInfo[MaxThreads];

    bool decodeBlock[MaxThreads];
    bool decodeUnblock[MaxThreads];
    bool renameBlock[MaxThreads];
    bool renameUnblock[MaxThreads];
    bool iewBlock[MaxThreads];
    bool iewUnblock[MaxThreads];

    // Rename publishes receiver capacity as a level every edge. All other
    // feedback must reach its readers before the core may park.
    bool hasControl(ThreadID tid) const
    {
        const auto &f = fetchInfo[tid];
        const auto &b = bacInfo[tid];
        const auto &d = decodeInfo[tid];
        const auto &i = iewInfo[tid];
        const auto &c = commitInfo[tid];
        return f.block || f.squash || b.resolvedNoTarget || b.holdFetch ||
            b.holdDecodeOnly || b.frontendRedirect || b.correctionInst ||
            d.squash || d.doneSeqNum || i.usedIQ || i.usedLSQ || i.dispatched ||
            i.dispatchedToLQ || i.dispatchedToSQ || i.archSquashCompleted ||
            i.redirectObserved ||
            c.squash || c.robSquashing || c.usedROB || c.doneSeqNum ||
            c.nonSpecSeqNum || c.retiredRenameFence || c.retiredPause ||
            c.interruptPending || c.clearInterrupt || c.trapPending ||
            !c.releaseLateSequences.empty() ||
            decodeBlock[tid] || decodeUnblock[tid] ||
            renameBlock[tid] || renameUnblock[tid] ||
            iewBlock[tid] || iewUnblock[tid];
    }

    void clearThread(ThreadID tid);
};

/**
 * Remove instructions belonging to given thread from the
 * given comm struct's instruction array. Automatically
 * updates the array size.
 */
template <class CommStruct>
void
removeCommThreadInsts(ThreadID tid, CommStruct& comm_struct)
{
    auto has_tid = [tid] (const auto &inst) -> bool {
        return inst && inst->threadNumber == tid;
    };
    DynInstPtr *last = std::remove_if(comm_struct.insts,
                                      comm_struct.insts + comm_struct.size,
                                      has_tid);
    std::fill(last, comm_struct.insts + comm_struct.size, nullptr);
    comm_struct.size = last - comm_struct.insts;
}

void removeCommThreadInsts(ThreadID tid, IEWStruct &comm);

} // namespace o3
} // namespace gem5

#endif //__CPU_O3_COMM_HH__
