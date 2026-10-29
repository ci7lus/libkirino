// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/sample.hpp"

namespace kirino::catalog {
class Identities;
}

namespace kirino::mmt {
enum class Collection { playback, information };

struct Diagnostics {
  uint64_t malformed = 0, unsupported = 0, discontinuities = 0, resource_limits = 0;
};

class Information {
  friend class Parser;
  std::shared_ptr<const Reservation> reservation_;

public:
  struct Service {
    catalog::MMTServiceKey transport;
    KirinoServiceID id{};
  };

  KirinoObservationID observation{};
  uint64_t revision = 0;
  std::vector<Service> services;
  std::vector<std::shared_ptr<const TrackConfiguration>> tracks;
};

class Parser final {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  Parser(KirinoObservationID, std::shared_ptr<catalog::Identities>, uint64_t observer, Budget,
         Collection = Collection::playback);
  ~Parser();
  Parser(const Parser &) = delete;
  Parser &operator=(const Parser &) = delete;
  KirinoStatus feed(std::span<const uint8_t>, uint64_t physical_offset);
  KirinoStatus next(std::shared_ptr<const Sample> &);
  KirinoStatus finish();
  KirinoStatus reset(KirinoObservationID);
  void cancel() noexcept;
  std::shared_ptr<const Information> information() const;
  Diagnostics diagnostics() const;
};
} // namespace kirino::mmt
