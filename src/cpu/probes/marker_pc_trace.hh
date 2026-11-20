#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include "base/types.hh"
#include "config/have_protobuf.hh"
#if !HAVE_PROTOBUF
#include "base/logging.hh"
#endif

class ProtoOutputStream;
namespace ProtoMessage
{
class MarkerPcBatch;
class MarkerBranchBatch;
}

namespace gem5
{
struct MarkerBranchObservation
{
    uint64_t branchIndex, macroIndex, seqNum;
    uint32_t threadId;
    Addr pc;
    Tick commitTick;
    bool actualTaken, directionValid, originalDirection, predTaken;
    Addr predNextPc, actualNextPc;
    bool directionMispred, nextPcMispred, redirect, commitSquash, btbHit;
};

#if HAVE_PROTOBUF
class MarkerPcTrace
{
  public:
    explicit MarkerPcTrace(const std::string &path);
    ~MarkerPcTrace();
    void initializeTrace();
    void append(Addr pc, Tick commitTick, int64_t fetchTick,
                int32_t dispatchTick, int32_t issueTick,
                int32_t completeTick, int64_t dataReturnTick, int64_t wakeTick);
    void finalizeTrace();

  private:
    void flush();
    static constexpr uint32_t BatchSize = 4096;
    const std::string outputFile;
    std::unique_ptr<ProtoOutputStream> output;
    std::unique_ptr<ProtoMessage::MarkerPcBatch> batch;
};

class MarkerBranchTrace
{
  public:
    explicit MarkerBranchTrace(const std::string &path);
    ~MarkerBranchTrace();
    void initializeTrace();
    void append(const MarkerBranchObservation &observation);
    void finalizeTrace();

  private:
    void flush();
    static constexpr uint32_t BatchSize = 4096;
    const std::string outputFile;
    std::unique_ptr<ProtoOutputStream> output;
    std::unique_ptr<ProtoMessage::MarkerBranchBatch> batch;
};
#else
class MarkerPcTrace
{
  public:
    explicit MarkerPcTrace(const std::string &) { fatal("Marker PC trace requires protobuf"); }
    void initializeTrace() {}
    void append(Addr, Tick, int64_t, int32_t, int32_t, int32_t, int64_t, int64_t) {}
    void finalizeTrace() {}
};
class MarkerBranchTrace
{
  public:
    explicit MarkerBranchTrace(const std::string &)
    { fatal("Marker branch trace requires protobuf"); }
    void initializeTrace() {}
    void append(const MarkerBranchObservation &) {}
    void finalizeTrace() {}
};
#endif

} // namespace gem5
