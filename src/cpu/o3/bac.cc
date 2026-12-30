/*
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

#include "cpu/o3/bac.hh"

#include <algorithm>

#include "arch/generic/pcstate.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/stats/units.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/edge_timing.hh"
#include "cpu/o3/ftq.hh"
#include "cpu/o3/limits.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/pred/branch_type.hh"
#include "cpu/static_inst_fwd.hh"
#include "cpu/o3/stage_link.hh"
#include "debug/Activity.hh"
#include "debug/BAC.hh"
#include "debug/Branch.hh"
#include "debug/Drain.hh"
#include "debug/FTQ.hh"
#include "debug/Fetch.hh"
#include "enums/BranchType.hh"
#include "params/BaseO3CPU.hh"

using namespace gem5::branch_prediction;

namespace gem5
{

namespace o3
{

// clang-format off
std::string BAC::BACStats::statusStrings[ThreadStatusMax] = {
    "Idle",
    "Running",
    "Squashing",
    "Blocked",
    "FTQFull",
    "FTQLocked",
};
// clang-format on

BAC::BAC(CPU *_cpu, const BaseO3CPUParams &params)
    : cpu(_cpu),
      bpu(params.branchPred),
      ftq(nullptr),

      decoupledFrontEnd(params.decoupledFrontEnd),
      fetchToBacDelay(params.bac->params().fromFetch),
      decodeToFetchDelay(params.decodeToFetchDelay),
      commitToFetchDelay(params.commitToFetchDelay),
      bacToFetchDelay(params.bacToFetchDelay),
      cacheBlkSize(cpu->cacheLineSize()),
      fetchTargetWidth(params.bac->params().fetchTargetWidth),
      minInstSize(params.bac->params().minInstSize),
      numThreads(params.numThreads),
      maxFTPerCycle(params.bac->params().maxFTPerCycle),
      targetRevisitBytes(params.bac->params().targetRevisitBytes),
      targetRevisitCycles(params.bac->params().targetRevisitCycles),
      untrackedRedirectCycles(params.bac->params().untrackedRedirectCycles),
      stats(_cpu, this)
{
    fatal_if(!minInstSize || !maxFTPerCycle || !fetchTargetWidth,
             "BAC requires positive target and search budgets");
    fatal_if(params.frontend && !params.bac->params().numFTQEntries,
             "SPR requires positive FTQ capacity");
    fatal_if(!params.frontend && decoupledFrontEnd &&
             fetchTargetWidth < params.fetchBufferSize,
             "Fetch target width should be larger than fetch buffer size!");
    fatal_if(decoupledFrontEnd && (numThreads > 1),
             "More than 1 thread has not been tested with the decoupled "
             "front end");
    fatal_if(bpu == nullptr, "Branch predictor not configured");
    fatal_if((targetRevisitBytes & (targetRevisitBytes - 1)) ||
             bool(targetRevisitBytes) != bool(targetRevisitCycles),
             "Target revisit needs a power-of-two region and an interval");

    for (int i = 0; i < MaxThreads; i++) {
        bacPC[i].reset(params.isa[0]->newPCState());
        branchPredictRemaining[i] = Cycles(0);
    }
}

uint64_t
BAC::nextReady(uint64_t now) const
{
    if (!waiting(now) || (decoupledFrontEnd && bacStatus[0] == FTQFull &&
                       !ftq->isFull(0)))
        return now + 1;
    uint64_t due = MaxTick;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (drainBlocked[tid]) continue;
        if (!lateTargets[tid].empty()) due = std::min(due, lateTargets[tid].front().ready);
        if (targetReadyCycle[tid] > now) due = std::min(due, targetReadyCycle[tid]);
    }
    return due;
}

std::string
BAC::name() const
{
    return cpu->name() + ".bac";
}

void
BAC::setFeedback(StageLink<TimeStruct> *link)
{
    feedback = link;

    // Connect feedback at the first legal observation of each signal.
    feedback->bindFeedback(fromFetch, fetchToBacDelay);
    feedback->bindFeedback(fromDecode, decodeToFetchDelay);
    feedback->bindFeedback(fromCommit, commitToFetchDelay);
    feedback->bind(toFrontend);
}

void
BAC::setIEWQueue(StageLink<IEWStruct> *queue)
{
    queue->bind(fromIEWResolution, 1);
}

void
BAC::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
BAC::setFetchTargetQueue(FTQ *_ptr)
{
    // Set pointer to the fetch target queue
    ftq = _ptr;
}

void
BAC::startupStage()
{
    resetStage();
    // For decoupled BPU the BAC need to start together with fetch
    // so it must start up in active state.
    switchToActive();
}

void
BAC::clearStates(ThreadID tid)
{
    if (decoupledFrontEnd && ftq) squashBpuHistories(tid);
    bpu->squash(0, tid);
    bpu->clearReplay(tid);
    lateTargets[tid].clear();
    if (feedback) {
        feedback->visit([tid](TimeStruct &signals) {
            signals.bacInfo[tid] = {};
        });
    }
    bacStatus[tid] = Running;
    targetReadyCycle[tid] = 0;
    pairedTargetReadyCycle[tid] = 0;
    set(bacPC[tid], cpu->pcState(tid));

    drainBlocked[tid] = false;

    assert(ftq != nullptr);
    ftq->resetState(tid);
}

void
BAC::resetStage()
{
    // Setup PC and nextPC with initial state.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        clearStates(tid);
        lateTargets[tid].clear();
    }

    _status = Inactive;
}

void
BAC::drainResume()
{
    DPRINTF(Drain, "Resume from draining.\n");
    for (ThreadID i = 0; i < numThreads; ++i) {
        drainBlocked[i] = false;
    }
}

void
BAC::drainSanityCheck() const
{
    assert(isDrained());

    for (ThreadID i = 0; i < numThreads; ++i) {
        assert(bacStatus[i] == Idle || drainBlocked[i]);
        assert(ftq->isEmpty(i));
    }

    bpu->drainSanityCheck();
}

bool
BAC::isDrained() const
{
    // Make sure the FTQ is empty and the state of all threads is idle.
    for (ThreadID i = 0; i < numThreads; ++i) {
        // Verify the FTQ is drained
        if (!ftq->isEmpty(i) || !lateTargets[i].empty()) {
            return false;
        }

        // Return false if not in an idle state
        if (bacStatus[i] != Idle) {
            return false;
        }
    }
    return true;
}

void
BAC::drainStall(ThreadID tid)
{
    assert(cpu->isDraining());
    assert(!drainBlocked[tid]);
    DPRINTF(Drain, "%i: Thread drained.\n", tid);
    DPRINTF(BAC, "%i: Clearing remaining %i cycles of predictor latency.\n",
            tid, branchPredictRemaining[tid]);
    branchPredictRemaining[tid] = Cycles(0);
    drainBlocked[tid] = true;
    cpu->refreshPipelineWake();
}

void
BAC::switchToActive()
{
    if (_status == Inactive) {
        DPRINTF(Activity, "Activating stage.\n");
        cpu->activateStage(CPU::BACIdx);
        _status = Active;
    }
}

void
BAC::switchToInactive()
{
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");
        cpu->deactivateStage(CPU::BACIdx);
        _status = Inactive;
    }
}

void
BAC::updateBACStatus()
{
    // Check Running
    for (ThreadID tid : *activeThreads) {

        if (bacStatus[tid] == Running || bacStatus[tid] == Squashing) {

            if (_status == Inactive) {
                DPRINTF(Activity, "[tid:%i] Activating stage.\n", tid);

                cpu->activateStage(CPU::BACIdx);
            }

            _status = Active;
            return;
        }
    }

    // Stage is switching from active to inactive, notify CPU of it.
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");

        cpu->deactivateStage(CPU::BACIdx);
    }

    _status = Inactive;
}

void
BAC::squashBpuHistories(ThreadID tid)
{
    if (!decoupledFrontEnd) {
        return;
    }

    DPRINTF(BAC, "%s(tid:%i): FTQ sz: %i\n", __func__, tid, ftq->size(tid));

    // Iterate over the FTQ in reverse order to
    // revert all predictions made.
    ftq->forAllBackward(tid, [this, tid](FetchTargetPtr &ft) {
        if (ft->bpuHistory) {
            bpu->squashHistory(tid, ft->bpuHistory);
            assert(ft->bpuHistory == nullptr);
            ft->bpuHistory = nullptr;
        }
    });
}

void
BAC::squash(const PCStateBase &new_pc, ThreadID tid, InstSeqNum through)
{
    if (!decoupledFrontEnd) {
        return;
    }

    DPRINTF(BAC, "[tid:%i] Squashing FTQ.\n", tid);

    // Set status to squashing.
    bacStatus[tid] = Squashing;

    // Set the new PC
    set(bacPC[tid], new_pc);
    targetReadyCycle[tid] = 0;
    pairedTargetReadyCycle[tid] = 0;
    auto &pending = lateTargets[tid];
    for (auto it = pending.begin(); it != pending.end();) {
        auto history = it->state->predictionTransaction.lock();
        if (it->discovery) {
            history.reset();
            const auto found = it->state->decodedTransactions.find(it->branchPC->instAddr());
            if (found != it->state->decodedTransactions.end())
                history = found->second.lock();
        }
        if (history && history->valid &&
            history->sequenceBound && history->seqNum <= through) {
            ++it;
        } else {
            if (!it->discovery && history) {
                history->pendingTarget.reset();
                history->lateInstruction = nullptr;
            }
            it = pending.erase(it);
        }
    }

    // Then squash all fetch targets
    ftq->squash(tid);

    // Also clear BPU stall cycles
    branchPredictRemaining[tid] = Cycles(0);
}

void
BAC::waitForTarget(ThreadID tid, const FetchTargetPtr &ft,
                   const PCStateBase &branch, const PCStateBase &next)
{
    ftq->forAllBackward(tid, [this, tid, ft](FetchTargetPtr &younger) {
        if (younger->ftNum() > ft->ftNum() && younger->bpuHistory)
            bpu->squashHistory(tid, younger->bpuHistory);
    });
    ftq->squashAfter(tid, ft->ftNum());
    ft->finalize(branch, true, false, next);
    ft->state->decodedBranch = true;
    ftq->lock(tid);
}

void
BAC::invalidateAllCodeSnapshots()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        for (auto &late : lateTargets[tid]) {
            if (late.discovery) continue;
            if (auto history = late.state->predictionTransaction.lock()) {
                history->pendingTarget.reset();
                history->lateInstruction = nullptr;
            }
        }
        lateTargets[tid].clear();
        bpu->clearReplay(tid);
    }
    cpu->refreshPipelineWake();
}

void
BAC::invalidateCodeSnapshots(ThreadID tid, Addr virtualBlock, unsigned lineSize)
{
    auto &queue = lateTargets[tid];
    for (auto it = queue.begin(); it != queue.end();) {
        if ((it->branchPC->instAddr() & ~Addr(lineSize - 1)) != virtualBlock) {
            ++it;
            continue;
        }
        if (!it->discovery) {
            if (auto history = it->state->predictionTransaction.lock()) {
                history->pendingTarget.reset();
                history->lateInstruction = nullptr;
            }
        }
        it = queue.erase(it);
    }
    cpu->refreshPipelineWake();
}

void
BAC::enqueueLateTarget(ThreadID tid, LateTarget late)
{
    auto &queue = lateTargets[tid];
    auto position = std::upper_bound(queue.begin(), queue.end(), late,
        [](const LateTarget &a, const LateTarget &b) {
            if (a.ready != b.ready) return a.ready < b.ready;
            if (a.state->sequence != b.state->sequence)
                return a.state->sequence < b.state->sequence;
            return a.branchPC->instAddr() - a.state->startAddress <
                b.branchPC->instAddr() - b.state->startAddress;
        });
    queue.insert(position, std::move(late));
    cpu->refreshPipelineWake();
}

void
BAC::completeLateTargets(ThreadID tid, uint64_t cycle)
{
    if (drainBlocked[tid]) {
        for (auto &late : lateTargets[tid]) {
            if (late.discovery) continue;
            if (auto history = late.state->predictionTransaction.lock()) {
                history->pendingTarget.reset();
                history->lateInstruction = nullptr;
            }
        }
        lateTargets[tid].clear();
        return;
    }
    while (!lateTargets[tid].empty() && lateTargets[tid].front().ready <= cycle) {
        auto late = std::move(lateTargets[tid].front());
        lateTargets[tid].pop_front();
        auto ft = late.owner.lock();
        auto &state = *late.state;
        if (late.snapshot && !bpu->BTBSnapshotValid(*late.snapshot)) {
            ++stats.staleLateTargets;
            continue;
        }
        if (late.discovery) {
            auto found = state.decodedTransactions.find(late.branchPC->instAddr());
            auto history = found == state.decodedTransactions.end() ?
                BPredUnit::HistoryHandle{} : found->second;
            auto bound = history.lock();
            if (bound && bound->valid) {
                if (!late.snapshot ||
                    !bpu->prepareStagedBtb(tid, bound.get(), *late.snapshot)) {
                    continue;
                }
                state.predictionTransaction = history;
                late.discovery = false;
            } else if (!ft || !ftq->contains(tid, state.sequence) ||
                       (state.hasConsumed &&
                        state.consumedThrough - state.startAddress >=
                            late.branchPC->instAddr() - state.startAddress)) {
                ++stats.staleLateTargets;
                continue;
            }
        }
        if (!late.discovery && (!ft || state.decodedBranch ||
                                !ftq->contains(tid, state.sequence))) {
            auto history = state.predictionTransaction.lock();
            if (!history || !history->valid || !history->sequenceBound ||
                !history->pendingTarget ||
                (history->lateInstruction &&
                 history->lateInstruction->isSquashed())) {
                ++stats.staleLateTargets;
                continue;
            }
            if (history->resolved) {
                history->pendingTarget.reset();
                history->lateInstruction = nullptr;
                continue;
            }
            if (!history->noTargetTaken && *history->target == *history->pendingTarget) {
                bpu->completeStagedTarget(tid, history.get());
                history->lateInstruction = nullptr;
                ++stats.lateIndirectTargets;
                continue;
            }
            const auto target = std::unique_ptr<PCStateBase>(history->pendingTarget->clone());
            const InstSeqNum sequence = history->seqNum;
            InstSeqNum boundary = sequence;
            std::unique_ptr<PCStateBase> restart;
            // Materialization transfers ownership from the source/IDQ
            // record to this exact DynInst. Avoid searching those queues
            // for a branch which has already left them.
            auto front = cpu->frontend && !history->lateInstruction ?
                cpu->frontend->retargetRecord(sequence, *target,
                    history->predictionVersion + 1, boundary, restart) :
                FrontendCoordinator::LateRetarget::Missing;
            if (front == FrontendCoordinator::LateRetarget::AwaitBackend ||
                (front == FrontendCoordinator::LateRetarget::Missing &&
                 !history->lateInstruction)) {
                if (front == FrontendCoordinator::LateRetarget::AwaitBackend)
                    toFrontend->bacInfo[tid].holdDecodeOnly = true;
                late.ready = cycle + 1;
                enqueueLateTarget(tid, std::move(late));
                continue;
            }
            auto cause = history->lateInstruction;
            const Addr branch_pc = history->pc;
            squashBpuHistories(tid);
            ftq->squash(tid);
            const bool replay = front == FrontendCoordinator::LateRetarget::Replay;
            bpu->squash(replay ? boundary : sequence, tid);
            if (replay)
                bpu->setReplay(tid, branch_pc, true, *target);
            else
                bpu->completeStagedTarget(tid, history.get());
            set(bacPC[tid], replay ? *restart : *target);
            targetReadyCycle[tid] = cycle + 1;
            bacStatus[tid] = Running;
            auto &signal = toFrontend->bacInfo[tid];
            signal.holdFetch = true;
            if (front == FrontendCoordinator::LateRetarget::Applied || replay) {
                signal.frontendRedirect = true;
                signal.redirectSequence = replay ? boundary : sequence;
                set(signal.redirectTarget, replay ? *restart : *target);
            } else {
                signal.correctionInst = cause;
                set(signal.correctionTarget, *target);
                signal.correctionVersion = history->predictionVersion;
            }
            history->lateInstruction = nullptr;
            ++stats.lateIndirectTargets;
            ++stats.lateRedirects;

            break;
        }
        if (!ft || !ftq->contains(tid, state.sequence) || state.decodedBranch ||
            (!late.discovery && (!ft->bpuHistory || !ft->bpuHistory->pendingTarget))) {
            ++stats.staleLateTargets;
            continue;
        }
        if (!late.discovery && *ft->bpuHistory->target == *ft->bpuHistory->pendingTarget) {
            bpu->completeStagedTarget(tid, ft->bpuHistory);
            ++stats.lateIndirectTargets;
            continue;
        }
        // The correction propagates in BAC/FTQ. A branch already confirmed
        // by predecode owns the later pipeline and rejects this old result.
        ftq->forAllBackward(tid, [this, tid, ft](FetchTargetPtr &younger) {
            if (younger->ftNum() > ft->ftNum() && younger->bpuHistory)
                bpu->squashHistory(tid, younger->bpuHistory);
        });
        ftq->squashAfter(tid, ft->ftNum());
        std::unique_ptr<PCStateBase> target(late.branchPC->clone());
        bool taken;
        if (late.discovery) {
            if (ft->bpuHistory) bpu->squashHistory(tid, ft->bpuHistory);
            taken = predict(tid, late.instruction, ft, *target,
                            late.snapshot ? &*late.snapshot : nullptr).taken;
            if (!taken) target->set(late.branchPC->instAddr() + minInstSize);
            ++stats.lateDiscoveries;
        } else {
            taken = ft->bpuHistory->predTaken;
            bpu->completeStagedTarget(tid, ft->bpuHistory);
            set(target, *ft->bpuHistory->target);
            ++stats.lateIndirectTargets;
        }
        ft->finalize(*late.branchPC, true, taken, *target);
        ft->setExitReadyCycle(late.discovery ? cycle + 1 : cycle);
        set(bacPC[tid], *target);
        targetReadyCycle[tid] = cycle + 1;
        bacStatus[tid] = Running;

        ++stats.lateRedirects;
    }
}

void
BAC::offerTargets()
{
    const uint64_t cycle = cpu->curCycle();
    for (ThreadID tid : *activeThreads) {
        auto &status = bacStatus[tid];
        unsigned issued = 0;
        const auto &commit = fromCommit->commitInfo[tid];
        const auto &decode = fromDecode->decodeInfo[tid];
        const auto &fetch = fromFetch->fetchInfo[tid];
        // Each observation is consumed in this call. Only predictor state,
        // the FTQ and outstanding corrections survive to another edge.
        bool redirected = false;
        if (commit.squash) {
            bpu->clearReplay(tid);
            squashBpuHistories(tid);
            squash(*commit.pc, tid, commit.doneSeqNum);
            redirected = true;
            if (commit.replayBranch) {
                bpu->squash(commit.doneSeqNum, tid);
                bpu->setReplay(tid, commit.replayBranchPC,
                               commit.replayBranchTaken,
                               *commit.replayBranchTarget);
            } else if (commit.predictionCorrection) {
                bpu->squash(commit.doneSeqNum, tid);
            } else if (commit.mispredictInst &&
                       commit.mispredictInst->isControl()) {
                bpu->squash(commit.doneSeqNum, *commit.pc, commit.branchTaken,
                            tid, true, commit.lateActualCorrection ?
                            std::optional<bool>(
                                commit.mispredictInst->executionBranchMispredicted) :
                            std::nullopt);
                ++stats.branchMisspredict;
                ++stats.squashBranchCommit;
            } else {
                bpu->squash(commit.doneSeqNum, tid);
                ++stats.noBranchMisspredict;
            }
        } else {
            if (commit.doneSeqNum)
                bpu->update(commit.doneSeqNum, tid);
            if (decode.squash) {
                bpu->clearReplay(tid);
                squashBpuHistories(tid);
                squash(*decode.nextPC, tid, decode.doneSeqNum);
                redirected = true;
                if (decode.branchMispredict) {
                    bpu->squash(decode.doneSeqNum, *decode.nextPC,
                                decode.branchTaken, tid, false);
                    // A newly discovered target has to re-enter the
                    // predictor. Keep its deadline on this path only.
                    // An older correction resets it in squash().
                    if (decode.mispredictInst &&
                        decode.mispredictInst->untrackedFrontendBranch) {
                        targetReadyCycle[tid] =
                            cycle + 1 + uint64_t(untrackedRedirectCycles);
                    }
                    ++stats.branchMisspredict;
                    ++stats.squashBranchDecode;
                } else {
                    bpu->squash(decode.doneSeqNum, tid);
                    ++stats.noBranchMisspredict;
                }
            } else if (fetch.squash && status != Squashing) {
                squashBpuHistories(tid);
                squash(*fetch.nextPC, tid);
                redirected = true;
                if (fetch.discoveredReturn) {
                    ++stats.discoveredReturns;
                    if (untrackedRedirectCycles) {
                        targetReadyCycle[tid] =
                            cycle + 1 + uint64_t(untrackedRedirectCycles);
                        cpu->recoveryStats.accept(
                            tid, fetch.discoveredReturn,
                            RecoveryCause::UnknownBranch);
                        cpu->recoveryStats.restarted(tid);
                    }
                }
            }
        }

        if (!decoupledFrontEnd) {
            status = Idle;
            continue;
        }
        if (!redirected) {
            if (drainBlocked[tid]) {
                squashBpuHistories(tid);
                ftq->squash(tid);
                status = Idle;
            } else if (branchPredictRemaining[tid] != 0) {
                --branchPredictRemaining[tid];
                status = Blocked;
            } else if (!ftq->isReady(tid)) {
                status = Idle;
            } else if (ftq->isLocked(tid)) {
                status = FTQLocked;
            } else {
                status = ftq->isFull(tid) ? FTQFull : Running;
            }
        }

        for (const auto &resolution : fromIEWResolution->branchResolutions) {
            const auto &inst = resolution.instruction;
            if (!inst || inst->threadNumber != tid || inst->isSquashed())
                continue;
            auto history = inst->predictionTransaction.lock();
            if (!history || !history->valid || history->resolved)
                continue;
            history->resolved = true;
            history->resolvedTaken = resolution.taken;
            history->resolvedVersion = resolution.predictionVersion;
            set(history->resolvedTarget, *resolution.target);
            if (!history->pendingTarget)
                history->lateInstruction = nullptr;
            if (history->noTargetTaken &&
                *resolution.target == inst->readPredTarg() &&
                resolution.taken == inst->readPredTaken())
                toFrontend->bacInfo[tid].resolvedNoTarget = inst->seqNum;
        }

        const auto &late = lateTargets[tid];
        if (!late.empty() && (drainBlocked[tid] || late.front().ready <= cycle))
            completeLateTargets(tid, cycle);
        while (status == Running && cycle >= targetReadyCycle[tid]) {
            predictTarget(tid, issued == 0);
            ++issued;
            if (ftq->isFull(tid)) {
                status = FTQFull;
                break;
            }
            if (issued >= maxFTPerCycle || branchPredictRemaining[tid] != 0)
                break;
        }
        if (issued)
            stats.ftNumber.sample(issued);
        if (decoupledFrontEnd)
            ++stats.status[status];
        if (issued || status == Running)
            cpu->activityThisCycle();
    }
    updateBACStatus();
}

FetchTargetPtr
BAC::newFetchTarget(ThreadID tid, const PCStateBase &start_pc)
{
    auto ft = std::make_shared<FetchTarget>(tid, start_pc,
                                            cpu->getAndIncrementFTSeq());
    ft->state->paths = bpu->pathSnapshot(tid);

    DPRINTF(BAC, "Create new fetch target ftn:%llu\n", ft->ftNum());
    stats.fetchTargets++;
    return ft;
}

Prediction
BAC::predict(ThreadID tid, const StaticInstPtr &inst, const FetchTargetPtr &ft,
             PCStateBase &pc, const BranchTargetBuffer::Snapshot *snapshot)
{
    bpu->setUserMode(tid, cpu->inUserMode(tid));

    /** Perform the prediction.
     * The prediction history object is pushed onto the fetch target. This
     * allows tracking which object belongs to which branch. It also allows
     * inserting `dummy` objects for branches that where not detected by the
     * BAC state due to BTB misses.
     * The postFetch() function will move the history from the FT to the
     * main history of the BPU and insert these missing histories.
     */
    assert(ft->bpuHistory == nullptr);
    auto branch_pc = std::unique_ptr<PCStateBase>(pc.clone());
    Prediction pred = bpu->predict(inst, ft->ftNum(), pc, tid, ft->bpuHistory,
                                   cpu->frontend != nullptr, snapshot);
    ft->state->predictionTransaction = bpu->historyHandle(ft->bpuHistory);
    if (ft->bpuHistory->pendingTarget)
        enqueueLateTarget(tid, {ft, ft->state, inst, std::move(branch_pc),
                                   uint64_t(cpu->curCycle()) + 1, false, std::nullopt});

    DPRINTF(Branch, "[tid:%i, ftn:%llu] History added.\n", tid, ft->ftNum());
    return pred;
}

