/* Observer-only phases of an outgoing coherence request. */
#ifndef __MEM_FERRER_COHERENCE_OBSERVATION_HH__
#define __MEM_FERRER_COHERENCE_OBSERVATION_HH__

#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

#include "base/extensible.hh"
#include "mem/request.hh"

namespace gem5
{

class FerrerCoherenceObservation : public Extension<Request, FerrerCoherenceObservation>
{
  public:
    enum Kind : unsigned { Memory, Invalidation, ForwardGetX, ForwardGetS, Count };
    using Change = std::function<void(unsigned, int)>;

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<FerrerCoherenceObservation>(*this);
    }

    void bind(Change change)
    {
        if (!state->change) state->change = std::move(change);
    }

    bool beginMemory()
    {
        if (!state->change || state->memory) return false;
        state->memory = true;
        state->change(Memory, 1);
        return true;
    }

    void endMemory()
    {
        if (!state->memory) return;
        state->memory = false;
        state->change(Memory, -1);
    }

    void beginForward(Kind kind)
    {
        if (!state->change) return;
        if (kind != ForwardGetX && kind != ForwardGetS)
            throw std::logic_error("invalid forwarded coherence phase");
        if (state->forward == kind) return;
        if (state->forward != Count)
            throw std::logic_error("overlapping forwarded phases for one request");
        state->forward = kind;
        state->change(kind, 1);
    }

    void endForward()
    {
        if (state->forward == Count) return;
        const auto kind = state->forward;
        state->forward = Count;
        state->change(kind, -1);
    }

    void beginInvalidations(unsigned recipients)
    {
        if (!state->change || !recipients) return;
        if (state->acks) throw std::logic_error("duplicate invalidation phase");
        state->acks = recipients;
        state->change(Invalidation, 1);
    }

    void acknowledge(unsigned count)
    {
        if (!state->acks || !count) return;
        if (count > state->acks) throw std::logic_error("too many invalidation replies");
        state->acks -= count;
        if (!state->acks) state->change(Invalidation, -1);
    }

    void finish()
    {
        endMemory();
        endForward();
        if (state->acks) {
            state->acks = 0;
            state->change(Invalidation, -1);
        }
    }

  private:
    struct State {
        Change change;
        unsigned acks = 0;
        Kind forward = Count;
        bool memory = false;
    };
    std::shared_ptr<State> state = std::make_shared<State>();
};

} // namespace gem5

#endif
