// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_PRIVATE_PREFETCHER_HH__
#define __MEM_RUBY_STRUCTURES_PRIVATE_PREFETCHER_HH__

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

#include "base/types.hh"

namespace gem5::ruby
{

// Predictions are line offsets, never translations. The page stream sees
// L1 misses from different PCs, including accepted L1 hardware predictions.
// The IP tracker sees demand hits too. Neither engine trains itself.
class PrivatePrefetcher
{
    struct History
    {
        Addr tag = MaxAddr;
        Addr page = MaxAddr;
        int last = 0;
        int delta = 0;
        unsigned confidence = 0;
        int frontier = 0;
        uint64_t predicted = 0;
        uint64_t observed = 0;
    };

    std::array<History, 64> instructions;
    std::array<std::array<History, 4>, 8> streams;
    unsigned densePages = 0;
    Addr lastLine = MaxAddr;
    unsigned ipDepth, streamDepth;
    bool dcu, adjacent;

  public:
    PrivatePrefetcher(unsigned ip, unsigned stream, bool next, bool adjacent_line)
        : ipDepth(ip), streamDepth(stream), dcu(next), adjacent(adjacent_line)
    {}

    template<class Offer>
    void observe(Addr pc, Addr line, Offer offer)
    {
        const auto page = line >> 12;
        const int offset = (line >> 6) & 63;
        auto predict = [&](int pos) {
            if (pos >= 0 && pos < 64)
                offer((page << 12) | (Addr(pos) << 6));
        };
        if (ipDepth) {
            auto &ip = instructions[(pc ^ (pc >> 6)) % instructions.size()];
            const bool nextPage = ip.tag == pc && ip.page != page &&
                ip.confidence >= 2 &&
                (ip.last + ip.delta + 64) % 64 == offset &&
                (ip.last + ip.delta < 0 || ip.last + ip.delta >= 64);
            const int delta = nextPage ? ip.delta : offset - ip.last;
            if (ip.tag != pc || (ip.page != page && !nextPage)) {
                ip = {pc, page, offset, 0, 0, offset};
            } else if (delta) {
                // An observed access to the next page can reuse a learned
                // stride. Never generate its physical page speculatively.
                if (nextPage) {
                    ip.page = page;
                    ip.frontier = offset;
                }
                if (delta != ip.delta) {
                    ip.delta = delta;
                    ip.confidence = 1;
                    ip.frontier = offset;
                } else if (delta >= -16 && delta <= 16) {
                    ip.confidence = std::min(ip.confidence + 1, ipDepth);
                    for (unsigned i = 1; i <= ip.confidence; ++i) {
                        const int pos = offset + int(i) * delta;
                        if ((pos - ip.frontier) * delta > 0) {
                            predict(pos);
                            ip.frontier = pos;
                        }
                    }
                }
                ip.last = offset;
            }
        }
        if (dcu && lastLine == line)
            predict(offset + 1);
        lastLine = line;
    }

    template<class Offer>
    void observeL2(Addr line, bool hardware, Offer offer,
                   bool concurrent = false)
    {
        if (!streamDepth && !adjacent)
            return;
        const auto page = line >> 12;
        const int offset = (line >> 6) & 63;
        // Misses from both sides of a page crossing may arrive out of
        // order. Congruent PFNs must not alternate cold starts on each
        // access. Keep the most recently observed history at the front.
        auto &set = streams[page % streams.size()];
        auto it = std::find_if(set.begin(), set.end(),
            [page](const History &h) { return h.page == page; });
        if (it == set.end())
            --it;
        std::rotate(set.begin(), it, it + 1);
        auto &stream = set.front();
        const int delta = offset - stream.last;
        const bool reset = stream.page != page || delta < -8 || delta > 8;
        if (reset) {
            if (stream.page != page) {
                if (adjacent && densePages && stream.page != MaxAddr &&
                    std::popcount(stream.observed) < 8)
                    --densePages;
                stream = {page, page, offset, 0, 0, offset};
            } else {
                stream.last = stream.frontier = offset;
                stream.delta = stream.confidence = 0;
            }
        }
        auto predict = [&](int pos) {
            if (pos < 0 || pos >= 64)
                return;
            const uint64_t bit = uint64_t(1) << pos;
            if (!(stream.predicted & bit)) {
                stream.predicted |= bit;
                offer((page << 12) | (Addr(pos) << 6));
            }
        };
        const uint64_t accessed = uint64_t(1) << offset;
        stream.predicted |= accessed;
        if (adjacent) {
            // On short streams the first few lines on each page train
            // together across PCs. Sustained dense coverage removes this
            // delay even with LFENCE. Decay as sparse histories age out.
            const auto seen = std::popcount(stream.observed);
            if (seen == 15 && !(stream.observed & accessed))
                densePages = std::min(densePages + 1, 128u);
            stream.observed |= accessed;
            if (seen >= 6 || densePages >= 96)
                predict(offset + 1);
        }
        if (streamDepth && !reset && delta) {
            const int direction = delta > 0 ? 1 : -1;
            // A replay from behind the stream head should not reverse an
            // established direction. Consume confidence on each such miss.
            if (direction != stream.delta && stream.confidence > 1) {
                --stream.confidence;
                return;
            }
            if (direction != stream.delta) {
                stream.delta = direction;
                stream.frontier = offset;
                stream.confidence = 0;
            }
            stream.confidence = std::min(stream.confidence + 1, 8u);
            // Let a developing IP stream establish its lead before an
            // L1 prediction can drive sequential requests farther ahead.
            // Demand accesses need no such qualification.
            // Simultaneous misses can consume more than one line before
            // the next prediction. Extend the lead before they catch up.
            if (stream.confidence >= (hardware ? 8u : concurrent ? 1u : 2u)) {
                const int lead = std::max(0,
                    direction * (stream.frontier - offset));
                const int degree = concurrent ? 4 :
                    2 + (direction * delta > 1 && stream.confidence == 8);
                const int limit = std::min(lead + degree, int(streamDepth));
                for (int i = lead + 1; i <= limit; ++i) {
                    stream.frontier = offset + direction * i;
                    predict(stream.frontier);
                }
            }
        }
        stream.last = offset;
    }
};

} // namespace gem5::ruby

#endif
