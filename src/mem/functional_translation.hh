// Request-local translation timing facts.
#ifndef __MEM_FUNCTIONAL_TRANSLATION_HH__
#define __MEM_FUNCTIONAL_TRANSLATION_HH__

#include <memory>

#include "base/extensible.hh"

namespace gem5
{
class Request;

// A delayed STLB hit is not a second-level miss.
class TranslationMissExtension
    : public Extension<Request, TranslationMissExtension>
{
  public:
    bool stlbHit = false, stlbJoinedHit = false;
    bool stlbMiss = false;
    // Request-local walker roles; a retried fragment can observe both.
    bool stlbWalkLeader = false;
    bool stlbWalkFollower = false;
    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<TranslationMissExtension>(*this);
    }
};

} // namespace gem5
#endif
