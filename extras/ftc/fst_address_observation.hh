// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_ADDRESS_OBSERVATION_HH__
#define __CPU_O3_PROBE_FST_ADDRESS_OBSERVATION_HH__

#include <array>
#include <cstdio>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "mem/functional/fst_container_output.hh"
#include "fst_dynamic_translation_writer.hh"

namespace gem5::o3
{

// The virtual-page dictionary identifies observed 4 KiB mappings by the
// retirement address space. Dynamic bindings separately carry translation
// geometry and, when selected, the translation origin.
class FstAddressObservation
{
    struct Header
    {
        char magic[8] = "FSTVMP1";
        uint32_t version = 1, header_size = 48, entry_size = 32, core = 0;
        uint64_t records = 0, entries = 0;
        uint32_t page_offset_bits = 12, reserved = 0;
    };

    struct Entry
    {
        uint32_t token, flags;
        uint64_t first_ordinal, virtual_page, physical_page;
    };

    static_assert(sizeof(Header) == 48 && sizeof(Entry) == 32);
    static constexpr uint32_t PhysicalPageValid = 1;
    static constexpr uint64_t PageBytes = 4096;
    static constexpr uint32_t TokenLimit = uint32_t{1} << 31;

    const std::string path;
    const unsigned core;
    fastsim::fst::DynamicTranslationWriter translations;
    std::map<std::tuple<uint64_t, uint64_t, uint64_t>, uint32_t> tokens;
    std::vector<Entry> entries;

  public:
    static constexpr uint64_t TokenFeature = 1;
    static constexpr uint16_t TokenFlag = uint16_t{1} << 15;

    FstAddressObservation(const std::string &fst_path, unsigned core_id,
                          bool origins,
                          const std::array<uint8_t, 32> &policy)
        : path(fst_path + ".vmap"), core(core_id),
          translations(fst_path + ".xlat.gz", core, origins, policy)
    {}

    uint32_t
    token(uint64_t ordinal, uint64_t asid, uint64_t va, uint64_t pa,
          uint32_t size)
    {
        const auto offset = va % PageBytes;
        if (!size || size > PageBytes - offset || pa % PageBytes != offset)
            return 0;

        const auto vpage = va / PageBytes;
        const auto ppage = pa / PageBytes;
        const auto identity = std::make_tuple(asid, vpage, ppage);
        const auto old = tokens.find(identity);
        if (old != tokens.end())
            return old->second;
        if (entries.size() + 1 >= TokenLimit)
            throw std::runtime_error("FST virtual-page token space exhausted");

        const auto next = uint32_t(entries.size() + 1);
        tokens.emplace(identity, next);
        entries.push_back({next, PhysicalPageValid, ordinal, vpage, ppage});
        return next;
    }

    void
    observe(uint64_t ordinal, const void *record, uint32_t token,
            uint64_t asid, uint64_t va, uint32_t size,
            const std::vector<fastsim::fst::TranslationFragment> &fragments,
            bool discontiguous)
    {
        translations.observe(ordinal, record, token, asid, va, size,
                             fragments, discontiguous);
    }

    void
    finish(uint64_t records, uint64_t stream_hash)
    {
        translations.finish(records, stream_hash);
        // Neither the collected requests nor their first reuse certifies the
        // earlier initial or measurement-boundary PTE state of every process.
        using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
        File file(fastsim::fst::capture::open(path), &std::fclose);
        Header header;
        header.core = core;
        header.records = records;
        header.entries = entries.size();
        if (std::fwrite(&header, sizeof(header), 1, file.get()) != 1 ||
            std::fwrite(entries.data(), sizeof(Entry), entries.size(),
                        file.get()) != entries.size())
            throw std::runtime_error("cannot write FST virtual-page map");
        if (std::fclose(file.release()) != 0)
            throw std::runtime_error("cannot close FST virtual-page map");
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_PROBE_FST_ADDRESS_OBSERVATION_HH__
