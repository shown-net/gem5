// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_LOAD_ROUND_HH__
#define __CPU_O3_LOAD_ROUND_HH__

#include <algorithm>
#include <cassert>

namespace gem5::o3
{

// Retained requests, retries and fresh addresses compete in one age
// order. The owner iterates the frozen set exactly once. A retry or
// synchronous wake can only append to ready for the next round.
template<class Offers>
inline void
openLoadRound(Offers &ready, Offers &round)
{
    assert(round.empty());
    round.swap(ready);
    std::sort(round.begin(), round.end(), [](const auto &a, const auto &b) {
        return a.inst->seqNum < b.inst->seqNum;
    });
}

} // namespace gem5::o3
#endif
