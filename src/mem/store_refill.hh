// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_STORE_REFILL_HH__
#define __MEM_STORE_REFILL_HH__

#include <functional>
#include <memory>

#include "base/extensible.hh"
#include "base/types.hh"
#include "mem/request.hh"

namespace gem5
{

// A detached ownership probe can reach the L2 before store retirement,
// or the retired write can be the first request for the data. Join the
// two facts once without retaining an SQ slot, an instruction or data.
class StoreRefill : public Extension<Request, StoreRefill>
{
  public:
    enum class Phase { Ready, InFlight, Later };
    using Report = std::function<void(Phase)>;

    StoreRefill(bool fetch, Report report)
        : fetchData(fetch), state(std::make_shared<State>(std::move(report)))
    {}

    // A permission-only hint may wait for a cold fill outside the
    // private data window. It shares the originating store's retirement
    // tick without requesting a refill from a resident private line.
    StoreRefill(bool fetch, const StoreRefill &origin)
        : fetchData(fetch), state(origin.state)
    {}

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<StoreRefill>(*this);
    }

    // A speculative data probe only becomes demand when its originating
    // store retires. Publication can wait much longer for a free line slot.
    void authorize(Tick when)
    {
        if (state->authorized == MaxTick)
            state->authorized = when;
    }

    Tick authorizedAt() const { return state->authorized; }

    void publish(Tick when)
    {
        state->publish = when;
        classify();
    }

    void local(Tick issue, Tick ready)
    {
        if (state->issue == MaxTick) {
            state->issue = issue;
            state->ready = ready;
            classify();
        }
    }

    const bool fetchData;

  private:
    struct State
    {
        explicit State(Report f) : report(std::move(f)) {}
        Report report;
        Tick authorized = MaxTick, publish = MaxTick;
        Tick issue = MaxTick, ready = MaxTick;
    };

    std::shared_ptr<State> state;

    void classify()
    {
        if (state->publish == MaxTick ||
            state->issue == MaxTick || !state->report)
            return;
        const auto phase = [&](Tick at) {
            return at <= state->issue ? Phase::Later :
                at < state->ready ? Phase::InFlight : Phase::Ready;
        };
        auto notify = std::move(state->report);
        state->report = {};
        notify(phase(state->publish));
    }
};

} // namespace gem5
#endif
