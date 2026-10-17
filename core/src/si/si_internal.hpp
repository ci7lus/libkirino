// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "detail/section_assembler.hpp"
#include "detail/table_parser.hpp"
#include "detail/time_table.hpp"
#include <atomic>
#include <compare>
#include <deque>
#include <kirino/analysis.h>
#include <map>
#include <set>
#include <string>

namespace kirino::analysis {
using Bytes = std::vector<uint8_t>;

struct SiTextResult {
  std::string utf8;
  bool complete = false;
  size_t invalid_count = 0;
};

SiTextResult decode_si_text(const uint8_t *, size_t);

struct TableKey {
  uint16_t pid = 0, extension = 0, tsid = 0, onid = 0;
  uint8_t id = 0;
  auto operator<=>(const TableKey &) const = default;
};

struct Section {
  Bytes raw;
  uint64_t offset = 0;
  size_t events = 0;
};

struct Table {
  std::map<uint8_t, Section> published, pending;
  uint8_t published_version = 0, pending_version = 0, last = 0;
  bool invalid = false, conflict = false;
};

struct Text {
  Bytes raw;
  std::string utf8;
};

std::span<const std::byte> bytes(std::span<const uint8_t>);

struct Limit : kirino::api::Error {
  Limit() : Error{KIRINO_LIMIT} {}
};
} // namespace kirino::analysis

struct KirinoSISnapshot {
  std::atomic<size_t> references{1};
  KirinoSISnapshotView view{};
  std::deque<kirino::analysis::Text> texts;
  std::deque<std::vector<KirinoSIComponentView>> component_storage;
  std::deque<kirino::analysis::Bytes> raw_storage;
  std::vector<KirinoSIServiceView> services;
  std::vector<KirinoSIEventView> events;
  std::vector<KirinoSISectionView> sections;
  std::vector<KirinoSITableView> tables;
  KirinoSITextView text(std::span<const std::byte>);
  void freeze();
};

struct KirinoAnalysis {
  KirinoAnalysisConfig config;
  kirino::broadcast::TSSectionExtractor assembler;
  std::set<uint16_t> pmt_pids;
  std::map<kirino::analysis::TableKey, kirino::analysis::Table> tables;
  std::optional<kirino::analysis::TableKey> current_pat;
  std::deque<uint8_t> framing;
  uint64_t front_offset = 0, next_offset = 0, input_bytes = 0, invalid_sections = 0;
  size_t stride = 0, skip = 0;
  bool has_offset = false, finished = false;
  KirinoStatus terminal = KIRINO_OK;
  explicit KirinoAnalysis(KirinoAnalysisConfig);
  size_t retained_bytes() const;
  size_t section_count() const;
  void enforce_limits() const;
  void pump(bool eof = false);
  void observe(std::span<const uint8_t>, uint64_t);
  void accept(const kirino::broadcast::TSSectionObservation &);
  KirinoSISnapshot *snapshot() const;
};
