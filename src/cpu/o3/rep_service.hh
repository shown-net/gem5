// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_REP_SERVICE_HH__
#define __CPU_O3_REP_SERVICE_HH__

#include <algorithm>
#include <cstdint>

namespace gem5::o3
{

// Work of one REP MOVS/STOS transfer. Only the ordinary path iterates
// once per element. The functional ISA may split a transfer again at a
// page, cache line, alias or restart boundary.
struct RepService
{
    enum class Route { None, Scalar, Short, Masked, Lines, Empty };
    Route route = Route::None;
    bool copy = false, wide = false, backwards = false;
    uint64_t elements = 0;
    unsigned head = 0;

    static RepService
    select(bool copy, bool wide, uint64_t count, uint64_t source,
           uint64_t destination, bool reverse, bool shortString)
    {
        const bool scalar = reverse ||
            (wide && ((destination | (copy ? source : 0)) & 7));
        Route route;
        if (scalar)
            route = Route::Scalar;
        else if (wide && !count)
            route = Route::Empty;
        else if (!wide && count <= 128 && shortString)
            route = Route::Short;
        else if (count <= (wide ? 48 : 384))
            route = Route::Masked;
        else
            route = Route::Lines;
        return {route, copy, wide, reverse, count, unsigned(destination & 63)};
    }

    // Avoid wrapping an architectural RCX count in byte arithmetic.
    uint64_t pairs() const
    {
        const unsigned per = wide ? 16 : 128;
        return elements / per + (elements % per + head / (wide ? 8 : 1)) / per;
    }
    unsigned tail() const
    {
        return (head + (elements & 127) * (wide ? 8 : 1)) & 127;
    }
    unsigned groups() const
    {
        return std::max(wide ? 2u : 1u, unsigned(pairsWithoutHead()));
    }
    uint64_t iterations() const
    {
        switch (route) {
          case Route::Scalar: return elements;
          case Route::Short: return 2;
          case Route::Masked: return 2 * groups();
          case Route::Lines: return 2 + pairs() + (tail() ? 2 : 0);
          default: return 0;
        }
    }

    struct Traffic { uint64_t reads, writes; };
    Traffic traffic() const
    {
        // The masked template has three memory lanes even when only one
        // lane carries valid bytes. In line mode an initial pair and a
        // final store accompany the streaming pairs.
        uint64_t n = 0;
        switch (route) {
          case Route::Scalar: n = elements; break;
          case Route::Short: n = 3; break;
          case Route::Masked: n = 3 * groups(); break;
          case Route::Lines:
            n = 2 + 2 * pairs() + (tail() ? 3 : 0);
            return {copy ? n : 0, n + 1};
          default: break;
        }
        return {copy ? n : 0, n};
    }

    // In the scalar engine only the control path contributes multi-uop
    // groups. The data loop adds slots but no further heavy members.
    // Reverse byte strings have an extra setup above the short limit.
    bool longReverse() const
    {
        return backwards && !wide && elements > 128;
    }

    // Setup and address steering done on integer ports in addition to
    // the ordinary memory actions. Masked work advances in 128-byte
    // groups. Streaming pairs already have their own load/store actions.
    unsigned steeringActions() const
    {
        switch (route) {
          case Route::Empty: return copy ? 53 : 41;
          // Descending scalar strings have a setup even at RCX=0.
          // Charge it once, independently of ordinary data iterations.
          case Route::Scalar: return backwards ? control() : 0;
          case Route::Short: return copy ? 15 : 14;
          case Route::Masked:
            return (copy ? 30 : 26) + (wide ? (copy ? 15 : 8) : 0) +
                (groups() > 2 ? 8 : 0);
          case Route::Lines:
            return (copy ? 50 : 39) + (wide ? (copy ? 19 : 12) : 0) +
                (tail() ? (copy ? 13 : 9) : 0);
          default: return 0;
        }
    }

    // A calibrated budget of non-final slots in multi-uop groups, not
    // the number of functional microops in the ISA expansion. Drain it
    // only as the corresponding instruction retires. Masked bodies and
    // aligned line pairs have independent transfer slots.
    unsigned heavy() const
    {
        const unsigned wideSetup = wide ? (copy ? 17 : 12) : 0;
        switch (route) {
          case Route::Empty: return copy ? 39 : 32;
          case Route::Scalar:
            if (!backwards)
                return copy ? 25 : 21;
            if (!elements)
                return wide ? (copy ? 39 : 32) : (copy ? 25 : 21);
            if (wide)
                return copy ? 36 : 32;
            return (copy ? 22 : 19) + (longReverse() ? 9 : 0);
          case Route::Short: return copy ? 13 : 9;
          case Route::Masked:
            return (copy ? 34 : 29) + wideSetup +
                (groups() == 3 ? 9 : 0);
          case Route::Lines:
            return (copy ? 49 : 41) + wideSetup + (tail() ? 9 : 0) +
                (head ? 4 : 0);
          default: return 0;
        }
    }

    // Controller work beyond the members already present in the ROB.
    // Setup, masked progress and transitions use the same retirement
    // width as the instruction's data-carrying operations. A long
    // transfer does not pay setup again at every functional reselect.
    unsigned control() const
    {
        switch (route) {
          case Route::Empty: return copy ? 34 : 29;
          case Route::Scalar:
            if (!backwards)
                return 17;
            if (!elements)
                return wide ? (copy ? 34 : 29) : 20;
            if (wide)
                return copy ? 30 : 26;
            return (copy ? 16 : 13) + (longReverse() ? 9 : 0);
          case Route::Masked:
            return (groups() == 3 ? 27 : 22) +
                (wide ? (copy ? 17 : 12) : 0);
          case Route::Lines: {
            const unsigned startup = (copy ? 53 : 47) +
                (wide ? (copy ? 20 : 15) : 0);
            const unsigned suffix = tail() ?
                (copy ? 16 : 13) -
                (copy ? 2 : 1) * ((tail() + 63) / 64) : 0;
            // An unaligned prefix uses the functional three-fragment
            // template, which carries its own progress operations.
            return startup + suffix - (head ? (copy ? 10 : 8) : 0);
          }
          default: return 0;
        }
    }

  private:
    uint64_t pairsWithoutHead() const
    {
        const unsigned per = wide ? 16 : 128;
        return elements / per + (elements % per != 0);
    }
};

} // namespace gem5::o3
#endif
