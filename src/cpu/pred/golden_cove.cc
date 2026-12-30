// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/pred/golden_cove.hh"

#include <algorithm>
#include <utility>

#include "base/logging.hh"

namespace gem5::branch_prediction
{
namespace
{

void
train(uint8_t &counter, bool taken, unsigned maximum = 3)
{
    counter = taken ? std::min<unsigned>(maximum, counter + 1) :
                      (counter ? counter - 1 : 0);
}

} // anonymous namespace

GoldenCoveBP::GoldenCoveBP(const GoldenCoveBPParams &p)
    : ConditionalPredictor(p), useAlternate(p.useAlternate),
      paths(p.numThreads), stats(this)
{
    const unsigned entries = p.pathCorrectionEntries;
    fatal_if(entries && (entries < 4 || entries > 4 * 65536 ||
                         (entries & (entries - 1))),
             "Path correction needs a power of two between 4 and 262144");
    corrections.resize(entries / 4);
    const unsigned n = p.baseHistoryEntries;
    fatal_if(n && (n & (n - 1)),
             "Base direction history needs a power of two entries");
    for (auto &bank : directionBanks)
        bank.resize(n, 15);
    const unsigned bits = p.baseHistoryBits;
    fatal_if(bits < 8 || bits > 32,
             "Base direction history must be between 8 and 32 bits");
    for (unsigned b = 1; b < directionMasks.size(); ++b) {
        const unsigned width = bits >> (directionMasks.size() - 1 - b);
        directionMasks[b] = UINT32_MAX >> (32 - width);
    }
    fatal_if(p.historyLengths.size() != lengths.size() ||
             p.historyLengths.back() != GoldenPath::MaxBits,
             "Golden Cove proxy requires three histories ending at 388 bits");
    for (unsigned i = 0; i < lengths.size(); ++i) {
        lengths[i] = p.historyLengths[i];
        fatal_if(!lengths[i] || lengths[i] > GoldenPath::MaxBits ||
                 (i && lengths[i] <= lengths[i - 1]),
                 "Invalid PHT history spans");
    }
    base.fill(1);
}

GoldenCoveBP::DirectionStats::DirectionStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(directionOutcomes, statistics::units::Count::get(),
               "Retired direction decisions by original source, actual "
               "direction, prediction and pre-training recheck"),
      ADD_STAT(directionProviders, statistics::units::Count::get(),
               "Original direction source versus pre-training source"),
      ADD_STAT(directionResidency, statistics::units::Count::get(),
               "Original direction source tag at retirement"),
      ADD_STAT(directionAllocations, statistics::units::Count::get(),
               "Promotion attempts by original primary and longer-bank match"),
      ADD_STAT(directionPlaceholders, statistics::units::Count::get(),
               "Retired conditionals with no direction lookup")
{
    const char *sources[] = {"base", "short", "medium", "long", "correction"};
    directionOutcomes.init(5, 8);
    directionProviders.init(5, 5);
    directionResidency.init(5, 4);
    directionAllocations.init(4, 3);
    for (unsigned i = 0; i < 5; ++i) {
        directionOutcomes.subname(i, sources[i]);
        directionProviders.subname(i, sources[i]);
        directionProviders.ysubname(i, sources[i]);
        directionResidency.subname(i, sources[i]);
        if (i < 4)
            directionAllocations.subname(i, sources[i]);
    }
    unsigned col = 0;
    for (auto label : {"notTakenBothCorrect", "notTakenRegressed",
                       "notTakenCorrected", "notTakenBothWrong",
                       "takenBothCorrect", "takenRegressed",
                       "takenCorrected", "takenBothWrong"})
        directionOutcomes.ysubname(col++, label);
    col = 0;
    for (auto label : {"untagged", "sameWay", "otherWay", "missing"})
        directionResidency.ysubname(col++, label);
    col = 0;
    for (auto label : {"noMatch", "longerMatch", "noLongerBank"})
        directionAllocations.ysubname(col++, label);
}

void
GoldenCoveBP::DirectionStats::observe(const History &h, const Selection &now,
                                     bool taken)
{
    // A saturated correction supplies the output even when it agrees
    // with the primary. Training still uses the original primary bank.
    const bool corrected = h.correctionWay >= 0;
    const unsigned primary = h.provider + 1;
    const unsigned correction = h.index.size() + 1;
    const unsigned source = corrected ? correction : h.supplier + 1;
    const unsigned current = now.overrides ? correction : now.supplier + 1;
    const unsigned outcome = 4 * taken + 2 * (h.prediction != taken) +
                             (now.prediction != taken);
    ++directionOutcomes[source][outcome];
    ++directionProviders[source][current];

    unsigned residency = 0;
    if (corrected || h.supplier >= 0) {
        const int original = corrected ? h.correctionWay : h.supplierWay;
        const int matching = corrected ? now.correctionHit :
                                         now.ways[h.supplier];
        residency = matching < 0 ? 3 : matching == original ? 1 : 2;
    }
    ++directionResidency[source][residency];
    if (h.primary != taken && h.prediction != taken) {
        // The primary row number is also the first eligible bank.
        const bool no_bank = primary == now.ways.size();
        const bool match = std::any_of(now.ways.begin() + primary,
            now.ways.end(), [](int way) { return way >= 0; });
        ++directionAllocations[primary][no_bank ? 2 : unsigned(match)];
    }
}

GoldenCoveBP::History *
GoldenCoveBP::capture(const GoldenPath &path, Addr pc, bool uncond)
{
    auto *h = new History;
    h->before = path;
    h->uncond = uncond;
    if (!uncond) {
        if (!corrections.empty())
            h->correctionKey = path.correctionKey(pc);
        for (unsigned b = 0; b < lengths.size(); ++b) {
            h->index[b] = path.conditionalIndex(pc, lengths[b], b == 0);
            h->tag[b] = path.conditionalTag(pc, lengths[b]);
        }
    }
    return h;
}

Prediction
GoldenCoveBP::lookup(ThreadID tid, Addr pc, void *&history)
{
    auto *h = capture(paths[tid], pc);
    history = h;
    predict(*h, pc, false);
    // The PC-indexed direction is available before tagged history
    // selection. A disagreement changes when the front end can steer,
    // without changing the selected direction or charging a squash.
    const bool late = !directionBanks.front().empty() &&
        (base[pc & 8191] >= 2) != h->prediction;
    return {h->prediction,
            late ? std::max(defaultLatency, Cycles(4)) : defaultLatency};
}

unsigned
GoldenCoveBP::directionIndex(Addr pc, const GoldenPath &path,
                             unsigned bank) const
{
    // A PC bias and four geometrically spaced direction histories. Keep
    // the measured taken-path folds of the tagged banks independent.
    const uint32_t bits = path.directionBits() & directionMasks[bank];
    const uint32_t key = pc ^ (pc >> 11) ^ bits ^ (bits >> 13) ^ (bits >> 23);
    return key & (directionBanks[bank].size() - 1);
}

int
GoldenCoveBP::directionSum(Addr pc, const GoldenPath &path) const
{
    int sum = 0;
    for (unsigned b = 0; b < directionBanks.size(); ++b)
        sum += 2 * directionBanks[b][directionIndex(pc, path, b)] - 31;
    return sum;
}

GoldenCoveBP::Selection
GoldenCoveBP::select(const History &h, Addr pc) const
{
    Selection result;
    result.primary = directionBanks.front().empty() ?
        base[pc & 8191] >= 2 : directionSum(pc, h.before) >= 0;
    int shorter = -1;
    bool alternate = result.primary;
    bool weak = false;
    for (unsigned b = 0; b < tables.size(); ++b) {
        const auto &set = tables[b][h.index[b]];
        for (unsigned w = 0; w < set.size(); ++w) {
            const auto &entry = set[w];
            if (entry.valid && entry.tag == h.tag[b]) {
                shorter = result.provider;
                alternate = result.primary;
                weak = entry.counter == 1 || entry.counter == 2;
                result.provider = b;
                result.ways[b] = w;
                result.primary = entry.counter >= 2;
                break;
            }
        }
    }

    result.weakDisagreement = useAlternate && weak &&
        alternate != result.primary;
    const bool useShorter = result.weakDisagreement &&
        preferShorter[result.provider] >= 8;
    result.supplier = useShorter ? shorter : result.provider;
    result.prediction = useShorter ? alternate : result.primary;
    if (!corrections.empty()) {
        const auto &row =
            corrections[h.correctionKey & (corrections.size() - 1)];
        for (unsigned w = 0; w < row.size(); ++w) {
            const auto &entry = row[w];
            if (entry.valid && entry.tag == (h.correctionKey >> 16)) {
                result.correctionHit = w;
                // Only a saturated 3-bit counter overrides the primary.
                if (entry.counter == 0 || entry.counter == 7) {
                    result.overrides = true;
                    result.prediction = entry.counter == 7;
                }
                break;
            }
        }
    }
    return result;
}

bool
GoldenCoveBP::predict(History &h, Addr pc, bool require_not_taken)
{
    const auto hit = select(h, pc);
    h.provider = hit.provider;
    h.way = hit.provider < 0 ? -1 : hit.ways[hit.provider];
    h.supplier = hit.supplier;
    h.supplierWay = hit.supplier < 0 ? -1 : hit.ways[hit.supplier];
    h.weakDisagreement = hit.weakDisagreement;
    h.primary = hit.primary;
    h.prediction = hit.prediction;
    h.correctionWay = hit.overrides ? hit.correctionHit : -1;
    // A rejected late lookup must leave replacement state untouched.
    if (require_not_taken && h.prediction)
        return false;
    h.queried = true;
    if (hit.correctionHit >= 0) {
        auto &row = corrections[h.correctionKey & (corrections.size() - 1)];
        row[hit.correctionHit].age = ++age;
    }
    for (unsigned b = 0; b < tables.size(); ++b) {
        if (hit.ways[b] >= 0)
            tables[b][h.index[b]][hit.ways[b]].age = ++age;
    }
    return true;
}

std::shared_ptr<const void>
GoldenCoveBP::pathSnapshot(ThreadID tid) const
{
    return std::make_shared<const GoldenPath>(paths[tid]);
}

bool
GoldenCoveBP::lookupNotTakenSnapshot(
        const std::shared_ptr<const void> &snapshot, Addr pc, void *&history)
{
    if (!snapshot)
        return false;
    auto *h = capture(*static_cast<const GoldenPath *>(snapshot.get()), pc);
    if (!predict(*h, pc, true)) {
        delete h;
        return false;
    }
    history = h;
    return true;
}

void
GoldenCoveBP::branchPlaceholder(ThreadID tid, Addr pc, bool uncond,
                                void *&history)
{
    history = capture(paths[tid], pc, uncond);
}

void
GoldenCoveBP::updateHistories(ThreadID tid, Addr pc, bool uncond,
        bool taken, Addr target, const StaticInstPtr &inst, void *&history)
{
    if (!history)
        history = capture(paths[tid], pc, uncond);
    auto *h = static_cast<History *>(history);
    h->uncond = uncond;
    if (!uncond)
        paths[tid].observeDirection(taken);
    if (taken)
        paths[tid].append(pc, target);
}

void GoldenCoveBP::squash(ThreadID tid, void *&history)
{
    if (!history) return;
    auto *h = static_cast<History *>(history);
    paths[tid] = h->before;
    delete h;
    history = nullptr;
}

void GoldenCoveBP::update(ThreadID tid, Addr pc, bool taken, void *&history,
        bool squashed, const StaticInstPtr &inst, Addr target)
{
    if (!history) return;
    auto *h = static_cast<History *>(history);
    if (squashed) {
        paths[tid] = h->before;
        if (!h->uncond)
            paths[tid].observeDirection(taken);
        if (taken)
            paths[tid].append(pc, target);
        return;
    }
    if (!h->uncond)
        resolve(pc, *h, taken);
    delete h;
    history = nullptr;
}

void
GoldenCoveBP::resolve(Addr pc, const History &h, bool taken)
{
    // Replay only the table lookup with the original indices and tags.
    // This branch has not trained any counter or allocated an entry yet.
    if (h.queried)
        stats.observe(h, select(h, pc), taken);
    else
        ++stats.directionPlaceholders;

    // Learn the choice from the prediction-time disagreement, even when
    // the longest match has since been displaced. Always train that
    // original match if it survives, so a weak entry can gain confidence.
    if (h.weakDisagreement)
        train(preferShorter[h.provider], h.primary != taken, 15);
    if (!directionBanks.front().empty()) {
        // Train only on a wrong or low-margin base response. The
        // original history selects the counters, even after a recovery.
        const int score = directionSum(pc, h.before);
        if ((taken ? score : -score) < 18) {
            for (unsigned b = 0; b < directionBanks.size(); ++b)
                train(directionBanks[b][directionIndex(pc, h.before, b)],
                      taken, 31);
        }
    }
    if (h.provider < 0 || !directionBanks.front().empty())
        train(base[pc & 8191], taken);
    if (h.provider >= 0) {
        const auto bank = h.provider;
        auto &e = tables[bank][h.index[bank]][h.way];
        if (e.valid && e.tag == h.tag[bank])
            train(e.counter, taken);
    }
    if (!corrections.empty())
        trainCorrection(h, taken);
    if (h.primary != taken && h.prediction != taken)
        allocate(h, taken);
}

void
GoldenCoveBP::trainCorrection(const History &h, bool taken)
{
    // Recheck the tag at retirement. A different dynamic instance may
    // have installed this same context since the speculative lookup.
    auto &row = corrections[h.correctionKey & (corrections.size() - 1)];
    const uint16_t tag = h.correctionKey >> 16;
    Entry *victim = &row.front();
    for (auto &entry : row) {
        if (entry.valid && entry.tag == tag) {
            train(entry.counter, taken, 7);
            return;
        }
        if (entry.age < victim->age)
            victim = &entry;
    }
    if (h.primary != taken && h.prediction != taken)
        *victim = {true, tag, uint8_t(taken ? 4 : 3), ++age};
}

void
GoldenCoveBP::allocate(const History &h, bool taken)
{
    // An older in-flight branch may already have installed this tag.
    // Prefer an empty way, then the shortest eligible history.
    Entry *victim = nullptr;
    uint16_t victim_tag = 0;
    for (unsigned b = h.provider + 1; b < tables.size(); ++b) {
        auto &row = tables[b][h.index[b]];
        if (std::any_of(row.begin(), row.end(), [&](const Entry &e) {
                return e.valid && e.tag == h.tag[b];
            }))
            continue;
        auto where = std::min_element(row.begin(), row.end(),
            [](const Entry &a, const Entry &b) {
                if (a.valid != b.valid)
                    return !a.valid;
                return a.age < b.age;
            });
        if (!victim || !where->valid) {
            victim = &*where;
            victim_tag = h.tag[b];
        }
        if (!where->valid)
            break;
    }

    if (victim)
        *victim = {true, victim_tag, uint8_t(taken ? 2 : 1), ++age};
}

GoldenCoveIndirectPredictor::GoldenCoveIndirectPredictor(
        const GoldenCoveIndirectPredictorParams &p)
    : IndirectPredictor(p), protectReferences(p.protectReferences),
      paths(p.numThreads), userMode(p.numThreads, false)
{}

void GoldenCoveIndirectPredictor::reset()
{
    for (auto &h : paths) h.reset();
    for (auto &bank : tables)
        for (auto &set : bank)
            for (auto &e : set) e = Entry{};
    siteReferences.fill(0);
    age = 0;
}

void
GoldenCoveIndirectPredictor::touch(Entry &entry, Addr pc)
{
    // Replacement order is global. Measure protection using the
    // references to a group of dispatch blocks, so interleaved sites
    // need not evict one another before a target can recur.
    entry.site = (pc ^ (pc >> 6) ^ (pc >> 10)) & (siteReferences.size() - 1);
    entry.lastUse = ++siteReferences[entry.site];
    entry.age = ++age;
}

const PCStateBase *
GoldenCoveIndirectPredictor::lookup(ThreadID tid, InstSeqNum sn, Addr pc,
                                    void *&history)
{
    auto *h = new History;
    h->before = paths[tid];
    h->pc = pc;
    h->user = userMode[tid];
    h->indirect = true;
    history = h;
    // Static thread and privilege tags approximate prediction domains.
    // Effective IBRS, STIBP and BHI controls remain unmodeled.
    const Entry *provider = nullptr;
    for (unsigned b = 0; b < lengths.size(); ++b) {
        const auto idx = h->before.indirectIndex(lengths[b]);
        const auto wanted = h->before.indirectTag(pc, lengths[b]);
        for (auto &entry : tables[b][idx]) {
            if (entry.target && entry.tag == wanted &&
                entry.thread == tid && entry.user == h->user) {
                h->provider = b;
                provider = &entry;
                touch(entry, pc);
                break;
            }
        }
    }
    if (provider)
        h->predicted.reset(provider->target->clone());
    return h->predicted.get();
}

std::shared_ptr<const void>
GoldenCoveIndirectPredictor::pathSnapshot(ThreadID tid) const
{
    return std::make_shared<const GoldenPath>(paths[tid]);
}

bool
GoldenCoveIndirectPredictor::notTakenSnapshot(ThreadID tid, Addr pc,
        const std::shared_ptr<const void> &snapshot, void *&history)
{
    if (!snapshot) return false;
    auto *h = new History;
    h->before = *static_cast<const GoldenPath *>(snapshot.get());
    h->pc = pc;
    h->user = userMode[tid];
    history = h;
    return true;
}

void GoldenCoveIndirectPredictor::update(ThreadID tid, InstSeqNum sn,
        Addr pc, bool squash, bool taken, const PCStateBase &target,
        BranchType type, void *&history)
{
    if (!history) {
        auto *h = new History;
        h->before = paths[tid];
        h->pc = pc;
        h->user = userMode[tid];
        history = h;
    }
    auto *h = static_cast<History *>(history);
    if (squash) paths[tid] = h->before;
    h->indirect = type == BranchType::IndirectCond ||
                  type == BranchType::IndirectUncond ||
                  type == BranchType::CallIndirect;
    h->taken = taken;
    // With no matching path entry, the BTB may already supply the
    // required target. Remember that prediction so only a subsequent
    // correction consumes space in the path-indexed predictor.
    if (h->indirect && taken && !squash && !h->predicted)
        set(h->predicted, target);
    // A late redirect can replace the initial BTB prediction. Keep the
    // provider snapshot intact until the architectural outcome is known.
    if (h->indirect && taken && (!h->predicted || *h->predicted != target))
        set(h->correction, target);
    else
        h->correction.reset();
    if (taken)
        paths[tid].append(pc, target.instAddr());
}

void GoldenCoveIndirectPredictor::squash(ThreadID tid, InstSeqNum sn, void *&history)
{
    if (!history) return;
    auto *h = static_cast<History *>(history);
    paths[tid] = h->before;
    delete h;
    history = nullptr;
}

void
GoldenCoveIndirectPredictor::train(ThreadID tid, const History &h,
                                    unsigned bank,
                                    const PCStateBase &target, bool allocate)
{
    Entry *victim = nullptr;
    uint16_t victimTag = 0;
    for (unsigned b = bank; b < lengths.size(); ++b) {
        const auto length = lengths[b];
        auto &row = tables[b][h.before.indirectIndex(length)];
        const auto tag = h.before.indirectTag(h.pc, length);
        for (auto &entry : row) {
            if (!entry.target || entry.tag != tag || entry.thread != tid ||
                entry.user != h.user)
                continue;
            const bool correct = *entry.target == target;
            if (!correct && !entry.confident)
                set(entry.target, target);
            entry.confident = correct;
            // The lookup already counted this reference. Only a
            // promotion which races a matching fill is a new touch.
            if (allocate)
                touch(entry, h.pc);
            return;
        }

        // The original supplier may no longer be resident.
        if (!allocate)
            return;
        auto oldest = std::min_element(row.begin(), row.end(),
            [](const Entry &a, const Entry &b) { return a.age < b.age; });
        if (!victim) {
            victim = &*oldest;
            victimTag = tag;
            // First seek an unused way in a longer bank for a recent
            // target. A full chain still replaces its first candidate.
            if (siteReferences[oldest->site] - oldest->lastUse >=
                protectReferences)
                break;
        }
        if (!oldest->target) {
            victim = &*oldest;
            victimTag = tag;
            break;
        }
    }

    assert(victim);
    victim->tag = victimTag;
    victim->thread = tid;
    victim->user = h.user;
    victim->confident = false;
    touch(*victim, h.pc);
    set(victim->target, target);
}

void
GoldenCoveIndirectPredictor::commit(ThreadID tid, InstSeqNum sn,
                                    void *&history)
{
    std::unique_ptr<History> h(static_cast<History *>(history));
    history = nullptr;
    if (!h->indirect || !h->taken)
        return;

    // A miss has two independent effects. Train the supplier even when
    // promoting the path, so an error cannot persist indefinitely while
    // the longer bank races for space.
    const auto &actual = h->correction ? *h->correction : *h->predicted;
    if (h->provider >= 0)
        train(tid, *h, h->provider, actual, false);

    const unsigned next = h->provider + 1;
    if (h->correction && next < lengths.size())
        train(tid, *h, next, actual, true);
}
}