void
BAC::predictTarget(ThreadID tid, bool first)
{
    const uint64_t cycle = cpu->curCycle();
    PCStateBase &cur_pc = *bacPC[tid];
    // Get a reference to the current PC state for this thread.
    // The search itself is done on the instruction address to speed up
    // simulation time.
    Addr search_addr = cur_pc.instAddr();
    Addr start_addr = search_addr;

    // Create a new fetch target starting with the current PC.
    FetchTargetPtr curFT = newFetchTarget(tid, cur_pc);

    bool branch_found = false;
    bool predict_taken = false;
    Cycles target_latency(0);
    StaticInstPtr late_inst;
    std::unique_ptr<PCStateBase> late_pc;
    Cycles late_latency(0);
    std::optional<BranchTargetBuffer::Snapshot> late_snapshot;

    // Scan through the instruction stream and search for branches.
    // The BTB contains only branches where taken at least once.
    // Search stopped either because a branch was found in instruction
    // stream or the maximum search width per cycle was reached.
    // In the first case make the branch prediction and in the later
    // advance the PC to start the search at the following address.
    std::optional<Addr> indexed_early, indexed_late;
    const bool indexed = bpu->BTBRangeCandidates(tid, start_addr,
        fetchTargetWidth, minInstSize, indexed_early, indexed_late);
    if (indexed) {
        search_addr = indexed_early ? *indexed_early :
            start_addr + fetchTargetWidth;
        branch_found = indexed_early.has_value();
        if (indexed_late) {
            late_snapshot = bpu->BTBProbe(tid, *indexed_late);
            late_inst = late_snapshot ? late_snapshot->inst :
                bpu->BTBGetInst(tid, *indexed_late);
            late_pc.reset(cur_pc.clone());
            late_pc->set(*indexed_late);
            late_latency = late_snapshot ? late_snapshot->latency :
                btbLookupLatency(tid, *indexed_late);
        }
    }
    while (!indexed) {

        // Check if the current search address can be found in the BTB
        // indicating the end of the branch.
        branch_found = bpu->BTBEarlyValid(tid, search_addr);
        if (!branch_found && !late_inst && bpu->BTBValid(tid, search_addr)) {
            late_snapshot = bpu->BTBProbe(tid, search_addr);
            late_inst = late_snapshot ? late_snapshot->inst :
                bpu->BTBGetInst(tid, search_addr);
            late_pc.reset(cur_pc.clone());
            late_pc->set(search_addr);
            late_latency = late_snapshot ? late_snapshot->latency :
                btbLookupLatency(tid, search_addr);
        }

        // If its a branch stop searching
        if (branch_found) {
            break;
        }

        // If its not a branch check if the maximum search width is
        // reached. If yes stop searching.
        if ((search_addr - start_addr) >= fetchTargetWidth) {
            break;
        }

        // Continue searching.
        search_addr += minInstSize;
    }

    // Update the current PC to point to the last instruction
    // in the fetch target
    cur_pc.set(search_addr);

    // Make a copy of the current PC since the BPU will update it.
    std::unique_ptr<PCStateBase> next_pc(cur_pc.clone());
    StaticInstPtr staticInst = nullptr;

    if (branch_found) {
        // Branch found in instruction stream. As the current
        // BPU implementation required the static instruction we need to
        // look it up from the BTB.
        auto snapshot = bpu->BTBProbe(tid, cur_pc.instAddr());
        // Capture the supplying level before predict() refills replicas.
        target_latency = snapshot ? snapshot->latency :
            btbLookupLatency(tid, cur_pc.instAddr());
        staticInst = snapshot ? snapshot->inst :
            bpu->BTBGetInst(tid, cur_pc.instAddr());
        assert(staticInst);

        // Now make the actual prediction. Note the BPU will advance
        // the PC to the next instruction.
        Prediction pred = predict(tid, staticInst, curFT, *next_pc,
                                  snapshot ? &*snapshot : nullptr);
        predict_taken = pred.taken;
        if (cpu->frontend && pred.latency > target_latency &&
            snapshot && snapshot->target &&
            snapshot->target->instAddr() - start_addr >= fetchTargetWidth) {
            // Both forward successors in the current search can reuse
            // its result. A correction outside the search window stalls
            // the next lookup even when it selects fall-through.
            target_latency = pred.latency;
            if (!predict_taken)
                targetReadyCycle[tid] = cycle + uint64_t(target_latency);
        }
        // Indirect calls need target selection after the lookup. A
        // return whose cached exit disagrees with the speculative
        // stack also waits for redirection from the stack.
        if (predict_taken && cpu->frontend) {
            if (staticInst->isRasCall() && staticInst->isIndirectCtrl())
                target_latency = std::max(target_latency, Cycles(2));
            if (staticInst->isRasReturn() && snapshot && snapshot->target &&
                snapshot->target->instAddr() != next_pc->instAddr())
                target_latency = std::max(target_latency, Cycles(3));
        }
        if (!cpu->frontend)
            branchPredictRemaining[tid] = pred.latency;

        DPRINTF(BAC,
                "[tid:%i, ftn:%llu] Branch found at PC %#x "
                "taken?:%i, target:%#x\n",
                tid, curFT->ftNum(), cur_pc.instAddr(), predict_taken,
                next_pc->instAddr());

        stats.branches++;
        if (predict_taken) {
            stats.predTakenBranches++;
        }
    }

    if (!predict_taken) {
        // Not predicted taken. Start the next FT at the next address.
        next_pc->set(cur_pc.instAddr() + minInstSize);
    }

    // x86 has some complex instruction like string copy where the branch
    // is not the last instruction or have several branches within the same
    // instruction. Those branches jump always! to itself. This messes up
    // the searching approach and will result in an infinite loop until the
    // branch is squashed.
    // We handle this by assuming only one branch per instruction and go
    // straight to the next address/instruction/fetch target. In case the
    // decoder finds more branches in this instruction we squash the FTQ.
    // (see postFetch())
    // This could be circumvented by using not only the PC but also the
    // microPC to make predictions. However, since such instructions are
    // rare this is not implemented.
    // However, Arm does not micro code branches and correspondingly does
    // not set the `IsLastMicroop` flag which misleads the decoupling for
    // Arm. Therefore, we check if an instruction is micro coded in the
    // first place.
    if (staticInst && staticInst->isMicroop() &&
        !staticInst->isLastMicroop()) {
        stats.branchesNotLastuOp++;
        // The target is always to itself no matter if its taken or not.
        // assert(next_pc->instAddr() == search_addr);
        DPRINTF(BAC,
                "Branch detected which is not the last uOp %s. "
                "Continue with next address.\n",
                cur_pc);

        next_pc->set(cur_pc.instAddr() + staticInst->size());
    }

    // Complete the fetch target if
    // - a branch is found
    // - or the maximum fetch bandwidth is reached.
    curFT->finalize(cur_pc, branch_found, predict_taken, *next_pc);
    // Target feedback becomes available at lookup completion. The extra
    // handoff cycle belongs to Fetch, not the next predictor lookup.
    // A search that finds the exit in the next aligned region needs
    // a second lookup. The already predicted prefix remains available.
    const bool crossed = cpu->frontend && branch_found &&
        targetRevisitBytes && (start_addr ^ search_addr) >= targetRevisitBytes;
    const uint64_t exit_cycle = cycle + crossed;
    const uint64_t lookup_ready = branch_found ? exit_cycle +
        uint64_t(target_latency) : cycle;
    const uint64_t ready = branch_found ? lookup_ready + 1 : cycle;
    // Prefix bytes do not wait for an exit target.  Exit visibility is
    // checked separately when Fetch reaches the branch itself.
    curFT->setReadyCycle(cycle);
    curFT->setExitReadyCycle(ready);
    if (predict_taken) {
        // An early direct target can address the second region in the
        // same lookup. Fetch still checks both exit deadlines, and only
        // a DSB hit can deliver across this edge in one cycle.
        const bool paired = first && cycle >= pairedTargetReadyCycle[tid] &&
            lookup_ready == cycle && cpu->frontend &&
            cpu->frontend->dsb->adjacentDelivery && staticInst &&
            staticInst->isDirectCtrl() && !staticInst->isCall() &&
            canPairTarget(search_addr, next_pc->instAddr());
        // Aligned direct chains sustain about four taken edges in three
        // cycles for one to four uops per site. Only the extra lookup
        // needs this spacing. A single lookup is available every cycle.
        if (paired)
            pairedTargetReadyCycle[tid] = cycle + 3;
        targetReadyCycle[tid] = paired ? lookup_ready :
            std::max(exit_cycle + 1, lookup_ready);
        if (targetRevisitBytes && staticInst &&
            (!staticInst->isMicroop() || staticInst->isLastMicroop())) {
            const auto earliest = targetReadyCycle[tid];
            // Keep the next-edge path for a local conditional loop.
            const bool loop = staticInst->isCondCtrl() &&
                              next_pc->instAddr() <= search_addr;
            const Addr target = next_pc->instAddr();
            const bool forward = staticInst->isDirectCtrl() &&
                !staticInst->isCall() && target > search_addr &&
                target - search_addr > (staticInst->isCondCtrl() ? 31 : 32);
            const Cycles interval = loop || forward ?
                std::min(targetRevisitCycles, Cycles(1)) : targetRevisitCycles;
            targetReadyCycle[tid] = nextTargetLookup(
                exit_cycle, earliest, search_addr, next_pc->instAddr(),
                targetRevisitBytes, interval);
            if (targetReadyCycle[tid] > earliest)
                ++stats.targetRevisitDeferrals;
        }
    }

    ftq->insert(tid, curFT);
    if (late_inst)
        enqueueLateTarget(tid, {curFT, curFT->state, late_inst, std::move(late_pc),
                                   cycle + uint64_t(late_latency), true,
                                   std::move(late_snapshot)});


    DPRINTF(BAC,
            "[tid:%i] [fn:%llu] %i addresses searched. "
            "Branch found:%i. Continue with PC:%s in next cycle\n",
            tid, curFT->ftNum(), (search_addr - start_addr), branch_found,
            *next_pc);

    stats.ftSizeDist.sample(search_addr - start_addr);

    // Finally set the BPU PC to the next FT in the next cycle
    set(cur_pc, *next_pc);

    if (debug::FTQ) {
        ftq->printFTQ(tid);
    }
}

