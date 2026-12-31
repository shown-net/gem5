// SPDX-License-Identifier: BSD-3-Clause

#include "arch/x86/adjacent_page.hh"

#include <algorithm>

namespace gem5::X86ISA
{

std::optional<Addr>
AdjacentPage::observe(Addr va, uint64_t pcid, uint64_t generation,
                      std::optional<uint64_t> cycle, uint64_t copy,
                      std::optional<uint64_t> grant)
{
    constexpr Addr limit = Addr{1} << 47;
    constexpr Addr pageSize = 4096;
    const Addr line = va >> 6;
    const unsigned offset = line & 63;
    const bool forward = offset == 52 || offset == 53;
    if (!enabled() || va >= limit)
        return {};
    const auto batch = grant ? grant : cycle;
    if (!directionalLine(va))
        return {};

    if (generation != epoch) {
        history.clear();
        epoch = generation;
    }

    const Addr page = va & ~(pageSize - 1);
    if (forward ? page == limit - pageSize : page == 0)
        return {};

    const Addr trigger = (page >> 6) + (forward ? 53 : 10);
    const bool bounded = cycle && width;
    if (bounded && lastCycle != *cycle) {
        lastCycle = *cycle;
        observed = 0;
        displaced = 0;
    }
    const auto it = std::find_if(history.begin(), history.end(),
        [=](const Candidate &c) {
            return c.line == trigger && c.pcid == pcid;
        });

    if (line == trigger) {
        if (it == history.end() || it->triggered || it->copy != copy ||
            (batch && *batch < it->ready))
            return {};
        // A redirect can cancel the request without erasing the
        // detector's history. Replaying the pair does not retry it.
        // Only the first line updates replacement order.
        it->triggered = true;
        // Concurrent starts can all update history. A matched pair
        // that loses the output port is consumed, not queued. Prefix
        // replay lacks issue cycles.
        if (bounded) {
            if (observed == width)
                return {};
            ++observed;
        }
        return forward ? page + pageSize : page - pageSize;
    }

    // Reobserving a first line refreshes one entry. Forward and
    // backward streams compete for the same bounded history.
    // A repeated first line must not postpone an existing match.
    // A copy's fragments can complete translation out of grant order.
    // Output bandwidth still applies at the observation cycle.
    const auto delay = copy ? std::max<uint64_t>(1, pairCycles) : pairCycles;
    const auto ready = batch ? *batch + delay : 0;
    Candidate next{trigger, pcid, ready, copy, false};
    if (it != history.end()) {
        if (it->copy == copy)
            next.ready = std::min(ready, it->ready);
        next.triggered = it->copy == copy && it->triggered;
        history.erase(it);
    } else if (history.size() == entries) {
        // Recycling a consumed slot is independent of cancelling a
        // live pair. Limit concurrent displacements of live starts,
        // not hits or allocations from already consumed slots.
        if (bounded && !history.front().triggered) {
            if (displaced == width)
                return {};
            ++displaced;
        }
        history.erase(history.begin());
    }
    history.push_back(next);
    return {};
}

} // namespace gem5::X86ISA
