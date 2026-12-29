/*
 * Copyright (c) 2017-2019 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2006 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <algorithm>
#include <cmath>

#include "pybind11/pybind11.h"
#include "pybind11/stl.h"

#include "base/statistics.hh"
#include "base/stats/text.hh"
#include "config/have_hdf5.hh"

#if HAVE_HDF5
#include "base/stats/hdf5.hh"

#endif
#include "sim/calibration_stats.hh"
#include "sim/sim_object.hh"
#include "sim/stat_control.hh"
#include "sim/stat_register.hh"

namespace py = pybind11;

namespace gem5
{

// Match m5.stats._visit_stats, which visits each child before its
// descendants and excludes the root. Keep the two passes separate:
// enabling a statistic may depend on a name assigned in the first pass.
template<class Visitor>
static void
visitGroupStats(const statistics::Group &root, const Visitor &visit)
{
    for (const auto &[name, group] : root.getStatGroups()) {
        for (auto *stat : group->getStats())
            visit(*stat);
        visitGroupStats(*group, visit);
    }
}

// The port and initialization passes already use SimObject capsules.
// Converting every derived object's Python wrapper to Group* repeats
// a search through the complete pybind type registry for each edge.
static void
bindSimObjectStats(const py::capsule &parent, const char *name,
                   const py::capsule &child)
{
    if (!PyCapsule_IsValid(parent.ptr(), "gem5::SimObject") ||
        !PyCapsule_IsValid(child.ptr(), "gem5::SimObject"))
        throw py::type_error("Expected a pair of SimObject capsules");
    parent.get_pointer<SimObject>()->addStatGroup(
        name, child.get_pointer<SimObject>());
}

static void
enableGroupStats(const statistics::Group &root)
{
    visitGroupStats(root, [](statistics::Info &stat) {
        fatal_if(!stat.check() || !stat.baseCheck(),
                 "Statistic '%s' (%d) was not initialized by regStats()",
                 stat.name, stat.id);
        if (!stat.flags.isSet(statistics::display))
            stat.name = csprintf("__Stat%06d", stat.id);
    });
    visitGroupStats(root, [](statistics::Info &stat) { stat.enable(); });
}

static const py::object
cast_stat_info(const statistics::Info *info)
{
    /* PyBind11 gets confused by the InfoProxy magic, so we need to
     * explicitly cast to the right wrapper type. */

#define TRY_CAST(T) do {                                \
        auto _stat = dynamic_cast<const T *>(info);     \
        if (_stat)                                      \
            return py::cast(_stat);                     \
    } while (0)

    TRY_CAST(statistics::ScalarInfo);
    /* FormulaInfo is a subclass of VectorInfo. Therefore, a cast to
     * FormulaInfo must be attempted before a cast to VectorInfo. Otherwise
     * instances of ForumlaInfo will be cast to VectorInfo.
     */
    TRY_CAST(statistics::FormulaInfo);
    TRY_CAST(statistics::VectorInfo);
    TRY_CAST(statistics::Vector2dInfo);
    TRY_CAST(statistics::DistInfo);
    TRY_CAST(statistics::SparseHistInfo);

    return py::cast(info);

#undef TRY_CAST
}

namespace statistics
{

void
pythonDump()
{
    py::module_ m = py::module_::import("m5.stats");
    m.attr("dump")();
}

void
pythonReset()
{
    py::module_ m = py::module_::import("m5.stats");
    m.attr("reset")();
}

}

