// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/context.hpp"
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace aribtlv {
struct DataDirectoryTable;
struct DataAssetManagementTable;
struct DataUnit;
struct LayoutConfiguration;
struct StreamEvent;
struct ViewerParticipationNotification;
} // namespace aribtlv

namespace kirino::mmt {
class NtpObservation;

struct ApplicationEventRoute {
  uint8_t tag = 0;
  uint16_t packet = 0;
  bool operator==(const ApplicationEventRoute &) const = default;
};

struct ApplicationRoute {
  KirinoServiceID service{};
  ContextKey context;
  uint64_t flow_generation = 0;
  uint16_t ait_packet = 0;
  bool dt_message_flag = false;
  std::optional<uint16_t> dt_packet;
  uint8_t document_resolution = 0;
  uint64_t data_generation = 0;
  uint16_t mpt_packet = 0;
  std::array<ApplicationEventRoute, 10> event_routes{};
  uint8_t event_route_count = 0;
  uint64_t completion_offset = 0;

  bool same_ait_source(const ApplicationRoute &other) const noexcept;
  bool operator==(const ApplicationRoute &other) const noexcept;
};

struct BroadcastApplicationEntry {
  std::string base_directory, initial_path;
};

struct HttpApplicationEntry {
  std::string url;
};

using ApplicationEntry = std::variant<BroadcastApplicationEntry, HttpApplicationEntry>;

struct ApplicationProfile {
  uint16_t id = 0;
  uint8_t major = 0, minor = 0, micro = 0;
};

struct ApplicationPermission {
  uint16_t bitmap = 0;
  // An explicit rule with no URLs covers all managed URLs.
  std::vector<std::string> managed_urls;
};
enum class ApplicationPermissionState { missing, invalid, declared };
enum class ApplicationDescriptorState { missing, invalid, declared };

struct Application {
  uint16_t organization_id = 0;
  uint32_t application_id = 0;
  uint8_t control_code = 0;
  std::optional<bool> present_application_priority;
  ApplicationDescriptorState descriptor_state = ApplicationDescriptorState::missing;
  uint8_t visibility = 0, application_priority = 0;
  bool service_bound = false, recording_supported = true;
  std::vector<ApplicationProfile> profiles;
  ApplicationPermissionState permission_state = ApplicationPermissionState::missing;
  std::vector<ApplicationPermission> permissions;
  std::optional<ApplicationEntry> transport;

  const ApplicationEntry *entry(const ApplicationRoute &) const noexcept;
};

struct MhAit {
  uint8_t version = 0;
  uint64_t completion_offset = 0;
  std::vector<Application> applications;
};

std::optional<MhAit> parse_mh_ait(std::span<const uint8_t> message);

// Synchronous, ordered notifications with arguments borrowed for the call.
struct ApplicationSink {
  virtual ~ApplicationSink() = default;
  virtual void on_application_route(const std::optional<ApplicationRoute> &) noexcept = 0;

  virtual void on_application_route_repeat(const ApplicationRoute &, uint64_t) noexcept {}

  // A failed publication can retry on the next wire repeat.
  virtual bool on_mh_ait(const MhAit &, std::span<const uint8_t> wire) noexcept = 0;

  virtual void on_mh_ait_repeat(const MhAit &, std::span<const uint8_t>) noexcept {}

  virtual void on_application_ntp(const NtpObservation *) noexcept {}

  virtual void on_application_input_end(uint64_t) noexcept {}

  virtual void on_application_input_consumed(uint64_t) noexcept {}

  virtual void on_layout(const aribtlv::LayoutConfiguration &) noexcept {}

  virtual bool on_stream_event(const aribtlv::StreamEvent &, uint8_t) noexcept { return false; }

  virtual bool on_viewer(const aribtlv::ViewerParticipationNotification &, uint8_t) noexcept {
    return false;
  }

  virtual std::shared_ptr<std::pmr::memory_resource> application_data_storage() const noexcept {
    return {};
  }

  virtual void on_data_directory(const aribtlv::DataDirectoryTable &, size_t) noexcept {}

  virtual void on_data_management(const aribtlv::DataAssetManagementTable &, size_t) noexcept {}

  virtual void on_data_unit(aribtlv::DataUnit &&) noexcept {}

  virtual void on_application_data_loss(KirinoStatus) noexcept {}
};
} // namespace kirino::mmt
