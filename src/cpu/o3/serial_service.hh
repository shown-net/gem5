// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SERIAL_SERVICE_HH__
#define __CPU_O3_SERIAL_SERVICE_HH__

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <numeric>
#include <optional>

namespace gem5::o3
{

struct SerialProgram
{
    unsigned body, redirects;
    unsigned startup, compute;
    enum class Kind {
        Direction, FloatingPoint, FarReturn, Exception, SystemCall
    };
    Kind kind;
    unsigned fixedActions = 0;

    // In the CMASK sweep the exception stream alternates single control
    // slots with groups of up to four. One gap separates successive
    // groups. Packet order within a group is a modeling choice.
    static constexpr unsigned exceptionPacket[] =
        {4, 1, 1, 4, 1, 3, 1, 1, 2, 1, 0};
    static constexpr unsigned exceptionSlots = std::accumulate(
        std::begin(exceptionPacket), std::end(exceptionPacket), 0u);

    bool valid() const
    {
        if (kind == Kind::Exception &&
            (uint64_t(body) + redirects) * std::size(exceptionPacket) !=
                uint64_t(compute) * exceptionSlots)
            return false;
        return body && compute && fixedActions <= body &&
            (uint64_t(body) + redirects) * 2 <= 5ULL * compute;
    }
};

// Differential user-mode streams remove the signal return and the
// functional long-mode ROM members. The latter still perform the gate
// checks, stack switch and frame writes. Only the additional sequencer
// work acquires ALU lanes here. No synthetic loads or page walks.
inline std::optional<SerialProgram>
exceptionProgram(uint64_t vector)
{
    auto flow = [](unsigned body, unsigned groups, unsigned actions) {
        return SerialProgram{
            body, groups * SerialProgram::exceptionSlots - body, 0,
            groups * unsigned(std::size(SerialProgram::exceptionPacket)),
            SerialProgram::Kind::Exception, actions};
    };
    switch (vector) {
      case 3:  // #BP
        return flow(196, 12, 112);
      case 6:  // #UD
      case 13: // #GP
        return flow(296, 18, 224);
      case 14: // #PF
        return flow(411, 24, 336);
      default:
        return std::nullopt;
    }
}

// The long-mode SYSCALL expansion already supplies ten members before
// the CS switch. Only the remaining user-side work runs here.
inline SerialProgram
systemCallProgram()
{
    return {30, 3, 0, 15, SerialProgram::Kind::SystemCall, 28};
}

// Same-CPL 64-bit returns have already consumed their stack and checked
// their descriptors before the final IP update. Subtract the work of
// building the frame and the functional members from the observed
// sequencer program. No second load, stack edit or return prediction.
inline SerialProgram
farReturnProgram(bool flags)
{
    return {flags ? 79u : 76u, 0, flags ? 53u : 10u,
            flags ? 87u : 89u,
            SerialProgram::Kind::FarReturn, flags ? 32u : 48u};
}

// A real change of direction invokes additional work. Updating DF
// to the same value uses the ordinary pipeline.
inline SerialProgram
directionTransition(bool set)
{
    // The narrow DF update drains the previous direction before its
    // sequencer runs. Cancelled packets consumed no execution lane in
    // the alternating STD/CLD controls.
    return {set ? 10u : 11u, set ? 10u : 9u, 2, 44,
            SerialProgram::Kind::Direction};
}

// The operand assist and the tiny-result assist have different bodies.
// Both restart through a three-slot non-MS entry and a single cancelled
// sequencer slot. The original DIVSD still owns the architectural result.
inline SerialProgram
divideAssistProgram(bool tiny)
{
    return {tiny ? 39u : 37u, 1, 3, 81,
            SerialProgram::Kind::FloatingPoint};
}

// Sequencer at the ROB head. The ordinary ISA operation remains
// responsible for the architectural outputs, serialization and refetch.
// Internal work is not a second functional instruction stream.
class SerialService
{
  public:
    struct Progress
    {
        unsigned delivered = 0, retired = 0;
        unsigned control = 0;
        unsigned dropped = 0, entry = 0;
        unsigned cancelled = 0;
        bool receiver = false;
        bool branchRedirect = false;
        bool active = false;
    };

    explicit SerialService(const SerialProgram &path)
        : plan(path), setup(plan.startup)
    {
        assert(plan.valid());
    }

    bool done() const
    {
        return elapsed == plan.compute && !actions && !retiring;
    }

    bool blocked() const { return setup != 0; }
    bool needsPort() const { return actions != 0; }

    // A retained packet prevents the next allocation even if its last
    // action finally wins a port later on this edge.
    bool allocationBlocked() const { return blocked() || needsPort(); }

