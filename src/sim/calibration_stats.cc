// SPDX-License-Identifier: BSD-3-Clause
#include "sim/calibration_stats.hh"

#include <chrono>
#include <ctime>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "base/logging.hh"
#include "base/statistics.hh"
#include "base/stats/info.hh"
#include "sim/cur_tick.hh"
#include "sim/eventq.hh"
#include "sim/root.hh"

namespace gem5::statistics
{
namespace
{

using HostClock = std::chrono::steady_clock;

CalibrationCapture capture;
std::unordered_set<std::string> disabledStats;
HostClock::time_point hostStart;
std::clock_t hostCpuStart;
HostClock::time_point prefixStart;
std::clock_t prefixCpuStart;
bool complete = false;

void
bindStat(CalibrationStat &stat)
{
    if (disabledStats.contains(stat.name)) {
        stat.status = "not_applicable";
        stat.reason = "model configuration";
        return;
    }

    const auto &source = stat.name;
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

void
configureCalibrationCapture(const std::map<std::string, int> &owners,
                            const std::vector<int> &participants)
{
    panic_if(!capture.windows.empty() || participants.empty(),
             "Calibration capture requires one nonempty participant list");
    capture.windows.try_emplace(CalibrationTaskWindow);
    for (int cpu : participants) {
        panic_if(cpu < 0 || !capture.windows.try_emplace(cpu).second,
                 "Invalid calibration participant CPU %d", cpu);
    }
    std::string errors;
    for (const auto &[name, cpu] : owners) {
        auto &window = capture.windows.at(cpu);
        auto &stat = window.stats.emplace_back();
        stat.name = name;
        bindStat(stat);
        if (stat.reason && std::string_view(stat.status) == "unavailable")
            errors += "\n  " + name + ": " + stat.reason;
    }
    if (!errors.empty())
        throw std::invalid_argument("Invalid SPR statistics:" + errors);

    // Exclude instantiate, config output and Python startup. This is the
    // first scheduled event at the restored tick, before the O3 clock.
    curEventQueue()->schedule(new EventFunctionWrapper([] {
        prefixStart = HostClock::now();
        prefixCpuStart = std::clock();
    }, "calibration prefix start", true, Event::Minimum_Pri), curTick());
}

void
captureCalibrationEndpoint(int cpu, Tick clock_period, bool begin,
                           bool last_end)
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
    std::unordered_set<Group *> prepared;
    captureWindow(local, endpoint, prepared);
    // Commit callbacks are ordered. Sample shared counters exactly once
    // at the first START and once at the last participant's END.
    if ((begin && !task.ticks[0]) || last_end) {
        captureWindow(task, endpoint, prepared);
        const auto now = HostClock::now();
        const auto cpu_now = std::clock();
        if (begin) {
            capture.hostPrefixSeconds =
                std::chrono::duration<double>(now - prefixStart).count();
            if (prefixCpuStart != std::clock_t(-1) &&
                cpu_now != std::clock_t(-1) && cpu_now >= prefixCpuStart) {
                capture.hostPrefixCpuSeconds =
                    double(cpu_now - prefixCpuStart) / CLOCKS_PER_SEC;
            }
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
}

void
completeCalibrationCapture(int cpu)
{
    panic_if(!capture.windows.at(CalibrationTaskWindow).ticks[1] || complete,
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