/// Post fetch part ------------------------------------------

bool
BAC::updatePreDecode(ThreadID tid, const InstSeqNum seqNum,
                     const StaticInstPtr &inst, PCStateBase &pc,
                     const FetchTargetPtr &ft)
{
    assert(ft != nullptr);
    if (ft->isExitBranch(pc.instAddr())) ft->state->decodedBranch = true;
    // The PC must be in the range of the fetch target.
    assert(ft->inRange(pc.instAddr()));

    assert(ft->ftNum() == ftq->readHead(tid)->ftNum());
    BranchType brType = branch_prediction::getBranchType(inst);
    stats.preDecUpdate[brType]++;

    DPRINTF(BAC,
            "%s(tid:%i, sn:%lu, inst: %s, PC:%#x, FT[%llu, taken=%i, "
            "end=%#x])\n",
            __func__, tid, seqNum, branch_prediction::toString(brType),
            pc.instAddr(), ft->ftNum(), ft->predTaken(), ft->endAddress());

    bool target_set = false;
    BPredUnit::PredictorHistory *hist = nullptr;

    // The fetch stage will call this function after pre-decoding an
    // instruction finds a branch instruction. Check if this is the exit
    // branch.
    if (ft->isExitBranch(pc.instAddr()) && ft->bpuHistory != nullptr) {

        // Pop the history from the FTQ to move it later to the
        // history buffer.
        std::swap(hist, ft->bpuHistory);

        DPRINTF(BAC,
                "Pop history from FT:%llu => sn:%llu, PC:%#x, taken:%i, "
                "target:%#x\n",
                ft->ftNum(), seqNum, hist->pc, hist->predTaken,
                hist->target->instAddr());
    }

    // Special cases ------------------------------------------------
    // We need to handle two corner cases for complex instructions
    // 1. For complex instructions it can happen that several branches with
    // different types exists in the same instruction. If the branch type
    // does not match with the type of the prediction history its invalid.
    // We squash everything  the history and we can make a fresh
    // prediction
    if (hist && (hist->type != brType)) {
        DPRINTF(Branch, "Branch types dont match. Delete history\n", tid);
        stats.typeMissmatch++;

        // Push the history back to the FTQ to allow it to be sqaushed
        // in correct order. Then squash all histories right away.
        std::swap(ft->bpuHistory, hist);
        squashBpuHistories(tid);

        // Lock the FTQ. The complex instruction needs to
        // be completed before unlocking. Unlocking is performed by resetting
        // the BAC stage.
        ftq->lock(tid);
    }

    // 2. For complex instruction comprising multiple branches the history is
    // already used. We only predict the first branch in a complex instruction
    // (see createFetchTarget() function).
    // In that case we squash the FTQ and lock it until the full instruction
    // Afterwards the fetch stage will reset the BAC stage with a
    // bacResteer() call. Hence, operation for complex instructions is:
    // Detecting multi branch inst. -> lock FTQ util inst. done. -> reset BAC.
    //
    // Note we might end up here multiple times until the full instruction
    // is completed.
    if (inst->isMicroop() && !inst->isLastMicroop() && (hist == nullptr)) {

        DPRINTF(Branch, "No history for complex instruction found. \n");
        stats.multiBranchInst++;

        // First squash all histories that are already in the FTQ
        // to have a clean state.
        squashBpuHistories(tid);

        // Then lock the FTQ. The complex instruction needs to
        // be completed before unlocking. Unlocking is performed by
        // resetting the BAC stage with a bacResteer() call from the
        // fetch stage.
        ftq->lock(tid);

        // Finally we can make a fresh prediction.
        bpu->predict(inst, ft->ftNum(), pc, tid, hist);
        target_set = true;
    }

    // Normal case --------------------------------------------------
    // Check if we have a valid history. If not we need to create one.
    if (hist == nullptr) {
        DPRINTF(BAC, "[tid:%i, sn:%llu] No branch history for PC:%#x\n", tid,
                seqNum, pc.instAddr());
        stats.noHistByType[brType]++;

        // The branch was not detected by the BAC stage in the first place
        // because the BTB did not had an entry for this PC. It can happen
        // if this is the first time the branch is encountered, the branch
        // was never taken before, or the entry got evicted.
        //
        // Create a "dummy" history object by assuming the branch is not
        // taken. This will allow the BPU to fix its histories and internal
        // state in case the assumption was wrong. It works because for
        // FDP we use "taken" history where not taken branches don't modify
        // the global history.

        auto branch_pc = std::unique_ptr<PCStateBase>(pc.clone());
        if (!bpu->predictNotTakenAtSnapshot(inst, seqNum, tid, ft->state->paths,
                                             pc, hist)) {
            // A taken or unsupported lookup must undo younger FT histories.
            squashBpuHistories(tid);
            bpu->predict(inst, seqNum, pc, tid, hist, true, nullptr, true);
            if (hist->pendingTarget) {
                ft->state->predictionTransaction = bpu->historyHandle(hist);
                enqueueLateTarget(tid, {ft, ft->state, inst, std::move(branch_pc),
                    uint64_t(cpu->curCycle()) + 1, false, std::nullopt});
            }
        }
        target_set = true;
    }

    assert(hist != nullptr);
    assert(hist->type == brType);

    // Assign the branch instruction instance its sequence number
    // and push the history to the main history buffer.
    hist->seqNum = seqNum;
    hist->sequenceBound = true;
    bpu->insertPredictorHistory(tid, hist);
    ft->state->decodedTransactions[hist->pc] = bpu->historyHandle(hist);

    // Finally update the current fetch PC if not already done.
    // For taken branches the target is stored in the FTQ. For not taken
    // branches we need to advance the PC.
    if (!target_set) {
        if (hist->predTaken) {
            set(pc, ft->readPredTarg());
        } else {
            inst->advancePC(pc);
        }
    }

    DPRINTF(BAC, "%s done. next PC:%s\n", __func__, pc);
    return hist->predTaken;
}

