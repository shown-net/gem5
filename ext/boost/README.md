# Boost.Ext SML

The [gem5 SML extension](../../src/base/sml/machine.hh) uses the single header from [Boost.Ext SML](https://github.com/boost-ext/sml/tree/d2a7ec11313a977bcc5b8d20cde42b77341eae70)
at revision `d2a7ec11313a977bcc5b8d20cde42b77341eae70` (1.2.0).
`sml.hpp` is the unmodified upstream `include/boost/sml.hpp`.
`LICENSE.md` is the upstream Boost Software License 1.0.
The gem5 build already includes `ext/` on the header search path.
No external checkout or generated code is required. See [time advancement](../../docs/spr/doc/timing.md) for how gem5 schedules work and [operand readiness](../../docs/spr/doc/scheduler.md) for an O3 state machine.
