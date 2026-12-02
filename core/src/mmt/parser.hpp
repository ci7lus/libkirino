// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "catalog/service_selection.hpp"
#include "mmt/application_signalling.hpp"
#include "mmt/information.hpp"
#include <functional>

namespace kirino::catalog {
class Identities;
}

namespace kirino::mmt {
enum class Collection { playback, information };

struct CompressedStorage {
  KirinoMediaKind kind;
  size_t bytes, objects;
};

using StorageAdmission = std::function<KirinoStatus(const CompressedStorage &)>;

struct Diagnostics {
  uint64_t malformed = 0, unsupported = 0, discontinuities = 0, resource_limits = 0,
           initial_tracks = 0;
};

struct RestartReceipt {
  KirinoServiceID service{};
  ContextKey context{};
  uint64_t header_begin = 0, route_generation = 0;
  Range mpt_range{};
};

class Parser final {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  Parser(KirinoObservationID, std::shared_ptr<catalog::Identities>, uint64_t observer, Budget,
         Collection = Collection::playback, std::optional<selection::Intent> = std::nullopt,
         StorageAdmission = {});
  ~Parser();
  void set_information_sink(InformationSink *) noexcept;
  // Attaching starts with an unavailable route. A null sink detaches silently.
  void set_application_sink(ApplicationSink *, KirinoServiceID) noexcept;
  Parser(const Parser &) = delete;
  Parser &operator=(const Parser &) = delete;
  KirinoStatus feed(std::span<const uint8_t>, uint64_t physical_offset);
  KirinoStatus next(std::shared_ptr<const Sample> &);
  KirinoStatus finish();
  KirinoStatus reset(KirinoObservationID);
  void cancel() noexcept;
  std::shared_ptr<const Information> information() const;
  InformationState information_state() const;
  KirinoServiceSelectionInfo selection_info() const;
  KirinoAcquisitionItem program_state(const ProgramSubject &) const;
  KirinoAcquisitionItem service_state(const TableSource &) const;
  Diagnostics diagnostics() const;
  uint64_t native_epoch() const noexcept;
  uint64_t timeline_breaks() const noexcept;
  bool has_timeline_origin() const noexcept;
  std::optional<int64_t> timeline_origin() const noexcept;
  std::optional<uint64_t> first_packet_offset() const noexcept;
  // Places the first acquisition on the timeline of an earlier acquisition of
  // the same source, given its origin in NTP-based microseconds.
  void continue_timeline(int64_t origin_us) noexcept;
  const catalog::Identities *identity_registry() const noexcept;
  std::optional<RestartReceipt>
  restart_receipt(KirinoServiceID, uint64_t dependencies_begin = UINT64_MAX) const noexcept;
};
} // namespace kirino::mmt
