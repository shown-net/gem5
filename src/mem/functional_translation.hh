/* Functional translation observations only; never alter target behavior. */
#ifndef __MEM_FUNCTIONAL_TRANSLATION_HH__
#define __MEM_FUNCTIONAL_TRANSLATION_HH__

#include <memory>
#include <vector>

#include "base/extensible.hh"
#include "mem/translation_facts.hh"

namespace gem5
{
class Request;

// Request-local timing facts, kept separate from the serialized functional
// translation mapping. A delayed STLB hit is not a second-level miss.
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

inline void
beginFunctionalTranslationWalk(TranslationMapping &mapping,
                               uint64_t root)
{
    mapping = {};
    mapping.walk_root = root;
    mapping.flags = kTranslationPathKnown;
}

inline void
recordFunctionalTranslationPte(TranslationMapping &mapping,
                               uint64_t address)
{
    if (mapping.levels < mapping.pte_addresses.size()) {
        mapping.pte_addresses[mapping.levels++] = address;
    } else {
        mapping.flags &= ~kTranslationPathKnown;
    }
}

inline void
completeFunctionalTranslationLeaf(TranslationMapping &mapping,
    uint64_t virtual_base, uint64_t physical_base, unsigned page_bits,
    bool global)
{
    mapping.virtual_base = virtual_base;
    mapping.physical_base = physical_base;
    mapping.page_bits = page_bits;
    mapping.flags |= kTranslationLeafKnown;
    mapping.flags &= ~kTranslationGlobal;
    if (global)
        mapping.flags |= kTranslationGlobal;
}

class FunctionalTranslationExtension
    : public Extension<Request, FunctionalTranslationExtension>
{
  public:
    TranslationFragment fragment;

    std::unique_ptr<ExtensionBase>
    clone() const override
    {
        return std::make_unique<FunctionalTranslationExtension>(*this);
    }
};

// Called only by a successful source translation/finalization branch.
// Preserve real paged leaf/path facts while recording encoded request PA.
template <class RequestPointer>
inline void
recordFunctionalSpecialTranslation(const RequestPointer &request,
    TranslationKind kind, uint64_t address_space_id)
{
    // KVM MMIO requests are physical-only; observation must not require a VA.
    if (!request->hasVaddr())
        return;
    auto *extension = request->template borrowExtension<
        FunctionalTranslationExtension>();
    if (!extension)
        return;
    auto &fragment = extension->fragment;
    auto &mapping = fragment.mapping;
    fragment.virtual_address = request->getVaddr();
    fragment.physical_address = request->getPaddr();
    fragment.size = request->getSize();
    if (!(mapping.flags & kTranslationLeafKnown)) {
        mapping = {};
        mapping.virtual_base = request->getVaddr() & ~uint64_t(4095);
    }
    mapping.kind = kind;
    mapping.address_space_id = address_space_id;
    mapping.request_physical_base = request->getPaddr();
    mapping.request_virtual_base = request->getVaddr();
}

// Called in request order after translation completion, including NO_ACCESS.
// Missing observation remains an explicit unknown fragment with actual VA/PA.
template <class RequestPointer>
inline void
appendFunctionalTranslation(const RequestPointer &request,
    std::vector<TranslationFragment> &fragments)
{
    const auto *extension = request->template borrowExtension<
        FunctionalTranslationExtension>();
    if (extension && extension->fragment.size) {
        fragments.push_back(extension->fragment);
    } else {
        TranslationFragment fragment;
        fragment.virtual_address = request->getVaddr();
        fragment.physical_address = request->getPaddr();
        fragment.size = request->getSize();
        fragments.push_back(fragment);
    }
}
} // namespace gem5
#endif
