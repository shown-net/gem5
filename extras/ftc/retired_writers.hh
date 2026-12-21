// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "cpu/o3/probe/fst_core_functional_facts.hh"
#include "mem/functional/fst_gzip_member.hh"

namespace fastsim::fst {
// Shared with the native producer. Rows and hot records are observed separately
// so a macro can finish only after several retired UOP records have been written.
class RetiredFrontendWriter {
    capture::GzipMember out_;
    std::uint64_t rows_=0, end_=0, records_=0, hash_=kFrontendHashSeed;
    void write(const void* p, unsigned n) {
        out_.write(p,n);
    }
public:
    RetiredFrontendWriter(const std::string& path, std::uint32_t core)
        : out_(path) {
        const std::array<char,8> magic={'F','S','T','F','F','E','1',0};
        write(magic.data(),8);
        const std::uint32_t header[]={1,32,core,80}; write(header,16);
        const std::uint64_t zero=0; write(&zero,8);
    }
    void observe_record(const void* record) { hash_=frontend_hash(hash_,record,64); ++records_; }
    void append(const RetiredFrontendMacro& m) {
        if(m.begin_record!=end_ || m.end_record<=m.begin_record ||
           m.end_record-m.begin_record!=m.observed_uops || m.reserved ||
           m.instruction_size>15 || (m.flags & ~kFrontendValueFlags) || (m.flags & ~m.known_flags) ||
           (m.known_flags & ~kFrontendRequiredKnown))
            throw std::runtime_error("invalid retired frontend macro span/facts");
        const unsigned char tag=1; write(&tag,1); write(&m,sizeof(m));
        end_=m.end_record; ++rows_;
    }
    void finish(std::uint64_t records) {
        if(records!=records_ || end_!=records) throw std::runtime_error("incomplete retired frontend coverage");
        const unsigned char tag=255; write(&tag,1);
        const std::uint64_t footer[]={records,rows_,hash_}; write(footer,sizeof(footer));
        out_.finish();
    }
};

// One row and one current macro accumulator, independent of ROI/macro length.
class CoreFunctionalWriter {
  std::unique_ptr<capture::GzipMember> out_;
  CoreFunctionalHeader header_;
  std::uint64_t records_ = 0, macros_ = 0, macro_begin_ = 0;
  std::uint64_t hot_hash_ = kCoreHashSeed, payload_hash_ = kCoreHashSeed;
  std::uint64_t macro_pc_ = 0, macro_code_ = 0, last_semantic_ = 0;
  std::uint64_t na_rom_rows_ = 0, boundary_rows_ = 0,
                unknown_applicable_rows_ = 0;
  void write(const void *p, unsigned n, bool payload = true) {
    if (!out_)
      throw std::runtime_error("core functional member is closed");
    out_->write(p, n);
    if (payload)
      payload_hash_ = core_stream_hash(payload_hash_, p, n);
  }

public:
  CoreFunctionalWriter(const std::string &path,
                       const CoreFunctionalHeader &header)
      : header_(header) {
    if (header_.version == 2) {
      core_v2::validate_header(header_);
      payload_hash_ = core_v2::payload_seed();
    } else
      validate_core_header(header_, header_.core_id);
    out_ = std::make_unique<capture::GzipMember>(path);
    if (header_.version == 2) {
      auto b = core_v2::encode_header(header_);
      write(b.data(), static_cast<unsigned>(b.size()), false);
    } else
      write(&header_, sizeof(header_), false);
  }
  CoreFunctionalWriter(const CoreFunctionalWriter &) = delete;
  CoreFunctionalWriter &operator=(const CoreFunctionalWriter &) = delete;
  void observe(const void *hot, CoreFunctionalRow row,
               const std::vector<CoreFunctionalOperand> &ops) {
    row.record_ordinal = records_;
    row.hot_record_hash = core_record_hash(hot);
    if (header_.version == 2)
      core_v2::validate_row(header_, row, ops);
    else
      validate_core_row(header_, row, ops);
    if (row.macro_begin != macro_begin_)
      throw std::runtime_error("core functional macro start mismatch");
    std::uint64_t hot_pc = 0;
    std::memcpy(&hot_pc, hot, 8);
    if (row.pc != hot_pc)
      throw std::runtime_error("core functional hot PC mismatch");
    if (records_ == macro_begin_) {
      macro_pc_ = row.pc;
      macro_code_ = row.code_identity;
    } else if (row.pc != macro_pc_ || row.code_identity != macro_code_)
      throw std::runtime_error("core functional macro identity changed");
    const unsigned char tag = 1;
    write(&tag, 1);
    if (header_.version == 2) {
      auto b = core_v2::encode_row(row);
      write(b.data(), static_cast<unsigned>(b.size()));
      for (const auto &op : ops) {
        auto ob = core_v2::encode_operand(op);
        write(ob.data(), static_cast<unsigned>(ob.size()));
      }
      const auto e = core_v2::extension(row);
      na_rom_rows_ += bool(e.not_applicable_flags);
      boundary_rows_ += bool(e.extension_known & 4);
      unknown_applicable_rows_ += core_v2::unknown_applicable(row);
    } else {
      write(&row, sizeof(row));
      if (!ops.empty())
        write(ops.data(), static_cast<unsigned>(ops.size() *
                                                sizeof(CoreFunctionalOperand)));
    }
    last_semantic_ = row.semantic_prefix_identity;
    hot_hash_ = core_stream_hash(hot_hash_, hot, 64);
    ++records_;
  }
  void append_macro(const RetiredFrontendMacro &m) {
    if (m.begin_record != macro_begin_ || m.end_record != records_ ||
        m.end_record <= m.begin_record ||
        m.end_record - m.begin_record != m.observed_uops || m.pc != macro_pc_ ||
        m.code_identity != macro_code_ ||
        m.semantic_identity != last_semantic_ || m.reserved ||
        m.instruction_size > 15 || m.flags & ~kFrontendValueFlags ||
        m.known_flags & ~kFrontendRequiredKnown || (m.flags & ~m.known_flags))
      throw std::runtime_error("core functional macro binding mismatch");
    const unsigned char tag = 2;
    write(&tag, 1);
    if (header_.version == 2) {
      auto b = core_v2::encode_macro(m);
      write(b.data(), static_cast<unsigned>(b.size()));
    } else
      write(&m, sizeof(m));
    macro_begin_ = records_;
    ++macros_;
  }
  void finish(std::uint64_t records) {
    if (!out_)
      return;
    if (records != records_ || macro_begin_ != records_)
      throw std::runtime_error("incomplete core functional population");
    CoreFunctionalFooter f;
    f.records = records_;
    f.macros = macros_;
    f.stream_hash = hot_hash_;
    f.payload_hash = payload_hash_;
    const unsigned char tag = 255;
    write(&tag, 1, false);
    if (header_.version == 2) {
      core_v2::Footer v;
      v.records = records_;
      v.macros = macros_;
      v.hot_hash = hot_hash_;
      v.payload_hash = payload_hash_;
      v.na_rom_rows = na_rom_rows_;
      v.boundary_rows = boundary_rows_;
      v.unknown_applicable_rows = unknown_applicable_rows_;
      auto b = core_v2::encode_footer(v);
      write(b.data(), static_cast<unsigned>(b.size()), false);
    } else
      write(&f, sizeof(f), false);
    out_->finish();
    out_.reset();
  }
};
} // namespace fastsim::fst
