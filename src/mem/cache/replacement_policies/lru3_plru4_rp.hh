// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_CACHE_REPLACEMENT_POLICIES_LRU3_PLRU4_RP_HH__
#define __MEM_CACHE_REPLACEMENT_POLICIES_LRU3_PLRU4_RP_HH__

#include <array>
#include <cstdint>
#include <memory>

#include "mem/cache/replacement_policies/base.hh"
#include "params/LRU3PLRU4RP.hh"

namespace gem5::replacement_policy
{

// Three groups in LRU order. Each group's three tree bits select the
// less recently used half, then the less recently used leaf in that half.
class LRU3PLRU4 : public Base
{
    struct Set
    {
        std::array<uint8_t, 3> order{0, 1, 2};
        std::array<std::array<uint8_t, 3>, 3> trees{};
    };

    struct Data : ReplacementData
    {
        Data(const std::shared_ptr<Set> &s, unsigned w) : set(s), way(w) {}
        const std::shared_ptr<Set> set;
        const unsigned way;
        bool valid = false;
    };

    static constexpr unsigned Ways = 12;
    unsigned nextWay = 0;
    std::shared_ptr<Set> currentSet;

  public:
    using Params = LRU3PLRU4RPParams;
    explicit LRU3PLRU4(const Params &p);
    void invalidate(const std::shared_ptr<ReplacementData> &data) override;
    void touch(const std::shared_ptr<ReplacementData> &data) const override;
    void touchRead(const std::shared_ptr<ReplacementData> &data, bool pending) const;
    void reset(const std::shared_ptr<ReplacementData> &data) const override;
    ReplaceableEntry *getVictim(
        const ReplacementCandidates &candidates) const override;
    std::shared_ptr<ReplacementData> instantiateEntry() override;
};

} // namespace gem5::replacement_policy
#endif
