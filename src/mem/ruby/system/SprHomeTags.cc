// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/system/SprHomeTags.hh"

#include <unordered_map>

#include "base/logging.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "sim/system.hh"

#if SPR_HOME_TAGS_MESIF
#include "mem/ruby/protocol/MESIF_Three_Level/L2Cache_DataEntry.hh"
#include "mem/ruby/protocol/MESIF_Three_Level/L2Cache_Entry.hh"
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "mem/ruby/structures/CacheMemory.hh"
#include "params/MESIF_Three_Level_L2Cache_Controller.hh"
#endif

namespace gem5::ruby
{

bool
snapshotSprHome(RubySystem &ruby, std::unordered_map<Addr, uint8_t> &tags)
{
#if SPR_HOME_TAGS_MESIF
    using namespace MESIF_Three_Level;
    if (!ruby.getProtocolInfo().isMesifThreeLevel() ||
        ruby.getBlockSizeBytes() != 64)
        return false;
    using Params = MESIF_Three_Level_L2Cache_ControllerParams;
    for (const auto &[id, controller] :
         ruby.m_abstract_controls.at(MachineType_L2Cache)) {
        auto &cache = *static_cast<const Params &>(
            controller->params()).L2cache;
        if (!cache.directorySize())
            continue;
        auto record = [&](Addr pa) {
            const auto *data =
                static_cast<const L2Cache_DataEntry *>(cache.lookup(pa));
            const auto *dir = static_cast<const L2Cache_Entry *>(
                cache.lookupDirectory(pa));
            if (!dir || !data || !data->getDataValid())
                return;
            const auto state = dir->getCacheState();
            const bool exclusive = state == L2Cache_State_MT;
            const bool stable = exclusive || state == L2Cache_State_SS ||
                                state == L2Cache_State_M;
            tags.emplace(pa >> 6, 1 | (data->getReused() << 1) |
                         (exclusive << 2) | (dir->getDirty() << 3) |
                         (!stable << 4));
        };
        for (int i = 0; i < cache.getNumBlocks(); ++i) {
            if (Addr pa = cache.getAddressAtIdx(i))
                record(pa);
        }
        record(0);
    }
    return true;
#else
    return false;
#endif
}

} // namespace gem5::ruby