    // The control store uses the ordinary integer cluster. A control
    // transfer, a field extract and a general ALU action do not share
    // the same choices. Recompute from grants, never from elapsed time:
    // a blocked action keeps its route until it actually executes.
    uint16_t portMask() const
    {
        assert(needsPort());
        constexpr uint16_t control = 1u << 6, extract = 1u << 1;
        constexpr uint16_t logical = (1u << 5) | (1u << 11);
        const auto index = executed - actions;
        switch (plan.kind) {
          case SerialProgram::Kind::Direction:
            return index % 2 == 0 ? control : extract | logical;
          case SerialProgram::Kind::FarReturn:
            return index % 3 == 0 ? extract : index % 3 == 1 ? control : logical;
          case SerialProgram::Kind::SystemCall:
          case SerialProgram::Kind::Exception: {
            // User-only #UD/#GP and #PF share a mix of transfers,
            // extracts and logical actions with fewer general ALU grants.
            constexpr uint16_t routes[] = {
                control, extract, logical, control, extract, logical, 1u << 0
            };
            return routes[index % std::size(routes)];
          }
          default:
            return 0;
        }
    }

    void grant()
    {
        assert(actions);
        --actions;
    }

    Progress advance()
    {
        assert(!done());
        Progress p;
        // A denied ALU grant holds the current packet. The next packet
        // cannot displace its still outstanding actions.
        if (actions)
            return p;
        // A lone slot can pair with the next packet. Drain a final
        // partial group as soon as the producer closes the stream.
        p.retired = retiring == 1 && elapsed < plan.compute ?
            0 : std::min(retiring, 2u);
        retiring -= p.retired;
        if (setup) {
            if (plan.kind == SerialProgram::Kind::FloatingPoint)
                p.entry = 1;
            if (plan.kind == SerialProgram::Kind::FarReturn) {
                p.active = true;
                p.control = 1;
            }
            --setup;
        } else if (elapsed < plan.compute) {
            p.active = true;
            p.branchRedirect = plan.kind == SerialProgram::Kind::Direction;
            // The control store normally alternates three- and two-slot
            // packets. Exception entry has its own width sequence.
            // Cancelled packets still consume allocation bandwidth.
            ++elapsed;
            const uint64_t total = uint64_t(plan.body) + plan.redirects;
            const uint64_t packets = (2 * total + 4) / 5;
            p.receiver = true;
            const auto next = plan.kind == SerialProgram::Kind::Exception ?
                delivered + plan.exceptionPacket[
                    (elapsed - 1) % std::size(plan.exceptionPacket)] :
                std::min(total, (5 * packetsDue(packets, total) + 1) / 2);
            const auto cancelled = delivered - useful;
            p.delivered = next - delivered;
            if (plan.kind == SerialProgram::Kind::FarReturn && !p.delivered) {
                // The descriptor check emits single control slots upstream
                // of RAT. The width sweep separates these from body packets:
                // RETF has 72 one-wide MS cycles but only ~17 one-wide RAT
                // cycles. A new group starts with a silent redirect edge.
                const auto groups = (total + 4) / 5;
                const auto duration = plan.compute;
                const auto group = (elapsed * groups - 1) / duration;
                p.control = elapsed != group * duration / groups + 1;
            }
            delivered = next;
            const auto accepted = next * plan.body / total;
            retiring += accepted - useful;
            useful = accepted;
            p.cancelled = next - useful - cancelled;
            // Only the first cancellation marks a dropped boundary.
            p.dropped = !cancelled && p.cancelled;
            const auto issued = plan.fixedActions ?
                useful * plan.fixedActions / plan.body : useful - useful / 16;
            actions = issued - executed;
            executed = issued;
        }
        return p;
    }

  private:
    uint64_t packetsDue(uint64_t packets, uint64_t total) const
    {
        // Both DIVSD assist bodies have six positive delivery runs
        // in the differential normal/subnormal controls. The longer
        // body fills more slots inside the same six runs.
        const uint64_t groups = plan.kind == SerialProgram::Kind::FloatingPoint ?
            6 : (total + 4) / 5;
        const auto duration = plan.compute;
        const auto group = (elapsed * groups - 1) / duration;
        const auto start = group * duration / groups;
        const auto end = (group + 1) * duration / groups;
        const auto first = start * packets / duration;
        const auto last = end * packets / duration;
        // Fill the end of each interval, at most one packet per
        // cycle. Waiting, contention and the final drain advance
        // independently of this producer clock.
        return last - std::min(last - first, end - elapsed);
    }

    SerialProgram plan;
    unsigned setup;
    unsigned elapsed = 0, actions = 0, retiring = 0;
    uint64_t delivered = 0, useful = 0, executed = 0;
};

} // namespace gem5::o3
#endif
