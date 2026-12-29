// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstring>
#include <string>
#include <vector>

#include "arch/x86/warmup.hh"
#include "base/loader/image_file_data.hh"

namespace gem5::X86ISA::warmup
{

class TraceFile
{
    loader::ImageFileData file;

    template<class T>
    T
    read(size_t offset) const
    {
        T value;
        std::memcpy(&value, file.data() + offset, sizeof(value));
        return value;
    }

  public:
    Header header;

    TraceFile(const std::string &path, const std::string &identity)
        : file(path, false)
    {
        fatal_if(file.len() < sizeof(Header), "Truncated warmup header");
        header = read<Header>(0);
        auto n = file.len() - sizeof(Header);
        fatal_if(identity.size() != 32 ||
                 std::memcmp(header.identity, identity.data(), 32) ||
                 !header.words || header.words > n / 8,
                 "Invalid warmup identity or history size");
        n -= header.words * 8;
        fatal_if(n % 16 || !header.targets || header.targets > n / 16 ||
                 header.signatures != n / 16 - header.targets,
                 "Invalid warmup target section");
    }

    uint64_t word(size_t i) const
    {
        return read<uint64_t>(sizeof(Header) + i * 8);
    }

    Target target(size_t i) const
    {
        return read<Target>(sizeof(Header) + header.words * 8 + i * 16);
    }

    std::vector<Observation>
    observations(const std::string &path) const
    {
        if (path.empty())
            return {};
        loader::ImageFileData src(path, false);
        // The collector checks the frequency against the selected point.
        constexpr size_t prefix = 48;
        fatal_if(src.len() < prefix ||
                 std::memcmp(src.data(), header.identity, 32),
                 "Observations belong to another START");
        uint64_t count;
        std::memcpy(&count, src.data() + 40, sizeof(count));
        const auto n = src.len() - prefix;
        fatal_if(n % 16 || count != n / 16 || count > header.targets * 2,
                 "Invalid warmup observations");
        std::vector<Observation> rows(count);
        if (count)
            std::memcpy(rows.data(), src.data() + prefix, n);
        for (const auto &[i, tier] : rows) {
            fatal_if(i >= header.targets || tier > Tier::Stlb ||
                     !(target(i).key &
                       (tier <= Tier::LLC ? DataProbe : ReadProbe)),
                     "Ineligible warmup observation");
        }
        return rows;
    }
};

} // namespace gem5::X86ISA::warmup
