// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <zlib.h>

#include "fst_container_output.hh"

namespace fastsim::fst::capture
{

// Preserve the companion's gzip wire representation inside an online member.
class GzipMember
{
  public:
    explicit GzipMember(const std::string &path) : file(open(path), std::fclose)
    {
        if (deflateInit2(&stream, 1, Z_DEFLATED, 31, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            throw std::runtime_error("cannot initialize FST gzip member");
    }

    ~GzipMember()
    {
        if (file)
            deflateEnd(&stream);
    }

    GzipMember(const GzipMember &) = delete;
    GzipMember &operator=(const GzipMember &) = delete;

    void write(const void *data, unsigned size)
    {
        if (!file)
            throw std::logic_error("FST gzip member is already closed");
        if (!size)
            return;
        stream.next_in = const_cast<Bytef *>(
            static_cast<const Bytef *>(data));
        stream.avail_in = size;
        pump(Z_NO_FLUSH);
    }

    void finish()
    {
        pump(Z_FINISH);
        const int deflate_status = deflateEnd(&stream);
        const int close_status = std::fclose(file.release());
        if (deflate_status != Z_OK || close_status != 0)
            throw std::runtime_error("cannot close FST gzip member");
    }

  private:
    std::unique_ptr<FILE, decltype(&std::fclose)> file;
    z_stream stream{};
    std::array<Bytef, 32768> buffer{};

    void pump(int flush)
    {
        int status;
        do {
            stream.next_out = buffer.data();
            stream.avail_out = buffer.size();
            status = deflate(&stream, flush);
            if (status != Z_OK && status != Z_STREAM_END)
                throw std::runtime_error("cannot compress FST gzip member");
            const auto size = buffer.size() - stream.avail_out;
            if (std::fwrite(buffer.data(), 1, size, file.get()) != size)
                throw std::runtime_error("cannot write FST gzip member");
        } while (flush == Z_FINISH ? status != Z_STREAM_END : stream.avail_in);
    }
};

} // namespace fastsim::fst::capture
