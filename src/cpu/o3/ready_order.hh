// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_READY_ORDER_HH__
#define __CPU_O3_READY_ORDER_HH__

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <list>
#include <optional>
#include <vector>

#include "base/types.hh"
#include "cpu/inst_seq.hh"
#include "cpu/instruction_action.hh"
#include "cpu/op_class.hh"

namespace gem5::o3
{

// Whole, unissued IQ allocations in youngest-first order. A group can
// return several slots but at most one credit in each category.
struct ReplayVictim
{
    InstSeqNum key;
    unsigned slots;
    unsigned categories;
};

// Cover full categories before taking any extra slots. Failed admission
// must leave all younger work resident, including its ready-queue holds.
inline std::vector<InstSeqNum>
replayVictims(const std::vector<ReplayVictim> &eligible,
              unsigned slots, unsigned categories)
{
    std::vector<InstSeqNum> chosen;
    for (const auto &group : eligible) {
        if (!categories)
            break;
        if (!(categories & group.categories))
            continue;
        chosen.push_back(group.key);
        categories &= ~group.categories;
        slots -= std::min(slots, group.slots);
    }
    if (categories)
        return {};

    for (const auto &group : eligible) {
        if (!slots)
            break;
        if (!group.slots || std::find(chosen.begin(), chosen.end(),
                                      group.key) != chosen.end())
            continue;
        chosen.push_back(group.key);
        slots -= std::min(slots, group.slots);
    }
    if (slots)
        return {};
    return chosen;
}

// IEW resolves branches before the IQ selects the next group. Commit may
// still reject an obsolete prediction, so a local observation can only
// withhold new grants. It cannot discard an instruction or recall a load.
class PendingRedirects
{
    struct Cutoff { InstSeqNum branch; Tick until; };
    std::vector<Cutoff> cutoffs;

  public:
    void clear() { cutoffs.clear(); }

    void squashAfter(InstSeqNum through)
    {
        while (!cutoffs.empty() && cutoffs.back().branch > through)
            cutoffs.pop_back();
    }

    void resolve(InstSeqNum branch, Tick now, Tick until)
    {
        // Fixed feedback latency puts the deadlines in arrival order.
        // An older branch also covers all later branches it supersedes.
        expire(now);
        squashAfter(branch);
        if (!cutoffs.empty() && cutoffs.back().until == until)
            return;
        cutoffs.push_back({branch, until});
    }

    void expire(Tick now)
    {
        while (!cutoffs.empty() && cutoffs.front().until <= now)
            cutoffs.erase(cutoffs.begin());
    }

    bool blocks(InstSeqNum seq, Tick now)
    {
        expire(now);
        return !cutoffs.empty() && seq > cutoffs.front().branch;
    }
};

// One stable node per ready heap. The IQ owns the candidates. Only a change
// of their oldest member can affect the global age order. A blocked head
// can be skipped for this pass without moving its younger competitors.
class ReadyOrder
{
  public:
    // IntAluOp also covers branches, flag readers, shifts, RDPMC and
    // general integer arithmetic. Keep their independent service limits
    // separate without changing the age order or the reported OpClass.
    static constexpr unsigned BaseQueues =
        unsigned(Num_OpClasses) + unsigned(ExecutionService::Count);

    unsigned
    queueFor(OpClass op, ExecutionService service, bool standalone,
             uint16_t mask = 0)
    {
        if (standalone && mask) {
            auto it = std::find(masks.begin(), masks.end(), mask);
            if (it != masks.end())
                return BaseQueues + std::distance(masks.begin(), it);
            const unsigned queue = node.size();
            masks.push_back(mask);
            node.push_back(idle.insert(idle.end(), {queue, 0}));
            return queue;
        }
        if (op != IntAluOp || !standalone)
            return unsigned(op);
        return service == ExecutionService::Generic ? unsigned(op) :
            unsigned(Num_OpClasses) + unsigned(service);
    }

    struct Head
    {
        unsigned queue;
        InstSeqNum oldestInst;

        // A value means that every member is resident and has a common
        // service constraint. The cycle is only a lower bound on the next
        // attempt. No issue slot, operand read or port is reserved by it.
        std::optional<Cycles> serviceReady = std::nullopt;

        bool held(Cycles now) const
        { return serviceReady && now < *serviceReady; }
    };
    using Iterator = std::list<Head>::iterator;

  private:
    std::list<Head> active;
    std::list<Head> idle;
    std::vector<Iterator> node;
    std::vector<uint16_t> masks;

  public:
    ReadyOrder() : node(BaseQueues)
    {
        for (unsigned i = 0; i < BaseQueues; ++i)
            node[i] = idle.insert(idle.end(), {i, 0});
    }
    ReadyOrder(const ReadyOrder &) = delete;
    ReadyOrder &operator=(const ReadyOrder &) = delete;

    bool empty() const { return active.empty(); }
    Iterator begin() { return active.begin(); }
    Iterator end() { return active.end(); }
    auto begin() const { return active.begin(); }
    auto end() const { return active.end(); }
    void clear() { idle.splice(idle.end(), active); }

    uint16_t ports(unsigned queue) const
    { return queue < BaseQueues ? 0 : masks[queue - BaseQueues]; }

    bool uniform(unsigned queue) const
    { return node[queue]->serviceReady.has_value(); }

    void invalidateService(unsigned queue)
    { node[queue]->serviceReady.reset(); }

    void
    offer(unsigned queue, InstSeqNum age, bool empty_heap, bool compatible)
    {
        auto item = node[queue];
        // A younger arrival can invalidate a hold even without moving
        // the head. A mixed heap needs to empty before regaining it.
        if (empty_heap)
            item->serviceReady = Cycles(0);
        if (!compatible)
            invalidateService(queue);
        if (!empty_heap && age >= item->oldestInst)
            return;
        item->oldestInst = age;
        auto position = active.begin();
        while (position != active.end() && position->oldestInst < age)
            ++position;
        active.splice(position, empty_heap ? idle : active, item);
    }

    // Advance after an issue, cancellation or per-candidate deferral.
    // Only the suffix beginning at this head still participates in this
    // pass. Do not restart selection at an earlier stopped class.
    Iterator
    advance(Iterator item, std::optional<InstSeqNum> successor)
    {
        auto next = std::next(item);
        if (!successor) {
            item->serviceReady.reset();
            idle.splice(idle.end(), active, item);
            return next;
        }
        assert(*successor > item->oldestInst);
        item->oldestInst = *successor;
        auto position = next;
        while (position != active.end() &&
               position->oldestInst < *successor)
            ++position;
        if (position == next)
            return item;
        active.splice(position, active, item);
        return next;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_READY_ORDER_HH__
