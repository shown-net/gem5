// SPDX-License-Identifier: BSD-3-Clause

#include <array>

#include <gtest/gtest.h>

#include "mem/cache/replacement_policies/qlru_h00_m1_r0_u1_rp.hh"

namespace gem5
{
namespace
{

class QLRUTest : public testing::Test
{
  protected:
    QLRUH00M1R0U1RPParams params{};
    std::unique_ptr<replacement_policy::QLRUH00M1R0U1> policy;
    std::array<ReplaceableEntry, 4> entries;
    ReplacementCandidates candidates;

    void init(bool last_invalid)
    {
        params.eventq_index = 0;
        params.num_ways = entries.size();
        params.last_invalid = last_invalid;
        policy = std::make_unique<replacement_policy::QLRUH00M1R0U1>(params);
        for (auto &entry : entries) {
            entry.replacementData = policy->instantiateEntry();
            candidates.push_back(&entry);
        }
    }

    void insert(unsigned way)
    {
        ASSERT_EQ(policy->getVictim(candidates), &entries[way]);
        policy->reset(entries[way].replacementData);
    }
};

TEST_F(QLRUTest, R2InsertionHitAndInvalidation)
{
    init(true);
    insert(3); // A
    insert(2); // B
    insert(1); // C
    insert(0); // D
    policy->touch(entries[3].replacementData); // A
    insert(1); // E replaces C
    policy->touch(entries[2].replacementData); // B
    insert(0); // F replaces D
    policy->invalidate(entries[3].replacementData); // A
    policy->invalidate(entries[2].replacementData); // B
    insert(3); // G takes the last invalid way
    insert(2); // H takes the remaining invalid way
    insert(1); // A replaces E after ages were retained by invalidation
}

TEST_F(QLRUTest, R0StillTakesFirstInvalid)
{
    init(false);
    insert(0);
    insert(1);
    insert(2);
    insert(3);
    policy->invalidate(entries[0].replacementData);
    policy->invalidate(entries[2].replacementData);
    insert(0);
    insert(2);
}

} // anonymous namespace
} // namespace gem5