FrontendPrediction
BAC::predictInstruction(const StaticInstPtr &inst, InstSeqNum sequence,
                        ThreadID tid, PCStateBase &next_pc)
{
    bpu->setUserMode(tid, cpu->inUserMode(tid));
    FrontendPrediction result;
    if (inst->isControl()) {
        const bool btb_hit = bpu->BTBValid(tid, next_pc.instAddr());
        result.untrackedBranch = !btb_hit &&
            !inst->isMicrocodeControl();
        result.taken = bpu->predict(inst, sequence, next_pc, tid).taken;
        result.transaction = bpu->newestHistory(tid);
        if (auto history = result.transaction.lock()) {
            result.version = history->predictionVersion;
            result.targetValid = history->targetAvailable;
            result.noTargetTaken = history->noTargetTaken;
            result.requiresResteer = result.untrackedBranch && !history->preservedPath;
        }
        ++stats.branches;
        if (result.taken) ++stats.predTakenBranches;
    } else {
        inst->advancePC(next_pc);
    }
    return result;
}

FrontendPrediction
BAC::predictFrontendInstruction(const StaticInstPtr &inst, InstSeqNum sequence,
                                ThreadID tid, PCStateBase &next_pc,
                                const FetchTargetPtr &ft)
{
    FrontendPrediction result;
    if (inst->isControl()) {
        const bool btb_hit = ft->isExitBranch(next_pc.instAddr()) &&
            ft->bpuHistory != nullptr;
        result.untrackedBranch = !btb_hit &&
            !inst->isMicrocodeControl();
        result.taken = updatePreDecode(tid, sequence, inst, next_pc, ft);
        result.transaction = bpu->newestHistory(tid);
        if (auto history = result.transaction.lock()) {
            result.version = history->predictionVersion;
            result.targetValid = history->targetAvailable;
            result.noTargetTaken = history->noTargetTaken;
            result.requiresResteer = result.untrackedBranch && !history->preservedPath;
        }
    } else
        inst->advancePC(next_pc);
    return result;
}

