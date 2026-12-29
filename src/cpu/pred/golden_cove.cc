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
    : ConditionalPredictor(p), paths(p.numThreads)
{
    const unsigned entries = p.pathCorrectionEntries;
    fatal_if(entries && (entries < 4 || entries > 4 * 65536 ||
                         (entries & (entries - 1))),
             "Path correction needs a power of two between 4 and 262144");
    corrections.resize(entries / 4);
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
    return {h->prediction, defaultLatency};
}

bool
GoldenCoveBP::predict(History &h, Addr pc, bool require_not_taken)
{
    h.prediction = base[pc & 8191] >= 2;
    std::array<Entry *, 3> hits{};
    for (unsigned b = 0; b < tables.size(); ++b) {
        auto &set = tables[b][h.index[b]];
        for (unsigned w = 0; w < set.size(); ++w) {
            auto &entry = set[w];
            if (entry.valid && entry.tag == h.tag[b]) {
                h.provider = b;
                h.way = w;
                h.prediction = entry.counter >= 2;
                hits[b] = &entry;
                break;
            }
        }
    }

    h.primary = h.prediction;
    Entry *match = nullptr;
    if (!corrections.empty()) {
        auto &row = corrections[h.correctionKey & (corrections.size() - 1)];
        for (auto &entry : row) {
            if (entry.valid && entry.tag == (h.correctionKey >> 16)) {
                match = &entry;
                // Only a saturated 3-bit counter overrides the primary.
                if (entry.counter == 0 || entry.counter == 7)
                    h.prediction = entry.counter == 7;
                break;
            }
        }
    }
    // A rejected late lookup must leave replacement state untouched.
    if (require_not_taken && h.prediction)
        return false;
    if (match)
        match->age = ++age;
    for (auto *entry : hits) {
        if (entry)
            entry->age = ++age;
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
    // Train only the original supplier. A displaced tagged match
    // must not train its replacement or the base by accident.
    if (h.provider < 0) {
        train(base[pc & 8191], taken);
    } else {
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
    if (h.primary != taken)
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
    age = 0;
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
                entry.age = ++age;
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
            entry.age = ++age;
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
            // A hot cyclic stream can evict both ways before either
            // becomes useful. Only consult longer banks for such conflicts.
            if (age - oldest->age >= protectReferences)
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
    victim->age = ++age;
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
