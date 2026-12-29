// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_PAUSE_SERVICE_HH__
#define __CPU_O3_SML_PAUSE_SERVICE_HH__

#include <cstdint>

#include "base/sml/phase.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

struct PauseServiceTable
{
    struct Idle {};
    struct Pending {};
    struct Serving {};
    struct Chained {};
    struct Admit {};
    struct Retire {};
    struct Release {};
    struct Clear {};

    constexpr auto
    operator()() const
    {
        namespace sm = sml::dsl;
        constexpr auto idle = sm::state<Idle>;
        constexpr auto pending = sm::state<Pending>;
        constexpr auto serving = sm::state<Serving>;
        constexpr auto chained = sm::state<Chained>;
        return sm::make_transition_table(
                   *idle + sm::event<Admit>   = pending,
                 pending + sm::event<Retire>  = serving,
                 serving + sm::event<Release> = chained,
                 chained + sm::event<Admit>   = serving,
        sm::state<sm::_> + sm::event<Clear>   = idle
        );
    }
};

// Per-thread admission of an x86 spin hint. Only the initial part of its
// service can overlap older work. The remainder requires retirement
// feedback. Adjacent hints share startup and receive a full interval each.
// Neither path orders the store buffer or drains the memory system.
class PauseService : private sml::PhaseMachine<PauseServiceTable>
{
  public:
    enum class Edge { Open, Waiting, Active };

    bool busy() const { return is<Pending>() || is<Serving>(); }
    uint64_t waitCycles() const { return is<Serving>() ? remaining : 0; }
    void skip(uint64_t cycles)
    {
        panic_if(cycles > waitCycles(), "Skipped past PAUSE release");
        remaining -= cycles;
    }

    void
    admit(InstSeqNum seq, uint64_t cycles, uint64_t overlap = 0)
    {
        advance<Admit>();
        owner = seq;
        remaining = cycles;
        early = overlap;
    }

    void
    retired(InstSeqNum seq)
    {
        if (is<Pending>() && seq == owner)
            advance<Retire>();
    }

    Edge
    tick()
    {
        if (is<Pending>()) {
            if (!early || !remaining)
                return Edge::Waiting;
            --early;
            --remaining;
            return Edge::Active;
        }
        if (is<Serving>()) {
            if (remaining) {
                --remaining;
                return Edge::Active;
            }
            advance<Release>();
        }
        return Edge::Open;
    }

    void interveningInstruction() { if (is<Chained>()) clear(); }
    void squash(InstSeqNum through)
    {
        if (is<Chained>() || (busy() && owner > through))
            clear();
    }
    void clear() { advance<Clear>(); }

  private:
    InstSeqNum owner = 0;
    uint64_t remaining = 0;
    uint64_t early = 0;
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_PAUSE_SERVICE_HH__
