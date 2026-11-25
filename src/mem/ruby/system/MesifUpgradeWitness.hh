// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_SYSTEM_MESIF_UPGRADE_WITNESS_HH__
#define __MEM_RUBY_SYSTEM_MESIF_UPGRADE_WITNESS_HH__

#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "base/logging.hh"
#include "base/statistics.hh"
#include "mem/request.hh"
#include "mem/ruby/common/MachineID.hh"

namespace gem5::ruby
{

/** Passive trace of the first upgrade of each line in a directed probe. */
class MesifUpgradeWitness : public statistics::Group
{
    struct Entry
    {
        MachineID writer{};
        uint64_t upgrade = 0;
        uint64_t grant = 0;
        uint64_t lastPeer = 0;
        uint64_t gets = 0;
        int expectedPeers = -1;
        int seenPeers = 0;
    };

    const Addr base;
    const unsigned blockBytes;
    const Addr storePc;
    const Addr loadPc;
    std::vector<std::optional<Addr>> targets;
    std::unordered_map<Addr, Entry> lines;
    uint64_t ordinal = 0;
    statistics::Vector upgrade, grant, lastAck, firstGets, peerCount;

    Entry &
    entry(Addr address)
    {
        auto [it, inserted] = lines.try_emplace(address);
        fatal_if(inserted && lines.size() > targets.size(),
                 "MESIF upgrade witness exceeded its declared line count");
        return it->second;
    }

  public:
    MesifUpgradeWitness(statistics::Group *parent, Addr first, size_t count,
                        unsigned block_bytes, Addr writer_pc, Addr reader_pc)
        : Group(parent, "mesifUpgradeWitness"), base(first),
          blockBytes(block_bytes), storePc(writer_pc), loadPc(reader_pc),
          targets(count),
          ADD_STAT(upgrade, "Ordinal of first writer upgrade"),
          ADD_STAT(grant, "Ordinal of first home Grant received by writer"),
          ADD_STAT(lastAck, "Ordinal of final sharer ACK received by writer"),
          ADD_STAT(firstGets, "Ordinal of first competing GETS seen at home"),
          ADD_STAT(peerCount, "Sharer ACKs expected for the first upgrade")
    {
        upgrade.init(count);
        grant.init(count);
        lastAck.init(count);
        firstGets.init(count);
        peerCount.init(count);
    }

    void
    noteUpgrade(Addr address, const RequestPtr &request, MachineID writer)
    {
        if (!request || !request->hasPC() || request->getPC() != storePc)
            return;
        auto &line = entry(address);
        if (!line.upgrade) {
            line.upgrade = ++ordinal;
            line.writer = writer;
        }
    }

    void
    noteAck(Addr address, MachineID receiver, bool from_home, int count)
    {
        const auto it = lines.find(address);
        if (it == lines.end())
            return;
        auto &line = it->second;
        if (!line.upgrade || receiver != line.writer ||
            (line.grant && line.seenPeers == line.expectedPeers))
            return;
        if (from_home && !line.grant) {
            line.grant = ++ordinal;
            // The Grant encodes the sharer ACK count as a negative value.
            line.expectedPeers = -count;
        } else if (!from_home && count > 0) {
            line.lastPeer = ++ordinal;
            line.seenPeers += count;
        }
    }

    void
    noteRead(Addr address, const RequestPtr &request)
    {
        if (!request || !request->hasPC() || request->getPC() != loadPc ||
            !request->hasVaddr() || request->getVaddr() < base)
            return;
        const Addr offset = request->getVaddr() - base;
        const size_t index = offset / blockBytes;
        if (offset % blockBytes || index >= targets.size() || targets[index])
            return;
        targets[index] = address;
        entry(address).gets = ++ordinal;
    }

    void
    preDumpStats() override
    {
        for (size_t i = 0; i < targets.size(); ++i) {
            if (!targets[i])
                continue;
            const auto &line = lines.at(*targets[i]);
            upgrade[i] = line.upgrade;
            grant[i] = line.grant;
            lastAck[i] = line.seenPeers == line.expectedPeers ?
                         line.lastPeer : 0;
            firstGets[i] = line.gets;
            peerCount[i] = line.grant ? line.expectedPeers : 0;
        }
        statistics::Group::preDumpStats();
    }
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_SYSTEM_MESIF_UPGRADE_WITNESS_HH__
