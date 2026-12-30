// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PHYSICAL_BYTE_COVERAGE_HH__
#define __CPU_O3_PHYSICAL_BYTE_COVERAGE_HH__

#include <algorithm>
#include <cassert>
#include <vector>

#include "base/bitfield.hh"
#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

// Only the stores actually encountered by this load can train its
// predictor. A translation check belongs to one data attempt instead:
// parking the load cancels that check, but keeps its prediction.
class LoadStoreChecks
{
  public:
    struct Check
    {
        InstSeqNum store;
        bool predicted = false;
        bool bypassed = false;
    };

    Check &record(InstSeqNum store)
    {
        for (auto &check : checks)
            if (check.store == store)
                return check;
        return checks.emplace_back(Check{store});
    }

    Check lookup(InstSeqNum store) const
    {
        for (const auto &check : checks)
            if (check.store == store)
                return check;
        return {store};
    }

    void cancelAttempt()
    {
        for (auto &check : checks)
            check.bypassed = false;
    }

    void clear() { checks.clear(); }

  private:
    std::vector<Check> checks;
};

// Scan live bytes from youngest to oldest. The original store width matters:
// a wide write partially hidden by a later one is not two half writes.
struct HalfStoreCoverage
{
    Addr start;
    unsigned size;
    uint64_t low = 0, high = 0, covered = 0;

    bool valid() const
    {
        return size >= 2 && size <= 64 && !(size & (size - 1)) &&
               !(start & (size - 1));
    }
    bool has(unsigned i) const { return covered & (uint64_t(1) << i); }
    bool take(unsigned i, Addr address, unsigned width, uint64_t producer)
    {
        assert(i < size && !has(i));
        const unsigned half = size / 2;
        const bool upper = i >= half;
        auto &source = upper ? high : low;
        if (width != half || address != start + (upper ? half : 0) ||
            !producer || (source && source != producer))
            return false;
        source = producer;
        covered |= uint64_t(1) << i;
        return true;
    }
    bool lowOnly() const
    {
        return low && !high && covered == mask(size / 2);
    }
    bool pair() const
    {
        return high && high < low && covered == mask(size);
    }
};

// Byte ownership in a committed line. The last write is also the youngest
// contributor. A second writer needs a byte map only if older bytes survive.
// Offsets and widths always describe the original access, not its live tail.
class StoreSources
{
  public:
    struct Source
    {
        uint64_t sequence;
        unsigned offset, width;

        bool
        covers(unsigned byte) const
        {
            return byte >= offset && byte - offset < width;
        }
    };

    void
    record(unsigned line_size, unsigned offset, unsigned width, uint64_t seq)
    {
        assert(width && offset + width <= line_size);
        assert(!last.width || last.sequence < seq);
        Source current{seq, offset, width};
        if (mixed.empty() && last.width &&
            (!current.covers(last.offset) ||
             !current.covers(last.offset + last.width - 1))) {
            mixed.resize(line_size);
            std::fill_n(mixed.begin() + last.offset, last.width, last);
        }
        if (!mixed.empty())
            std::fill_n(mixed.begin() + offset, width, current);
        last = current;
    }

    Source
    operator[](unsigned byte) const
    {
        if (!mixed.empty())
            return mixed[byte];
        return last.covers(byte) ? last : Source{};
    }

    uint64_t youngest() const { return last.sequence; }

  private:
    Source last{};
    std::vector<Source> mixed;
};

struct PhysicalLineCoverage
{
    Addr line;
    uint64_t bytes;

    using Lines = std::vector<PhysicalLineCoverage>;
    struct Match { bool overlap = false; bool uncovered = false; };

    bool operator==(const PhysicalLineCoverage &other) const
    { return line == other.line && bytes == other.bytes; }

    static Addr firstByte(const Lines &lines)
    {
        assert(!lines.empty() && lines.front().bytes);
        return lines.front().line + findLsbSet(lines.front().bytes);
    }

    static size_t byteCount(const Lines &lines)
    {
        size_t total = 0;
        for (const auto &entry : lines)
            total += popCount(entry.bytes);
        return total;
    }

    static bool
    contains(const Lines &producer, const Lines &consumer)
    {
        auto supplying = producer.begin();
        for (const auto &entry : consumer) {
            while (supplying != producer.end() && supplying->line < entry.line)
                ++supplying;
            if (supplying == producer.end() || supplying->line != entry.line ||
                (entry.bytes & ~supplying->bytes))
                return false;
        }
        return true;
    }

    static bool
    containsByte(const Lines &lines, Addr address)
    {
        const Addr line = address & ~Addr(63);
        auto it = std::lower_bound(lines.begin(), lines.end(), line,
            [](const auto &entry, Addr key) { return entry.line < key; });
        return it != lines.end() && it->line == line &&
            (it->bytes & (uint64_t(1) << (address & 63)));
    }

    static bool
    disjointWrite(const Lines &read, Addr line, Addr address, unsigned size,
                  const std::vector<bool> &enabled)
    {
        // Prove non-overlap only for a single complete line fragment.
        // A missing or ambiguous mask must retain the line conflict.
        if (read.size() != 1 || !read.front().bytes ||
            read.front().line != line || (address & ~Addr(63)) != line ||
            !size || size > 64 - (address & 63) ||
            (!enabled.empty() && enabled.size() != size))
            return false;
        const unsigned first = address & 63;
        for (unsigned i = 0; i < size; ++i) {
            if ((enabled.empty() || enabled[i]) &&
                (read.front().bytes & (uint64_t(1) << (first + i))))
                return false;
        }
        return true;
    }

    static bool
    intersects(const Lines &a, const Lines &b)
    {
        auto i = a.begin();
        auto j = b.begin();
        while (i != a.end() && j != b.end()) {
            if (i->line < j->line) {
                ++i;
            } else if (j->line < i->line) {
                ++j;
            } else {
                if (i->bytes & j->bytes)
                    return true;
                ++i;
                ++j;
            }
        }
        return false;
    }
    // Visit stores from youngest to oldest. The caller owns the coverage
    // masks indexed by the load's sorted line positions.
    static Match
    cover(const Lines &load, const Lines &store, std::vector<uint64_t> &covered)
    {
        assert(covered.size() == load.size());
        Match result;
        size_t i = 0, j = 0;
        while (i < load.size() && j < store.size()) {
            if (load[i].line < store[j].line) {
                ++i;
            } else if (store[j].line < load[i].line) {
                ++j;
            } else {
                const uint64_t overlap = load[i].bytes & store[j].bytes;
                result.overlap |= overlap != 0;
                result.uncovered |= (overlap & ~covered[i]) != 0;
                covered[i] |= overlap;
                ++i;
                ++j;
            }
        }
        return result;
    }
};

} // namespace gem5::o3
#endif
