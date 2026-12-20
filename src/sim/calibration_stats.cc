// SPDX-License-Identifier: BSD-3-Clause
#include "sim/calibration_stats.hh"

#include <charconv>
#include <chrono>
#include <ctime>
#include <initializer_list>
#include <set>
#include <string_view>
#include <unordered_set>

#include "base/logging.hh"
#include "base/statistics.hh"
#include "base/stats/info.hh"
#include "sim/cur_tick.hh"
#include "sim/root.hh"

namespace gem5::statistics
{
namespace
{

using HostClock = std::chrono::steady_clock;

CalibrationCapture capture;
std::unordered_set<std::string> disabledStats;
std::unordered_set<int> sampledCpus;
unsigned remaining = 0;
HostClock::time_point hostStart;
std::clock_t hostCpuStart;
bool complete = false;

bool
hasSuffix(std::string_view name,
          std::initializer_list<std::string_view> suffixes)
{
    for (const auto suffix : suffixes) {
        if (name.ends_with(suffix))
            return true;
    }
    return false;
}

bool
usesEndValue(std::string_view name)
{
    return name == "simFreq" || name == "finalTick" ||
        name.find(".tma.") != std::string_view::npos ||
        name.find(".linuxService.") != std::string_view::npos ||
        hasSuffix(name, {
            ".clk_domain.clock", ".modelSplitResourceLive",
            ".FERRER_COHERENCE.memoryPending",
            ".FERRER_COHERENCE.invalidationPending",
            ".FERRER_COHERENCE.getXPending", ".FERRER_COHERENCE.getSPending",
            ".CYCLE_ACTIVITY.outstandingLoads",
            ".CYCLE_ACTIVITY.outstandingL1Misses",
            ".CYCLE_ACTIVITY.outstandingL2Misses",
            ".CYCLE_ACTIVITY.outstandingL3Misses",
            ".fetch.modelIcacheDataStallActive",
            ".OFFCORE_REQUESTS_OUTSTANDING.currentDemandCodeReads",
            ".OFFCORE_REQUESTS_OUTSTANDING.currentDataAndWalk",
            ".OFFCORE_REQUESTS_OUTSTANDING.currentDemandDataReads",
            ".currentDemandRfos", ".dataFillDemandWaitFullActive",
            ".UNC_CHA_TOR_OCCUPANCY.modelCurrentCode",
            ".UNC_CHA_TOR_OCCUPANCY.modelCurrentRfo",
            ".UNC_CHA_TOR_OCCUPANCY.modelCurrentPrefetchw",
            ".UNC_CHA_TOR_OCCUPANCY.modelCurrent",
            ".queuedLeaders", ".activeLeaders", ".lsq0.addressReadLive",
            ".storeAdmissionLogicalLive", ".ntWcSlotsLive", ".ntInFlightLive",
            ".RS.modelEmptyActive"
        });
}

bool
requiresMesif(std::string_view name)
{
    for (const auto group : {
            ".UNC_CHA_REQUESTS.", ".UNC_CHA_TOR_INSERTS.",
            ".UNC_CHA_TOR_OCCUPANCY.", ".CORE_SNOOP_RESPONSE.",
            ".OFFCORE_REQUESTS.", ".OFFCORE_REQUESTS_OUTSTANDING.",
            ".OCR.DEMAND_CODE_RD.", ".OCR.DEMAND_DATA_RD.",
            ".L2_LINES_OUT.", ".L2_TRANS."}) {
        if (name.find(group) != std::string_view::npos)
            return true;
    }
    if (name.find(".OCR.DEMAND_RFO.") != std::string_view::npos) {
        return !hasSuffix(name, {
            ".ANY_RESPONSE", ".unknownResponse", ".noDataResponse",
            ".llcLookupUnknown"
        });
    }
    return hasSuffix(name, {
        ".llcAbsentFlushRequests", ".l2DemandFillBlockedCycles",
        ".l2DemandBlockedCycles"
    });
}

const Group *
findGroup(const Group *group, std::string_view path)
{
    while (!path.empty()) {
        const auto dot = path.find('.');
        const auto &children = group->getStatGroups();
        const auto found = children.find(std::string(path.substr(0, dot)));
        if (found == children.end())
            return nullptr;
        group = found->second;
        if (dot == std::string_view::npos)
            break;
        path.remove_prefix(dot + 1);
    }
    return group;
}

int
windowForStat(std::string_view name)
{
    for (std::string_view prefix : {
            "board.processor.switch",
            "board.cache_hierarchy.ruby_system.l1_controllers",
            "board.cache_hierarchy.ruby_system.l2_controllers"}) {
        if (!name.starts_with(prefix))
            continue;
        const auto suffix = name.substr(prefix.size());
        const auto end = suffix.data() + suffix.size();
        int cpu;
        const auto [ptr, ec] = std::from_chars(suffix.data(), end, cpu);
        if (ec == std::errc{} && ptr != end && *ptr == '.')
            return cpu;
    }
    return CalibrationTaskWindow;
}

std::string
counterSource(const std::string &name)
{
    for (const auto &[alias, source] : {
            std::pair<std::string_view, std::string_view>{
                ".INST_RETIRED.ANY", ".commitStats0.numInsts"},
            {".tma.frontendAmbiguous", ".tma.frontendOnlyEmpty"},
            {".tma.frontendBackendOverlap", ".tma.overlapEmpty"}}) {
        if (name.ends_with(alias))
            return name.substr(0, name.size() - alias.size()) +
                std::string(source);
    }
    return name;
}

void
bindStat(CalibrationStat &stat, bool mesif)
{
    stat.endValue = usesEndValue(stat.name);
    if (disabledStats.contains(stat.name) ||
        (!mesif && requiresMesif(stat.name))) {
        stat.status = "not_applicable";
        stat.reason = "model configuration";
        return;
    }

    const auto source = counterSource(stat.name);
    stat.info = Root::root()->resolveStat(source, &stat.owner);
    if (!stat.info) {
        const auto found = nameMap().find(source);
        if (found != nameMap().end())
            stat.info = found->second;
    }
    if (!stat.info) {
        stat.status = "unavailable";
        stat.reason = "statistic was not registered";
        return;
    }

    if (dynamic_cast<const ScalarInfo *>(stat.info))
        return;

    if (const auto *matrix = dynamic_cast<const Vector2dInfo *>(stat.info)) {
        stat.shape = {matrix->x, matrix->y};
        stat.labels = {matrix->subnames, matrix->y_subnames};
        return;
    }
    if (const auto *vector = dynamic_cast<const VectorInfo *>(stat.info);
        vector && !dynamic_cast<const FormulaInfo *>(stat.info)) {
        stat.shape = {vector->size()};
        stat.labels = {vector->subnames};
        return;
    }
    stat.status = "unavailable";
    stat.reason = "statistic type is outside the capture contract";
}

void
captureWindow(CalibrationWindow &window, unsigned endpoint,
              std::unordered_set<Group *> &prepared)
{
    window.ticks[endpoint] = curTick();
    // SLICC transition vectors are populated by the controller's dump
    // callback, outside Group::preDumpStats. Refresh once per requested
    // task endpoint, without dumping or resetting unrelated counters.
    for (const auto &stat : window.stats) {
        if (!stat.reason &&
            stat.name.find("_Controller.") != std::string::npos &&
            dynamic_cast<const VectorInfo *>(stat.info)) {
            processDumpQueue();
            break;
        }
    }
    for (const auto &stat : window.stats) {
        if (!stat.reason && stat.owner && prepared.insert(stat.owner).second)
            stat.owner->prepareCalibrationStats();
    }
    for (auto &stat : window.stats) {
        if (stat.reason)
            continue;
        const_cast<Info *>(stat.info)->prepare();
        if (const auto *scalar = dynamic_cast<const ScalarInfo *>(stat.info)) {
            stat.values[endpoint] = {scalar->value()};
        } else if (const auto *vector =
                       dynamic_cast<const VectorInfo *>(stat.info)) {
            stat.values[endpoint] = vector->value();
        } else {
            const auto *matrix = static_cast<const Vector2dInfo *>(stat.info);
            stat.values[endpoint] = matrix->cvec;
        }
    }
}

} // anonymous namespace

void
setCalibrationStatUnavailable(std::string name)
{
    disabledStats.insert(std::move(name));
}

bool
isCalibrationObserver(int cpu)
{
    return sampledCpus.count(cpu);
}

void
configureCalibrationCapture(const std::vector<std::string> &names,
                            const std::vector<int> &participants,
                            const std::vector<int> &sampled)
{
    panic_if(!capture.windows.empty() || participants.empty(),
             "Calibration capture requires one nonempty participant list");
    capture.windows.try_emplace(CalibrationTaskWindow);
    for (int cpu : participants) {
        panic_if(cpu < 0 || !capture.windows.try_emplace(cpu).second,
                 "Invalid calibration participant CPU %d", cpu);
    }
    remaining = participants.size();
    panic_if(!sampled.empty() && remaining != 1,
             "Cross-core snapshots require one Marker coordinator");
    for (int cpu : sampled) {
        panic_if(cpu < 0 || capture.windows.count(cpu) ||
                 !sampledCpus.insert(cpu).second,
                 "Invalid cross-core snapshot CPU %d", cpu);
    }

    // In the SPR board the MESIF private L2s belong to the L1 controllers.
    const bool mesif = findGroup(Root::root(),
        "board.cache_hierarchy.ruby_system.l1_controllers1.L2cache");
    for (const auto &name : std::set<std::string>(names.begin(), names.end())) {
        const int cpu = windowForStat(name);
        // A worker sampled by the coordinator has no retired Marker pair.
        // Keep its raw path but charge it to the actual task window.
        auto position = capture.windows.find(
            isCalibrationObserver(cpu) ? CalibrationTaskWindow : cpu);
        CalibrationStat stat;
        stat.name = name;
        if (position == capture.windows.end()) {
            stat.status = "unavailable";
            stat.reason = "CPU does not participate in the calibration window";
            position = capture.windows.find(CalibrationTaskWindow);
        } else {
            bindStat(stat, mesif);
        }
        position->second.stats.push_back(std::move(stat));
    }
}

void
captureCalibrationEndpoint(int cpu, Tick clock_period, bool begin)
{
    const auto found = capture.windows.find(cpu);
    panic_if(found == capture.windows.end() || cpu == CalibrationTaskWindow ||
             complete, "Unexpected calibration endpoint on CPU %d", cpu);
    auto &local = found->second;
    const unsigned endpoint = begin ? 0 : 1;
    panic_if(local.ticks[endpoint] || (!begin && !local.ticks[0]),
             "Duplicate or unordered calibration endpoint on CPU %d", cpu);
    if (begin)
        local.clockPeriod = clock_period;
    panic_if(local.clockPeriod != clock_period,
             "Calibration clock period changed on CPU %d", cpu);

    auto &task = capture.windows.at(CalibrationTaskWindow);
    const bool captureTask = begin ? !task.ticks[0] : --remaining == 0;
    if (captureTask) {
        const auto now = HostClock::now();
        const auto cpu_now = std::clock();
        if (begin) {
            hostStart = now;
            hostCpuStart = cpu_now;
        } else {
            capture.hostRoiSeconds =
                std::chrono::duration<double>(now - hostStart).count();
            // The process clock excludes time descheduled on the host.
            if (hostCpuStart != std::clock_t(-1) &&
                cpu_now != std::clock_t(-1) && cpu_now >= hostCpuStart) {
                capture.hostRoiCpuSeconds =
                    double(cpu_now - hostCpuStart) / CLOCKS_PER_SEC;
            }
        }
    }

    std::unordered_set<Group *> prepared;
    captureWindow(local, endpoint, prepared);
    if (captureTask)
        captureWindow(task, endpoint, prepared);
}

void
completeCalibrationCapture(int cpu)
{
    panic_if(capture.windows.empty() || remaining || complete,
             "Calibration completion requires all participant ENDs");
    capture.completionCpu = cpu;
    capture.completionTick = curTick();
    complete = true;
}

const CalibrationCapture &
getCalibrationCapture()
{
    panic_if(!complete, "Calibration capture has not completed");
    return capture;
}

} // namespace gem5::statistics
