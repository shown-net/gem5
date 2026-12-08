/* Configurable line-address folding for a logical LLC bank and set. */
#ifndef __MEM_RUBY_COMMON_LLC_BANK_HASH_HH__
#define __MEM_RUBY_COMMON_LLC_BANK_HASH_HH__

#include "base/types.hh"

namespace gem5
{
namespace ruby
{

// This is an engineering approximation, not the hardware's disclosed hash.
// The mapping must be used for both bank selection and indexing inside that
// bank; requests, coherence tags, and writebacks retain their original address.
inline Addr
llcIndexLine(Addr line, unsigned shift1, unsigned shift2)
{
    Addr result = line;
    if (shift1)
        result ^= line >> shift1;
    if (shift2)
        result ^= line >> shift2;
    return result;
}

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_COMMON_LLC_BANK_HASH_HH__
