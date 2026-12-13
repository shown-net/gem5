// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __BASE_SML_MEMORY_PROGRESS_HH__
#define __BASE_SML_MEMORY_PROGRESS_HH__

#include <cassert>
#include <cstdint>

#include "base/sml/machine.hh"

namespace gem5::sml
{

/**
 * The address-ordered prefix that was accepted by the timing port is
 * monotone. Responses need not follow that order. Keep each packet live
 * until the caller has finished its data access AND any snoop processing.
 */
class PacketProgress
{
  private:
    uint32_t accepted = 0;
    uint32_t replied = 0;

  public:
    template<class Send>
    bool
    admit(uint32_t count, Send send)
    {
        assert(accepted < count);
        while (accepted < count) {
            if (!send(accepted))
                return false;
            ++accepted;
        }
        return true;
    }

    uint32_t outstanding() const { return accepted - replied; }
    bool hasReply() const { return replied != 0; }

    bool
    lastResponse(uint32_t count) const
    {
        assert(outstanding());
        return replied + 1 == count;
    }

    void
    finishResponse()
    {
        assert(outstanding());
        ++replied;
    }
};

/**
 * One request, including all enabled fragments. The owner keeps the
 * executable prefix, accepted packets, and outstanding callbacks. Only the
 * last translation, last admission and last reply advance the whole request.
 * A cancelled request can outlive its LQ/SQ slot until those callbacks drain.
 */
struct MemoryProgressTable
{
    struct Fresh {};
    struct Translating {};
    struct Ready {};
    struct Retry {};
    struct InFlight {};
    struct Returned {};
    struct Faulted {};

    struct Translate {};
    struct Translated {};
    struct Stop {};
    struct Reject {};
    struct Sent {};
    struct Received {};
    struct LocalComplete {};
    struct Detach {};

    auto
    operator()() const
    {
        namespace sm = dsl;
        constexpr auto fresh = sm::state<Fresh>;
        constexpr auto translating = sm::state<Translating>;
        constexpr auto ready = sm::state<Ready>;
        constexpr auto retry = sm::state<Retry>;
        constexpr auto sent = sm::state<InFlight>;
        constexpr auto faulted = sm::state<Faulted>;
        constexpr auto returned = sm::state<Returned>;
        constexpr auto any = sm::state<sm::_>;
        return sm::make_transition_table(
                  *fresh + sm::event<Translate>     = translating,
                   fresh + sm::event<Translated>    = ready,
             translating + sm::event<Translated>    = ready,
             translating + sm::event<Stop>         = faulted,
                   ready + sm::event<Stop>         = faulted,
                   retry + sm::event<Stop>         = faulted,
                   ready + sm::event<Reject>        = retry,
                   retry + sm::event<Reject>,
                   ready + sm::event<Sent>          = sent,
                   retry + sm::event<Sent>          = sent,
                   ready + sm::event<LocalComplete> = returned,
                    sent + sm::event<Received>      = returned,
                     any + sm::event<Detach>        = sm::X
        );
    }
};

class MemoryProgress : private Machine<MemoryProgressTable>
{
  public:
    void translate() { advance<Translate>(); }
    void translated() { advance<Translated>(); }
    void fault() { advance<Stop>(); }
    void reject() { advance<Reject>(); }
    void sent() { advance<Sent>(); }
    void received() { advance<Received>(); }
    void localComplete() { advance<LocalComplete>(); }
    void detach() { advance<Detach>(); }

    bool started() const { return !is<Fresh>(); }
    bool translating() const { return is<Translating>(); }
    bool maySend() const { return is<Ready>() || is<Retry>(); }
    bool retrying() const { return is<Retry>(); }
    bool faulted() const { return is<Faulted>(); }
    bool issued() const { return is<InFlight>() || returned(); }
    bool returned() const { return is<Returned>(); }
    bool detached() const { return finished(); }
};

} // namespace gem5::sml

#endif // __BASE_SML_MEMORY_PROGRESS_HH__
