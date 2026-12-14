// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_STAGE_LINK_HH__
#define __CPU_O3_STAGE_LINK_HH__

#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>

#include "base/logging.hh"
#include "base/types.hh"

namespace gem5::o3
{

// Payloads containing PC state are move-only. Share a published payload
// until its last receiver acknowledges it. Each inbox owns its delivery
// times and its current view. A zero-delay connection sees the producer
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

  public:
    class Inbox
    {
        friend class StageLink;
        StageLink *source = nullptr;
        unsigned latency = 0;
        std::vector<Delivery> pending;
        unsigned first = 0, count = 0;
        Parcel *current = nullptr;

      public:
        Inbox() = default;
        Inbox(const Inbox &) = delete;
        Inbox &operator=(const Inbox &) = delete;

        Payload *operator->() const
        {
            if (!latency)
                return &source->output();
            return current ? &current->value : &source->empty;
        }
        uint64_t next() const
        { return count ? pending[first].due : MaxTick; }
    };

  private:
    Payload empty{};
    std::deque<Parcel> storage;
    std::vector<Parcel *> free;
    std::vector<Inbox *> receivers;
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
        panic_if(inbox.source, "Stage receiver connected twice");
        inbox.source = this;
        inbox.latency = cycles;
        if (cycles) {
            inbox.pending.resize(cycles);
            receivers.push_back(&inbox);
        }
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
        for (auto *in : receivers) {
            assert(!in->current);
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
        for (auto *in : receivers) {
            if (in->current) {
                release(in->current, clear);
                in->current = nullptr;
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
        for (auto *in : receivers)
            due = std::min(due, in->next());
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
        for (auto *in : receivers) {
            in->first = in->count = 0;
            in->current = nullptr;
        }
        free.clear();
        storage.clear();
        writing = &storage.emplace_back();
    }
};

} // namespace gem5::o3
#endif
