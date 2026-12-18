// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_ARBITRATION_HH__
#define __CPU_O3_SML_ARBITRATION_HH__

#include <algorithm>

namespace gem5::o3
{

// A round owns its iterators only for the duration of a service point.
// Every outcome consumes the candidate or advances the class cursor.
// Denied work is returned after the round, never to the current frontier.
enum class Admission { Skip, Grant, Retry };

template<class More, class Probe, class Grant, class Retry, class Finish>
inline void
arbitrate(More more, Probe probe, Grant grant, Retry retry, Finish finish)
{
    while (more()) {
        switch (probe()) {
          case Admission::Skip:
            break;
          case Admission::Grant:
            grant();
            break;
          case Admission::Retry:
            retry();
            break;
        }
    }
    finish();
}

// Retained requests, reawakened misses and new addresses share the
// same age order. Arrivals during a grant belong to a later round.
template<class Offers, class Probe, class Grant, class Retry>
inline void
arbitrateLoads(Offers &ready, Offers &round, Probe probe,
               Grant grant, Retry retry)
{
    if (ready.empty())
        return;
    round.swap(ready);
    std::sort(round.begin(), round.end(), [](const auto &a, const auto &b) {
        return a.inst->seqNum < b.inst->seqNum;
    });
    auto it = round.begin();
    auto more = [&] { return it != round.end(); };
    auto inspect = [&] { return probe(*it++); };
    arbitrate(more, inspect, [&] { grant(*(it - 1)); },
              [&] { retry(*(it - 1)); }, [&] { round.clear(); });
}

} // namespace gem5::o3
#endif