namespace
{

py::object
calibrationNumber(statistics::Counter value)
{
    if (std::isfinite(value))
        return py::float_(value);
    return py::none();
}

py::object
calibrationValue(const statistics::CalibrationStat &stat, unsigned endpoint)
{
    if (stat.reason)
        return py::none();
    const auto &values = stat.values[endpoint];
    if (stat.shape.empty())
        return calibrationNumber(values.at(0));

    py::list result;
    if (stat.shape.size() == 1) {
        for (const auto value : values)
            result.append(calibrationNumber(value));
        return result;
    }

    const auto rows = stat.shape[0];
    const auto columns = stat.shape[1];
    for (statistics::size_type row = 0; row < rows; ++row) {
        py::list axis;
        for (statistics::size_type column = 0; column < columns; ++column) {
            axis.append(calibrationNumber(values.at(row * columns + column)));
        }
        result.append(axis);
    }
    return result;
}

py::dict
calibrationCapture()
{
    const auto &capture = statistics::getCalibrationCapture();
    py::list windows;
    for (const auto &[cpu, window] : capture.windows) {
        py::dict stats;
        for (const auto &stat : window.stats) {
            py::dict field;
            const bool nonfinite = std::any_of(
                stat.values.begin(), stat.values.end(), [](const auto &values) {
                    return std::any_of(
                        values.begin(), values.end(),
                        [](auto value) { return !std::isfinite(value); });
                });
            field["status"] = nonfinite ? "nonfinite" : stat.status;
            if (stat.reason)
                field["reason"] = stat.reason;
            field["unit"] = stat.info ? stat.info->unit->getUnitString() : "";
            field["shape"] = py::cast(stat.shape);
            if (stat.shape.size() == 1)
                field["labels"] = py::cast(stat.labels[0]);
            else if (stat.shape.size() == 2)
                field["labels"] = py::cast(stat.labels);
            field["start"] = calibrationValue(stat, 0);
            field["end"] = calibrationValue(stat, 1);
            stats[py::str(stat.name)] = std::move(field);
        }
        py::dict record;
        if (cpu == statistics::CalibrationTaskWindow) {
            record["cpu_id"] = py::none();
        } else {
            record["cpu_id"] = cpu;
            record["clock_period"] = window.clockPeriod;
        }
        record["start_tick"] = window.ticks[0].value();
        record["end_tick"] = window.ticks[1].value();
        record["stats"] = std::move(stats);
        windows.append(std::move(record));
    }
    py::dict completion;
    completion["cpu"] = capture.completionCpu;
    completion["tick"] = capture.completionTick;
    py::dict result;
    result["windows"] = std::move(windows);
    result["global_completion"] = std::move(completion);
    result["host_prefix_seconds"] = capture.hostPrefixSeconds;
    if (capture.hostPrefixCpuSeconds)
        result["host_prefix_cpu_seconds"] = *capture.hostPrefixCpuSeconds;
    result["host_roi_seconds"] = capture.hostRoiSeconds;
    if (capture.hostRoiCpuSeconds)
        result["host_roi_cpu_seconds"] = *capture.hostRoiCpuSeconds;
    return result;
}

} // anonymous namespace

