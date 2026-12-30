// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_PRED_GOLDEN_COVE_HH__
#define __CPU_PRED_GOLDEN_COVE_HH__

#include <array>
#include <memory>
#include <vector>

#include "base/statistics.hh"
#include "cpu/pred/conditional.hh"
#include "cpu/pred/golden_path.hh"
#include "cpu/pred/indirect.hh"
#include "params/GoldenCoveBP.hh"
#include "params/GoldenCoveIndirectPredictor.hh"

namespace gem5::branch_prediction
{

/** SPR proxy using the measured Alder Lake CBP geometry/history.
 * Short history spans, tag hashing, counter and allocation/replacement policy
 * are explicit engineering defaults, not recovered Golden Cove circuits.
 */
class GoldenCoveBP : public ConditionalPredictor
{
  public:
    explicit GoldenCoveBP(const GoldenCoveBPParams &p);
    Prediction lookup(ThreadID tid, Addr pc, void *&history) override;
    std::shared_ptr<const void> pathSnapshot(ThreadID tid) const override;
    bool lookupNotTakenSnapshot(const std::shared_ptr<const void> &snapshot,
                                Addr pc, void *&history) override;
    void updateHistories(ThreadID tid, Addr pc, bool uncond, bool taken,
        Addr target, const StaticInstPtr &inst, void *&history) override;
    void update(ThreadID tid, Addr pc, bool taken, void *&history,
        bool squashed, const StaticInstPtr &inst, Addr target) override;
    void squash(ThreadID tid, void *&history) override;
    void branchPlaceholder(ThreadID tid, Addr pc, bool uncond,
        void *&history) override;

  private:
    struct Entry {
        bool valid = false;
        uint16_t tag = 0;
        uint8_t counter = 1;
        uint64_t age = 0;
    };
    struct History {
        GoldenPath before;
        bool uncond = false, prediction = false, primary = false;
        bool queried = false;
        uint32_t correctionKey = 0;
        int provider = -1, way = -1, correctionWay = -1;
        int supplier = -1, supplierWay = -1;
        bool weakDisagreement = false;
        std::array<unsigned, 3> index{};
        std::array<uint16_t, 3> tag{};
    };
    struct Selection {
        std::array<int, 3> ways = {-1, -1, -1};
        int provider = -1, correctionHit = -1;
        int supplier = -1;
        bool weakDisagreement = false;
        bool primary = false, prediction = false, overrides = false;
    };
    std::array<unsigned, 3> lengths;
    const bool useAlternate;
    std::array<uint8_t, 3> preferShorter{8, 8, 8};
    std::vector<GoldenPath> paths;
    std::array<uint8_t, 8192> base{};
    std::array<std::vector<uint8_t>, 5> directionBanks;
    std::array<uint32_t, 5> directionMasks{};
    unsigned directionIndex(Addr pc, const GoldenPath &path, unsigned bank) const;
    int directionSum(Addr pc, const GoldenPath &path) const;
    std::array<std::array<std::array<Entry, 4>, 512>, 3> tables{};
    std::vector<std::array<Entry, 4>> corrections;
    uint64_t age = 0;
    struct DirectionStats : public statistics::Group {
        explicit DirectionStats(statistics::Group *parent);
        statistics::Vector2d directionOutcomes;
        statistics::Vector2d directionProviders;
        statistics::Vector2d directionResidency;
        statistics::Vector2d directionAllocations;
        statistics::Scalar directionPlaceholders;
        void observe(const History &h, const Selection &now, bool taken);
    } stats;
    History *capture(const GoldenPath &path, Addr pc, bool uncond = false);
    Selection select(const History &history, Addr pc) const;
    bool predict(History &history, Addr pc, bool require_not_taken);
    void resolve(Addr pc, const History &history, bool taken);
    void allocate(const History &history, bool taken);
    void trainCorrection(const History &history, bool taken);
};

/** Indirector Sec.3.2/Fig.8-9 geometry and hashes, used as a SPR proxy.
 * Measured on Raptor Cove/Alder Lake, not certified on this SPR machine.
 * Confidence, allocation and LRU replacement remain engineering defaults.
 */
class GoldenCoveIndirectPredictor : public IndirectPredictor
{
  public:
    explicit GoldenCoveIndirectPredictor(const GoldenCoveIndirectPredictorParams &p);
    void reset() override;
    void setUserMode(ThreadID tid, bool user) override { userMode[tid] = user; }
    std::shared_ptr<const void> pathSnapshot(ThreadID tid) const override;
    bool notTakenSnapshot(ThreadID tid, Addr pc,
        const std::shared_ptr<const void> &snapshot, void *&history) override;
    const PCStateBase *lookup(ThreadID tid, InstSeqNum sn, Addr pc,
        void *&history) override;
    void update(ThreadID tid, InstSeqNum sn, Addr pc, bool squash, bool taken,
        const PCStateBase &target, BranchType type, void *&history) override;
    void squash(ThreadID tid, InstSeqNum sn, void *&history) override;
    void commit(ThreadID tid, InstSeqNum sn, void *&history) override;

  private:
    static constexpr std::array<unsigned, 3> lengths = {68, 132, 388};
    const unsigned protectReferences;
    struct Entry {
        uint16_t tag = 0;
        uint8_t site = 0;
        uint32_t lastUse = 0;
        ThreadID thread = 0;
        bool user = false;
        bool confident = false;
        uint64_t age = 0;
        std::unique_ptr<PCStateBase> target;
    };
    struct History {
        GoldenPath before;
        Addr pc = 0;
        bool indirect = false, taken = false, user = false;
        int provider = -1;
        // A correction also supplies the actual target on a table miss.
        std::unique_ptr<PCStateBase> predicted, correction;
    };

    void train(ThreadID tid, const History &h, unsigned bank,
               const PCStateBase &target, bool allocate);

    std::vector<GoldenPath> paths;
    std::vector<bool> userMode;
    std::array<std::array<std::array<Entry, 2>, 512>, 3> tables{};
    std::array<uint32_t, 16> siteReferences{};
    void touch(Entry &entry, Addr pc);
    uint64_t age = 0;
};
}
#endif
