// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_STAGE_LINK_HH__
#define __CPU_O3_STAGE_LINK_HH__

#include <algorithm>
#include <cstdint>
#include <deque>
#include <iterator>
#include <memory>
#include <vector>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// Payloads containing PC state are move-only. Share a published payload
// until its last distinct delay expires. Each inbox reads the queue for
// its configured delay. A zero-delay connection sees the producer
// directly in the observation order chosen by CoreEdge.
template<class Payload>
class StageLink
{
    struct Parcel
    {
        Payload value{};
        unsigned readers = 0;
    };
    struct Delivery
    {
        uint64_t due;
        Parcel *parcel;
    };

    struct DeliveryQueue
    {
        unsigned latency;
        std::vector<Delivery> pending;
        unsigned first = 0, count = 0;
        Parcel *current;

        DeliveryQueue(unsigned cycles, Parcel *empty)
            : latency(cycles), pending(cycles), current(empty)
        {}

        uint64_t next() const
        { return count ? pending[first].due : MaxTick; }
    };

  public:
    class Inbox
    {
        friend class StageLink;
        Parcel *const *view = nullptr;
        const DeliveryQueue *delivery = nullptr;

      public:
        Inbox() = default;
        Inbox(const Inbox &) = delete;
        Inbox &operator=(const Inbox &) = delete;

        Payload *operator->() const { return &(*view)->value; }
        uint64_t next() const
        { return delivery ? delivery->next() : MaxTick; }
    };

  private:
    Parcel empty{};
    std::deque<Parcel> storage;
    std::vector<Parcel *> free;
    std::vector<std::unique_ptr<DeliveryQueue>> deliveries;
    Parcel *writing = &storage.emplace_back();

    template<class Clear>
    void release(Parcel *p, Clear clear)
    {
        assert(p->readers);
        if (!--p->readers) {
            clear(p->value);
            free.push_back(p);
        }
    }

  public:
    void bind(Inbox &inbox, unsigned cycles = 0)
    {
        panic_if(inbox.view, "Stage receiver connected twice");
        if (!cycles) {
            inbox.view = &writing;
            return;
        }

        // All receivers on this link are observed and released together.
        // Equal delays therefore have the same current and pending values.
        auto found = std::find_if(deliveries.begin(), deliveries.end(),
            [cycles](const auto &q) { return q->latency == cycles; });
        if (found == deliveries.end()) {
            deliveries.push_back(
                std::make_unique<DeliveryQueue>(cycles, &empty));
            found = std::prev(deliveries.end());
        }
        inbox.delivery = found->get();
        inbox.view = &inbox.delivery->current;
    }

    // A consumer that ran before its producer cannot observe that
    // producer's output until its next observation, even at zero delay.
    void bindFeedback(Inbox &inbox, unsigned cycles)
    {
        bind(inbox, std::max(1u, cycles));
    }

    Payload &output() { return writing->value; }

    void observe(uint64_t cycle)
    {
        for (const auto &in : deliveries) {
            assert(in->current == &empty);
            if (in->next() <= cycle) {
                in->current = in->pending[in->first].parcel;
                if (++in->first == in->latency)
                    in->first = 0;
                --in->count;
            }
        }
    }

    template<class Clear>
    void publish(uint64_t cycle, bool valid, Clear clear)
    {
        for (const auto &in : deliveries) {
            if (in->current != &empty) {
                release(in->current, clear);
                in->current = &empty;
            }
            if (valid) {
                assert(in->count < in->latency);
                unsigned tail = in->first + in->count++;
                if (tail >= in->latency)
                    tail -= in->latency;
                in->pending[tail] = {cycle + in->latency, writing};
                ++writing->readers;
            }
        }
        if (!writing->readers) {
            clear(output());
        } else if (free.empty()) {
            writing = &storage.emplace_back();
        } else {
            writing = free.back();
            free.pop_back();
        }
    }

    uint64_t next() const
    {
        uint64_t due = MaxTick;
        for (const auto &in : deliveries)
            due = std::min(due, in->next());
        return due;
    }

    // A receiver may also sample an unchanged level (e.g. headroom).
    // Only edges in those levels and transactional messages require a wake.
    template<class Predicate>
    uint64_t nextIf(Predicate required) const
    {
        uint64_t due = MaxTick;
        for (const auto &in : deliveries) {
            for (unsigned i = 0; i < in->count; ++i) {
                const auto &entry =
                    in->pending[(in->first + i) % in->latency];
                if (entry.due >= due)
                    break;
                if (required(entry.parcel->value)) {
                    // Observe the prefix as well. Each queue delivers one
                    // sample per edge, even if earlier samples are levels.
                    due = std::min(due, in->next());
                    break;
                }
            }
        }
        return due;
    }

    template<class Visit>
    void visit(Visit visit)
    {
        for (auto &p : storage)
            if (&p == writing || p.readers)
                visit(p.value);
    }

    void reset()
    {
        for (const auto &in : deliveries) {
            in->first = in->count = 0;
            in->current = &empty;
        }
        free.clear();
        storage.clear();
        writing = &storage.emplace_back();
    }
};

} // namespace gem5::o3
#endif