void
pybind_init_stats(py::module_ &m_native)
{
    py::module_ m = m_native.def_submodule("stats");

    m
        .def("initSimStats", &statistics::initSimStats)
        .def("initText", &statistics::initText,
            py::return_value_policy::reference)
#if HAVE_HDF5
        .def("initHDF5", &statistics::initHDF5)
#endif
        .def("registerPythonStatsHandlers",
             &statistics::registerPythonStatsHandlers)
        .def("schedStatEvent", &statistics::schedStatEvent)
        .def("periodicStatDump", &statistics::periodicStatDump)
        .def("updateEvents", &statistics::updateEvents)
        .def("processResetQueue", &statistics::processResetQueue)
        .def("processDumpQueue", &statistics::processDumpQueue)
        .def("enable", &statistics::enable)
        .def("enabled", &statistics::enabled)
        .def("statsList", &statistics::statsList)
        .def("bindSimObjectStats", &bindSimObjectStats)
        .def("enableGroupStats", &enableGroupStats)
        .def("configure_calibration_capture",
             &statistics::configureCalibrationCapture)
        .def("get_calibration_capture", &calibrationCapture)
        ;

    py::class_<statistics::Output>(m, "Output")
        .def("begin", &statistics::Output::begin)
        .def("end", &statistics::Output::end)
        .def("valid", &statistics::Output::valid)
        .def("beginGroup", &statistics::Output::beginGroup)
        .def("endGroup", &statistics::Output::endGroup)
        ;

    py::class_<statistics::Info,
        std::unique_ptr<statistics::Info, py::nodelete>>(m, "Info")
        .def_readwrite("name", &statistics::Info::name)
        .def_property_readonly("unit", [](const statistics::Info &info) {
                return info.unit->getUnitString();
            })
        .def_readonly("desc", &statistics::Info::desc)
        .def_readonly("id", &statistics::Info::id)
        .def_property_readonly("flags", [](const statistics::Info &info) {
                return (statistics::FlagsType)info.flags;
            })
        .def_property_readonly("is_nozero", [](const statistics::Info &info) {
                return info.flags.isSet(statistics::nozero);
            })
        .def("check", &statistics::Info::check)
        .def("baseCheck", &statistics::Info::baseCheck)
        .def("enable", &statistics::Info::enable)
        .def("prepare", &statistics::Info::prepare)
        .def("reset", &statistics::Info::reset)
        .def("zero", &statistics::Info::zero)
        .def("visit", &statistics::Info::visit)
        ;

    py::class_<statistics::ScalarInfo, statistics::Info,
               std::unique_ptr<statistics::ScalarInfo, py::nodelete>>(
                   m, "ScalarInfo")
        .def_property_readonly("value",
            [](const statistics::ScalarInfo &info) { return info.value(); })
        .def_property_readonly("result",
            [](const statistics::ScalarInfo &info) { return info.result(); })
        .def_property_readonly("total",
            [](const statistics::ScalarInfo &info) { return info.total(); })
        ;

    py::class_<statistics::VectorInfo, statistics::Info,
               std::unique_ptr<statistics::VectorInfo, py::nodelete>>(
                    m, "VectorInfo")
        .def_readwrite("subnames", &statistics::VectorInfo::subnames)
        .def_readwrite("subdescs", &statistics::VectorInfo::subdescs)
        .def_property_readonly("size",
            [](const statistics::VectorInfo &info) { return info.size(); })
        .def_property_readonly("value",
            [](const statistics::VectorInfo &info) { return info.value(); })
        .def_property_readonly("result",
            [](const statistics::VectorInfo &info) { return info.result(); })
        .def_property_readonly("total",
            [](const statistics::VectorInfo &info) { return info.total(); })
        ;

    py::class_<statistics::Vector2dInfo, statistics::Info,
               std::unique_ptr<statistics::Vector2dInfo, py::nodelete>>(
                    m, "Vector2dInfo")
        .def_readonly("x_size", &statistics::Vector2dInfo::x)
        .def_readonly("y_size", &statistics::Vector2dInfo::y)
        .def_readonly("subnames", &statistics::Vector2dInfo::subnames)
        .def_readonly("subdescs", &statistics::Vector2dInfo::subdescs)
        .def_readonly("ysubnames", &statistics::Vector2dInfo::y_subnames)
        .def_readonly("value", &statistics::Vector2dInfo::cvec)
        ;

    py::class_<statistics::SparseHistInfo, statistics::Info,
               std::unique_ptr<statistics::SparseHistInfo, py::nodelete>>(
                    m, "SparseHistInfo")
        .def_property_readonly("values", //A Dict[float, int] of sample & count
            [](const statistics::SparseHistInfo &info) {
                return info.data.cmap;
            })
        ;

    py::class_<statistics::FormulaInfo, statistics::VectorInfo,
               std::unique_ptr<statistics::FormulaInfo, py::nodelete>>(
                      m, "FormulaInfo")
        .def_property_readonly("str",
            [](const statistics::FormulaInfo &info) { return info.str(); })
        ;

    py::class_<statistics::DistInfo, statistics::Info,
                std::unique_ptr<statistics::DistInfo, py::nodelete>>(
                    m, "DistInfo")
        .def_property_readonly("min_val",
            [](const statistics::DistInfo &info) { return info.data.min_val; })
        .def_property_readonly("max_val",
            [](const statistics::DistInfo &info) { return info.data.max_val; })
        .def_property_readonly("bucket_size",
            [](const statistics::DistInfo &info) {
                return info.data.bucket_size;
            })
        .def_property_readonly("values",
            [](const statistics::DistInfo &info) { return info.data.cvec; })
        .def_property_readonly("overflow",
            [](const statistics::DistInfo &info) {
                return info.data.overflow;
            })
        .def_property_readonly("underflow",
            [](const statistics::DistInfo &info) {
                return info.data.underflow;
            })
        .def_property_readonly("sum",
            [](const statistics::DistInfo &info) { return info.data.sum; })
        .def_property_readonly("logs",
            [](const statistics::DistInfo &info) { return info.data.logs; })
        .def_property_readonly("squares",
            [](const statistics::DistInfo &info) { return info.data.squares; })
        ;

    py::class_<statistics::Group,
        std::unique_ptr<statistics::Group, py::nodelete>>(m, "Group")
        .def("regStats", &statistics::Group::regStats)
        .def("resetStats", &statistics::Group::resetStats)
        .def("preDumpStats", &statistics::Group::preDumpStats)
        .def("getStats", [](const statistics::Group &self)
             -> std::vector<py::object> {

                 auto stats = self.getStats();
                std::vector<py::object> py_stats;
                py_stats.reserve(stats.size());
                std::transform(stats.begin(), stats.end(),
                               std::back_inserter(py_stats),
                               cast_stat_info);
                return py_stats;
            })
        .def("getStatGroups", &statistics::Group::getStatGroups)
        .def("addStatGroup", &statistics::Group::addStatGroup)
        .def("resolveStat", [](const statistics::Group &self,
                               const std::string &name) -> py::object {
                 const statistics::Info *stat = self.resolveStat(name);
                 if (!stat)
                     throw pybind11::key_error("Unknown stat name");

                 return cast_stat_info(stat);
             })
        ;
}

} // namespace gem5