bool
BAC::returnNeedsRedirect(ThreadID tid, const FrontendPrediction &pred) const
{
    // An FTQ prediction can miss a return whose BTB replica is already
    // on the way. A site arriving by the predecode feedback edge does
    // not need a second target lookup.
    auto history = pred.transaction.lock();
    return history && !history->btbHit &&
           (!history->btbAwaitingSnapshot ||
            btbLookupLatency(tid, history->pc) > fetchToBacDelay);
}

void
BAC::discardNonBranchTarget(ThreadID tid, Addr pc)
{
    // Predecode found an ordinary instruction at a predicted branch exit.
    // A resteer alone would leave the stale target resident for every loop.
    bpu->invalidateBTB(tid, pc);
    ++stats.noBranchMisspredict;
}

bool
BAC::updatePC(const DynInstPtr &inst, PCStateBase &fetch_pc,
              FetchTargetPtr &ft)
{
    // This function will update the fetch PC to the next instruction.
    // If the current instruction is a branch it will make
    // the branch prediction.
    bool predict_taken;
    ThreadID tid = inst->threadNumber;

    if (inst->isControl()) {
        // The instruction is a control instruction.

        if (decoupledFrontEnd) {
            // With a decoupled front-end the branch prediction was done
            // while creating the fetch target. Now update the prediction
            // with the information from the predecoding.
            predict_taken = updatePreDecode(tid, inst->seqNum,
                                            inst->staticInst, fetch_pc, ft);
        } else {
            // With a coupled front-end we need to make the branch prediction
            // here.
            //
            // Latency is ignored in coupled mode
            Prediction pred =
                bpu->predict(inst->staticInst, inst->seqNum, fetch_pc, tid);
            predict_taken = pred.taken;
        }

        DPRINTF(BAC,
                "[tid:%i] [sn:%llu] Branch at PC %#x "
                "predicted %s to go to %s\n",
                tid, inst->seqNum, inst->pcState().instAddr(),
                predict_taken ? "taken" : "not taken", fetch_pc);
        inst->setPredTarg(fetch_pc);
        inst->setPredTaken(predict_taken);

        ++stats.branches;

        if (predict_taken) {
            ++stats.predTakenBranches;
        }

    } else {

        // For non-branch instructions simply advance the PC.
        inst->staticInst->advancePC(fetch_pc);
        inst->setPredTarg(fetch_pc);
        inst->setPredTaken(false);
        predict_taken = false;
    }

    if (decoupledFrontEnd) {

        // For the decoupled front-end we need to check if this instruction
        // is the exit instruction of the fetch target. It does not need
        // to be a branch.
        // If the instruction is micro coded check if its the last uOp.
        // Also remove the fetch target if the FTQ became invalid.
        if ((ft->isExitInst(inst->pcState().instAddr()) &&
             (!inst->isMicroop() || inst->isLastMicroop())) ||
            !ftq->isReady(tid)) {

            DPRINTF(BAC, "[tid:%i][ft:%llu] Reached end of Fetch Target\n",
                    tid, ft->ftNum());

            ft = nullptr;
        }
    }

    return predict_taken;
}

