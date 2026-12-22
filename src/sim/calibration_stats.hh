// SPDX-License-Identifier: BSD-3-Clause
#ifndef __SIM_CALIBRATION_STATS_HH__
#define __SIM_CALIBRATION_STATS_HH__

#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/stats/types.hh"
#include "base/types.hh"

namespace gem5::statistics
{

class Group;
class Info;

inline constexpr int CalibrationTaskWindow = -1;

struct CalibrationStat
{
    std::string name;
    const Info *info = nullptr;
    Group *owner = nullptr;
    std::vector<size_type> shape;
    std::vector<std::vector<std::string>> labels;
    std::array<VCounter, 2> values;
    const char *status = "ok";
    const char *reason = nullptr;
};

struct CalibrationWindow
{
    std::array<std::optional<Tick>, 2> ticks;
    Tick clockPeriod = 0;
    std::vector<CalibrationStat> stats;
};

struct CalibrationCapture
{
    std::map<int, CalibrationWindow> windows;
    double hostRoiSeconds = 0;
    std::optional<double> hostRoiCpuSeconds;
    int completionCpu = 0;
    Tick completionTick = 0;
};

void setCalibrationStatUnavailable(std::string name);
void configureCalibrationCapture(const std::map<std::string, int> &owners,
                                 const std::vector<int> &participants,
                                 const std::vector<std::string> &common);
bool captureCommonCounters();
void captureCalibrationEndpoint(int cpu, Tick clock_period, bool begin,
                                bool task_edge);
void completeCalibrationCapture(int cpu);
const CalibrationCapture &getCalibrationCapture();

} // namespace gem5::statistics

#endif // __SIM_CALIBRATION_STATS_HH__
