// SPDX-License-Identifier: BSD-3-Clause
#include "mem/cache/replacement_policies/lru3_plru4_rp.hh"

#include <cassert>

#include "base/logging.hh"

namespace gem5::replacement_policy
{

LRU3PLRU4::LRU3PLRU4(const Params &p) : Base(p)
{
    fatal_if(p.num_ways != Ways, "LRU3PLRU4 requires twelve ways");
}

void
LRU3PLRU4::invalidate(const std::shared_ptr<ReplacementData> &data)
{
    static_cast<Data &>(*data).valid = false;
}

void
LRU3PLRU4::touch(const std::shared_ptr<ReplacementData> &data) const
{
    touchRead(data, false);
}

void
LRU3PLRU4::touchRead(const std::shared_ptr<ReplacementData> &data,
                     bool pending) const
{
    const auto &entry = static_cast<const Data &>(*data);
    // Ruby allocates free ways in increasing order. Stripe those ways
    // across groups, then halves, then leaves, matching an untouched
    // set's sequence of tree victims without imposing physical way IDs.
    const unsigned group = entry.way % 3;
    const unsigned half = (entry.way / 3) % 2;
    const unsigned leaf = entry.way / 6;
    auto &order = entry.set->order;
    if (!pending && group != order[2]) {
        if (group == order[0])
            order[0] = order[1];
        order[1] = order[2];
        order[2] = group;
    }
    auto &bits = entry.set->trees[group];
    // Under fill pressure a hit updates its pair locally. The fills
    // own the higher levels of the replacement tree.
    if (!pending)
        bits[0] = 1 - half;
    bits[1 + half] = 1 - leaf;
}

void
LRU3PLRU4::reset(const std::shared_ptr<ReplacementData> &data) const
{
    static_cast<Data &>(*data).valid = true;
    touch(data);
}

ReplaceableEntry *
LRU3PLRU4::getVictim(const ReplacementCandidates &candidates) const
{
    assert(candidates.size() == Ways);
    const auto &state = *static_cast<const Data &>(
        *candidates.front()->replacementData).set;
    const unsigned group = state.order.front();
    const auto &bits = state.trees[group];
    const unsigned way = group + 3 * bits[0] + 6 * bits[1 + bits[0]];
    ReplaceableEntry *victim = nullptr;
    for (auto *candidate : candidates) {
        const auto &entry = static_cast<const Data &>(
            *candidate->replacementData);
        assert(entry.set.get() == &state);
        if (!entry.valid)
            return candidate;
        if (entry.way == way)
            victim = candidate;
    }
    assert(victim);
    return victim;
}

std::shared_ptr<ReplacementData>
LRU3PLRU4::instantiateEntry()
{
    // CacheMemory instantiates all ways of one set consecutively.
    if (nextWay == 0)
        currentSet = std::make_shared<Set>();
    auto data = std::make_shared<Data>(currentSet, nextWay);
    nextWay = (nextWay + 1) % Ways;
    return data;
}

} // namespace gem5::replacement_policy