BAC::BACStats::BACStats(o3::CPU *cpu, BAC *bac)
    : statistics::Group(cpu->params().bac),
      ADD_STAT(status, statistics::units::Cycle::get(),
               "Number of cycles BAC in state"),
      ADD_STAT(fetchTargets, statistics::units::Count::get(),
               "Number of fetch targets created "),
      ADD_STAT(discoveredReturns, statistics::units::Count::get(),
               "Accepted RAS redirects first identified by predecode"),
      ADD_STAT(lateDiscoveries, statistics::units::Count::get(),
               "Branches discovered by a later BTB level"),
      ADD_STAT(lateIndirectTargets, statistics::units::Count::get(),
               "Indirect target results completed after metadata readiness"),
      ADD_STAT(lateRedirects, statistics::units::Count::get(),
               "Late predictor results which replaced an actual earlier FTQ path"),
      ADD_STAT(staleLateTargets, statistics::units::Count::get(),
               "Late results rejected after decode confirmation or path removal"),
      ADD_STAT(branches, statistics::units::Count::get(),
               "Number of branches that BAC encountered"),
      ADD_STAT(predTakenBranches, statistics::units::Count::get(),
               "Number of branches that BAC predicted taken."),
      ADD_STAT(targetRevisitDeferrals, statistics::units::Count::get(),
               "Same-region taken targets delaying the next BAC lookup"),
      ADD_STAT(branchesNotLastuOp, statistics::units::Count::get(),
               "Number of branches that fetch encountered which are not the "
               "last uOp within a macrooperation. Jump to itself."),
      ADD_STAT(branchMisspredict, statistics::units::Count::get(),
               "Number of mispredicted branches"),
      ADD_STAT(noBranchMisspredict, statistics::units::Count::get(),
               "Number of non-branch instructions mispredicted"),
      ADD_STAT(squashBranchDecode, statistics::units::Count::get(),
               "Number of branches squashed from decode"),
      ADD_STAT(squashBranchCommit, statistics::units::Count::get(),
               "Number of branches squashed from commit"),
      ADD_STAT(preDecUpdate, statistics::units::Count::get(),
               "Number of branches extracted from the predecoder"),
      ADD_STAT(noHistByType, statistics::units::Count::get(),
               "Number and type of branches that were undetected by the BPU."),
      ADD_STAT(typeMissmatch, statistics::units::Count::get(),
               "Number branches where the branch type miss match"),
      ADD_STAT(multiBranchInst, statistics::units::Count::get(),
               "Number branches because its not the last branch."),
      ADD_STAT(ftSizeDist, statistics::units::Count::get(),
               "Number of bytes per fetch target"),
      ADD_STAT(ftNumber, statistics::units::Count::get(),
               "Number of fetch target inserted to the FTQ per cycle")
{
    using namespace statistics;
    status.init(ThreadStatusMax).flags(statistics::pdf | statistics::nozero);
    for (int i = 0; i < ThreadStatusMax; ++i) {
        status.subname(i, statusStrings[i]);
        status.subdesc(i, "Number of cycles BAC is " + statusStrings[i]);
    }

    ftSizeDist
        .init(/* base value */ 0,
              /* last value */ bac->fetchTargetWidth,
              /* bucket size */ 4)
        .flags(statistics::pdf);

    preDecUpdate.init(enums::Num_BranchType).flags(total | pdf);
    noHistByType.init(enums::Num_BranchType).flags(total | pdf);
    ftNumber.init(0, bac->maxFTPerCycle, 1);

    for (int i = 0; i < enums::Num_BranchType; i++) {
        preDecUpdate.subname(i, enums::BranchTypeStrings[i]);
        noHistByType.subname(i, enums::BranchTypeStrings[i]);
    }
}

} // namespace o3
} // namespace gem5
