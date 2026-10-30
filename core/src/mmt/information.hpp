// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/analysis.h"
#include "mmt/sample.hpp"
#include <array>
#include <string>

namespace kirino::mmt {
class Catalog;
class Parser;

class PackageRoster {
  friend class Parser;
  std::shared_ptr<const Reservation> reservation_;

public:
  struct Location {
    catalog::MMTServiceKey service;
    uint8_t type = 0;
    std::vector<uint8_t> bytes;
    std::optional<uint16_t> packet_id;
  };

  KirinoObservationID observation{};
  uint32_t context_id = 0;
  uint16_t source_packet_id = 0;
  uint8_t version = 0;
  uint64_t observed_offset = 0;
  std::vector<Location> packages;
};

class Inventory {
  friend class Parser;
  std::shared_ptr<const Reservation> reservation_;

public:
  struct Service {
    catalog::MMTServiceKey transport;
    KirinoServiceID id{};
    bool mpt_acquired = false;
    std::optional<uint16_t> mpt_source_packet;
    size_t unsupported_assets = 0;
  };

  uint64_t revision = 0;
  std::vector<Service> services;
  std::vector<std::shared_ptr<const TrackConfiguration>> tracks;
};

struct TableSource {
  uint32_t context_id = 0;
  uint16_t packet_id = 0, tlv_stream_id = 0, original_network_id = 0;
  uint8_t table_id = 0;
  auto operator<=>(const TableSource &) const = default;
};

struct ProgramSubject {
  TableSource source;
  uint16_t service_id = 0;
  auto operator<=>(const ProgramSubject &) const = default;
};

struct Text {
  std::string bytes;
  size_t invalid_count = 0;
  bool operator==(const Text &) const = default;
};

struct ServiceDescription {
  uint16_t service_id = 0;
  uint8_t service_type = 0, running_status = 0;
  bool eit_schedule = false, eit_present_following = false, free_ca_mode = false;
  Text provider, name;
  bool operator==(const ServiceDescription &) const = default;
};

class ServiceTable {
  friend class Catalog;
  std::shared_ptr<const Reservation> reservation_;

public:
  TableSource source;
  uint8_t version = 0;
  uint64_t observed_offset = 0;
  std::vector<ServiceDescription> services;
};

struct ExtendedItem {
  Text description, value;
  bool operator==(const ExtendedItem &) const = default;
};

struct Event {
  uint16_t id = 0;
  uint8_t running_status = 0;
  bool free_ca_mode = false;
  std::optional<int64_t> start_unix_ms;
  std::optional<uint32_t> duration_seconds;
  std::string language;
  Text title, description, extended_description;
  std::vector<ExtendedItem> extended_items;
  std::vector<std::array<uint8_t, 4>> genres;
  bool operator==(const Event &) const = default;
};

class PFSection {
  friend class Catalog;
  std::shared_ptr<const Reservation> reservation_;
  PFSection() = default;

public:
  uint8_t number = 0, last = 0, segment_last = 0, last_table = 0;
  uint64_t observed_offset = 0;
  std::optional<Event> event;
};

class PresentFollowing {
  friend class Catalog;
  std::shared_ptr<const Reservation> reservation_;
  PresentFollowing() = default;

public:
  ProgramSubject subject;
  uint8_t version = 0;
  std::shared_ptr<const PFSection> present, following;

  size_t event_count() const {
    return size_t(present->event.has_value()) + following->event.has_value();
  }
};

class TimeTable {
  friend class Catalog;
  std::shared_ptr<const Reservation> reservation_;

public:
  uint32_t context_id = 0;
  uint16_t packet_id = 0;
  int64_t unix_ms = 0;
  uint64_t observed_offset = 0;
};

class Information {
  friend class Catalog;
  std::shared_ptr<const Reservation> reservation_;

public:
  KirinoObservationID observation{};
  uint64_t revision = 0, typed_revision = 0, clock_revision = 0;
  std::shared_ptr<const Inventory> inventory;
  std::vector<std::shared_ptr<const PackageRoster>> rosters;
  std::vector<std::shared_ptr<const ServiceTable>> descriptions;
  std::vector<std::shared_ptr<const PresentFollowing>> programs;
  std::vector<std::shared_ptr<const TimeTable>> time_tables;
};

struct InformationState {
  uint64_t revision = 0;
  uint64_t unsupported_program_sections = 0;
  KirinoAcquisitionItem inventory{}, services{}, events{}, clock{}, clock_mapping{};
};
} // namespace kirino::mmt
