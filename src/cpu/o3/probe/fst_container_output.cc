// SPDX-License-Identifier: BSD-3-Clause
#include "fst_container_output.hh"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>
#include <zlib.h>

namespace fastsim::fst::capture {
namespace {

constexpr std::size_t BlockLimit = 1 << 20;

void require(bool ok, const std::string& message)
{
    if (!ok) throw std::runtime_error("online FST container: " + message);
}

bool endsWith(const std::string& name, const std::string& suffix)
{
    return name.size() >= suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

class Zstd
{
  public:
    Zstd()
    {
        handle = dlopen("libzstd.so.1", RTLD_NOW | RTLD_LOCAL);
        require(handle, "libzstd.so.1 is required for fst-container");
        try {
            bound = lookup<Bound>("ZSTD_compressBound");
            compress = lookup<Compress>("ZSTD_compress");
            isError = lookup<IsError>("ZSTD_isError");
        } catch (...) {
            dlclose(handle);
            throw;
        }
    }
    ~Zstd() { dlclose(handle); }

    using Bound = std::size_t (*)(std::size_t);
    using Compress = std::size_t (*)(void*, std::size_t, const void*, std::size_t, int);
    using IsError = unsigned (*)(std::size_t);

    Bound bound;
    Compress compress;
    IsError isError;

  private:
    template<class T> T lookup(const char* name)
    {
        auto* ptr = dlsym(handle, name);
        require(ptr, std::string("missing libzstd symbol ") + name);
        return reinterpret_cast<T>(ptr);
    }
    void* handle;
};

struct Block
{
    uint64_t offset;
    std::size_t stored;
    std::size_t raw;
    uint32_t crc;
    unsigned stride;
    bool compressed;
};

struct Member;
class Session
{
  public:
    Session(std::string directory, bool mirror);
    ~Session();
    Block write(const char* raw, std::size_t size, unsigned stride, bool compress);
    FILE* openMember(const std::string& name, const char* mode);
    void seal();

    const std::string directory;
    const bool mirror;
    std::set<unsigned> cores, closed;
    bool failed = false;

  private:
    Zstd codec;
    FILE* payload = nullptr;
    uint64_t payloadPos = 0;
    std::vector<char> transposed, encoded;
    std::map<std::string, std::unique_ptr<Member>> members;
};

struct Member
{
    Session& session;
    std::string name;
    std::vector<char> head, pending;
    std::vector<Block> blocks;
    unsigned stride;
    std::size_t limit;
    uint64_t position = 0, size = 0;
    FILE* mirror = nullptr;
    bool closed = false;

    Member(Session& owner, std::string member, std::size_t header, unsigned rowWidth)
        : session(owner), name(std::move(member)), head(header), stride(rowWidth),
          limit(stride ? BlockLimit - BlockLimit % stride : BlockLimit)
    {}
    ~Member() { if (mirror) std::fclose(mirror); }

    void flush()
    {
        if (pending.empty()) return;
        auto block = session.write(pending.data(), pending.size(),
                                   stride && pending.size() % stride == 0 ? stride : 0,
                                   !endsWith(name, ".gz"));
        blocks.push_back(block);
        std::vector<char>().swap(pending);
    }

    void write(const char* bytes, std::size_t count)
    {
        if (mirror) {
            require(fseeko(mirror, static_cast<off_t>(position), SEEK_SET) == 0 &&
                        std::fwrite(bytes, 1, count, mirror) == count,
                    "cannot write verification copy " + name);
        }
        if (position < head.size()) {
            const auto n = std::min(count, head.size() - static_cast<std::size_t>(position));
            std::memcpy(head.data() + position, bytes, n);
            bytes += n;
            position += n;
            count -= n;
            size = std::max(size, position);
        }
        if (!count) return;
        require(position == size, "attempt to overwrite a sealed block in " + name);
        while (count) {
            const auto n = std::min(count, limit - pending.size());
            pending.insert(pending.end(), bytes, bytes + n);
            size += n;
            position += n;
            bytes += n;
            count -= n;
            if (pending.size() == limit) flush();
        }
    }

    void close()
    {
        if (closed) return;
        require(size >= head.size(), "missing header for " + name);
        flush();
        if (!head.empty()) {
            auto block = session.write(head.data(), head.size(), 0, false);
            blocks.insert(blocks.begin(), block);
        }
        if (mirror) {
            auto* file = std::exchange(mirror, nullptr);
            require(std::fclose(file) == 0, "cannot close verification copy " + name);
        }
        closed = true;
    }
};

Session::Session(std::string path, bool verify)
    : directory(std::move(path)), mirror(verify)
{
    payload = std::fopen((directory + "/capture.pilot.pending").c_str(), "wbx");
    require(payload, "cannot create capture.pilot.pending in " + directory);
    try {
        constexpr char header[] = "FSTSPIKE\x01";
        payloadPos = sizeof(header) - 1;
        require(std::fwrite(header, 1, payloadPos, payload) == payloadPos, "cannot write magic");
    } catch (...) {
        std::fclose(payload);
        throw;
    }
}

Session::~Session() { if (payload) std::fclose(payload); }

Block Session::write(const char* raw, std::size_t size, unsigned width, bool compress)
{
    require(payload && size <= BlockLimit, "invalid block size or sealed payload");
    const char* data = raw;
    std::size_t stored = size;
    if (compress) {
        if (width) {
            transposed.resize(size);
            const auto rows = size / width;
            for (std::size_t row = 0; row < rows; ++row) {
                for (unsigned col = 0; col < width; ++col)
                    transposed[col * rows + row] = raw[row * width + col];
            }
            data = transposed.data();
        }
        encoded.resize(codec.bound(size));
        const auto n = codec.compress(encoded.data(), encoded.size(), data, size, 3);
        require(!codec.isError(n), "Zstd block compression failed");
        if (n < size) {
            data = encoded.data();
            stored = n;
        } else {
            data = raw;
            width = 0;
        }
    }
    const auto crc = crc32(0, reinterpret_cast<const unsigned char*>(raw),
                           static_cast<unsigned>(size));
    require(std::fwrite(data, 1, stored, payload) == stored, "cannot write compressed block");
    const Block block{payloadPos, stored, size, static_cast<uint32_t>(crc),
                      width, stored < size};
    payloadPos += stored;
    return block;
}

ssize_t cookieWrite(void* opaque, const char* data, std::size_t size)
{
    auto& member = *static_cast<Member*>(opaque);
    try {
        member.write(data, size);
        return static_cast<ssize_t>(size);
    } catch (...) {
        member.session.failed = true;
        errno = EIO;
        return -1;
    }
}

int cookieSeek(void* opaque, off64_t* offset, int whence)
{
    auto& member = *static_cast<Member*>(opaque);
    const auto base = static_cast<off64_t>(
        whence == SEEK_CUR ? member.position : whence == SEEK_END ? member.size : 0);
    if (*offset < -base || (*offset > 0 && uint64_t(*offset) > member.size - base)) {
        errno = EINVAL;
        return -1;
    }
    member.position = base + *offset;
    *offset = static_cast<off64_t>(member.position);
    return 0;
}

int cookieClose(void* opaque)
{
    auto& member = *static_cast<Member*>(opaque);
    try {
        member.close();
        return 0;
    } catch (...) {
        member.session.failed = true;
        return -1;
    }
}

FILE* Session::openMember(const std::string& name, const char* mode)
{
    require(!name.empty() && name.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") == std::string::npos,
        "invalid member name");
    std::size_t head = 0;
    unsigned stride = 0;
    if (endsWith(name, ".fst")) { head = 72; stride = 64; }
    else if (endsWith(name, ".sreq")) { head = 56; stride = 56; }
    else if (endsWith(name, ".deps")) head = 48;
    else if (endsWith(name, ".mreq") || endsWith(name, ".fsem")) head = 56;
    const auto [entry, fresh] = members.emplace(
        name, std::make_unique<Member>(*this, name, head, stride));
    require(fresh, "duplicate member " + name);
    auto& member = *entry->second;
    if (mirror) {
        const std::string exclusiveMode = std::string(mode) + "x";
        member.mirror = std::fopen((directory + "/" + name).c_str(), exclusiveMode.c_str());
        require(member.mirror, "cannot create verification copy " + name);
    }
    const cookie_io_functions_t operations{nullptr, cookieWrite, cookieSeek, cookieClose};
    auto* result = fopencookie(&member, mode, operations);
    require(result, "cannot create member stream " + name);
    return result;
}

void Session::seal()
{
    require(!failed, "member I/O failed");
    for (const auto& [name, member] : members)
        require(member->closed, "unclosed member " + name);
    auto* file = std::exchange(payload, nullptr);
    require(std::fclose(file) == 0, "cannot close compressed payload");
    const auto path = directory + "/capture.pilot.journal";
    const auto part = path + ".partial";
    std::ofstream out(part);
    out << "FASTSIM_FST_CONTAINER_JOURNAL_V1\n";
    for (auto core : cores) out << "core " << core << '\n';
    for (const auto& [name, member] : members) {
        for (const auto& block : member->blocks) {
            out << "block " << name << ' ' << block.offset << ' ' << block.stored
                << ' ' << block.raw << ' ' << (block.compressed ? "zstd" : "raw")
                << ' ' << block.stride << ' ' << block.crc << '\n';
        }
    }
    out.close();
    require(bool(out) && std::rename(part.c_str(), path.c_str()) == 0,
            "cannot publish compressed payload journal");
}

std::map<std::string, std::unique_ptr<Session>>& sessions()
{
    static std::map<std::string, std::unique_ptr<Session>> current;
    return current;
}

} // namespace

FILE* open(const std::string& path)
{
    const auto slash = path.find_last_of('/');
    require(slash != std::string::npos, "missing capture directory");
    const auto match = sessions().find(path.substr(0, slash));
    require(match != sessions().end(), "unknown capture directory");
    return match->second->openMember(path.substr(slash + 1), "wb");
}

void enable(const std::string& dir, unsigned core, bool mirror)
{
    auto& session = sessions()[dir];
    if (!session) session = std::make_unique<Session>(dir, mirror);
    require(session->mirror == mirror && session->cores.insert(core).second,
            "inconsistent or duplicate capture core");
}

void finish(const std::string& dir, unsigned core)
{
    auto& session = *sessions().at(dir);
    require(session.cores.count(core) && session.closed.insert(core).second,
            "inconsistent capture completion");
    if (session.closed == session.cores) session.seal();
}

} // namespace fastsim::fst::capture
