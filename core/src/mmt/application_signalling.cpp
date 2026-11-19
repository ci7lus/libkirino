// SPDX-License-Identifier: MPL-2.0
#include "application_signalling.hpp"
#include "si/detail/section_crc.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <span>
#include <string_view>

namespace kirino::mmt {
namespace {
using Bytes = std::span<const uint8_t>;

uint16_t u16(Bytes bytes) noexcept { return uint16_t(bytes[0] << 8) | bytes[1]; }

uint32_t u32(Bytes bytes) noexcept { return (uint32_t(u16(bytes)) << 16) | u16(bytes.subspan(2)); }

std::string_view text(Bytes bytes) noexcept {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

struct Cursor {
  Bytes remaining;

  std::optional<Bytes> take(size_t size) noexcept {
    if (size > remaining.size())
      return std::nullopt;
    const auto result = remaining.first(size);
    remaining = remaining.subspan(size);
    return result;
  }

  std::optional<Bytes> string8() noexcept {
    const auto size = take(1);
    if (!size)
      return std::nullopt;
    return take((*size)[0]);
  }
};

bool hex(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

bool alphanumeric(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool uri_characters(std::string_view value) noexcept {
  constexpr std::string_view punctuation = "-._~:/?#[]@!$&'()*+,;=";
  for (size_t i = 0; i < value.size(); ++i) {
    const auto c = value[i];
    if (c == '%') {
      if (value.size() - i < 3 || !hex(value[i + 1]) || !hex(value[i + 2]))
        return false;
      i += 2;
    } else if (!alphanumeric(c) && punctuation.find(c) == std::string_view::npos)
      return false;
  }
  return true;
}

bool ip_literal(std::string_view host) noexcept {
  if (host.starts_with('v') || host.starts_with('V')) {
    const auto dot = host.find('.');
    return dot != std::string_view::npos && dot > 1 && dot + 1 < host.size() &&
           std::ranges::all_of(host.substr(1, dot - 1), hex) &&
           std::ranges::all_of(host.substr(dot + 1), [](char c) {
             constexpr std::string_view punctuation = "-._~!$&'()*+,;=:";
             return alphanumeric(c) || punctuation.find(c) != std::string_view::npos;
           });
  }
  std::array<char, INET6_ADDRSTRLEN> address_text{};
  if (host.size() >= address_text.size())
    return false;
  std::ranges::copy(host, address_text.begin());
  in6_addr address{};
  return inet_pton(AF_INET6, address_text.data(), &address) == 1;
}

bool http_base(std::string_view base) noexcept {
  const auto prefix = base.find("://");
  if (prefix == std::string_view::npos || !base.ends_with('/') || !uri_characters(base) ||
      base.find_first_of("?#") != std::string_view::npos)
    return false;
  const auto scheme = base.substr(0, prefix);
  constexpr auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
  if (!std::ranges::equal(scheme, std::string_view("http"), {}, lower) &&
      !std::ranges::equal(scheme, std::string_view("https"), {}, lower))
    return false;
  const auto path = base.substr(prefix + 3);
  const auto authority = path.substr(0, path.find('/'));
  if (authority.empty() || authority.find('@') != std::string_view::npos)
    return false;
  std::string_view port;
  if (authority.starts_with('[')) {
    const auto bracket = authority.find(']');
    if (bracket == std::string_view::npos || !ip_literal(authority.substr(1, bracket - 1)))
      return false;
    const auto suffix = authority.substr(bracket + 1);
    if (suffix.empty())
      return true;
    if (!suffix.starts_with(':'))
      return false;
    port = suffix.substr(1);
  } else {
    if (authority.find_first_of("[]") != std::string_view::npos)
      return false;
    const auto colon = authority.find(':');
    if (colon == std::string_view::npos)
      return true;
    if (colon == 0)
      return false;
    port = authority.substr(colon + 1);
  }
  return !port.empty() && std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; });
}

bool relative_path(std::string_view path) noexcept {
  const auto head = path.substr(0, path.find_first_of("/?#"));
  return !head.empty() && head.find(':') == std::string_view::npos && uri_characters(path);
}

std::optional<ApplicationEntry> entry(Bytes selector, Bytes location) {
  if (selector.size() < 5)
    return std::nullopt;
  const auto protocol = u16(selector);
  Cursor payload{selector.subspan(3)};
  const auto base_bytes = payload.string8();
  if (!base_bytes || payload.remaining.size() != 1 || payload.remaining[0] != 0)
    return std::nullopt;
  const auto base = text(*base_bytes);
  const auto path = text(location);
  if (!relative_path(path))
    return std::nullopt;
  if (protocol == 0x0003 && http_base(base))
    return HttpApplicationEntry{std::string(base) + std::string(path)};
  if (protocol == 0x0005 && base.ends_with('/') && relative_path(base) &&
      base.find_first_of("?#") == std::string_view::npos)
    return BroadcastApplicationEntry{std::string(base), std::string(path)};
  return std::nullopt;
}

bool permissions(Bytes payload, std::vector<ApplicationPermission> &result) {
  Cursor rules{payload};
  if (payload.empty())
    return false;
  while (!rules.remaining.empty()) {
    const auto header = rules.take(4);
    if (!header || (*header)[0] != 1 || (*header)[3] > 10)
      return false;
    ApplicationPermission rule{u16(header->subspan(1)), {}};
    for (unsigned i = 0; i < (*header)[3]; ++i) {
      const auto region = rules.string8();
      if (!region || region->empty() || !uri_characters(text(*region)))
        return false;
      rule.managed_urls.emplace_back(text(*region));
    }
    result.push_back(std::move(rule));
  }
  return true;
}

bool application_descriptors(Bytes descriptors, Application &application) {
  std::optional<Bytes> app, location;
  std::array<std::optional<Bytes>, 256> selectors{};
  bool invalid_entry = false, invalid_permission = false;
  unsigned permission_count = 0, application_count = 0;
  Cursor cursor{descriptors};
  while (!cursor.remaining.empty()) {
    const auto tag_bytes = cursor.take(2);
    if (!tag_bytes)
      return false;
    const auto tag = u16(*tag_bytes);
    const size_t width = tag < 0x4000 || (tag >= 0x8000 && tag < 0xf000) ? 1
                         : tag < 0x7000 || tag >= 0xf000                 ? 2
                                                                         : 4;
    const auto length = cursor.take(width);
    if (!length)
      return false;
    const auto payload = cursor.take(width == 1   ? (*length)[0]
                                     : width == 2 ? u16(*length)
                                                  : u32(*length));
    if (!payload)
      return false;
    switch (tag) {
    case 0x8029:
      ++application_count;
      invalid_entry |= app.has_value();
      if (!app)
        app = payload;
      break;
    case 0x802a:
      if (payload->size() < 3) {
        invalid_entry = true;
      } else {
        auto &slot = selectors[(*payload)[2]];
        if (slot)
          slot = Bytes{};
        else
          slot = payload;
      }
      break;
    case 0x802b:
      invalid_entry |= location.has_value();
      if (!location)
        location = payload;
      break;
    case 0x802c:
      ++permission_count;
      if (permission_count > 2 || !permissions(*payload, application.permissions))
        invalid_permission = true;
      break;
    case 0x803b: // MH-playback application, location and expiration descriptors.
    case 0x803c:
    case 0x803d:
      application.recording_supported = false;
      break;
    default:
      break;
    }
  }
  if (invalid_permission) {
    application.permissions.clear();
    application.permission_state = ApplicationPermissionState::invalid;
  } else if (permission_count) {
    application.permission_state = ApplicationPermissionState::declared;
  }
  if (!app)
    return true;
  application.descriptor_state = ApplicationDescriptorState::invalid;
  if (application_count != 1 || app->empty())
    return true;
  const auto profiles_size = (*app)[0];
  if (profiles_size % 5 || app->size() < size_t(profiles_size) + 3)
    return true;
  for (size_t i = 1; i < size_t(profiles_size) + 1; i += 5) {
    const auto profile = app->subspan(i, 5);
    application.profiles.push_back({u16(profile), profile[2], profile[3], profile[4]});
  }
  application.present_application_priority = ((*app)[1 + profiles_size] & 1) != 0;
  application.visibility = ((*app)[1 + profiles_size] >> 5) & 3;
  application.service_bound = ((*app)[1 + profiles_size] & 0x80) != 0;
  application.application_priority = (*app)[2 + profiles_size];
  application.descriptor_state = ApplicationDescriptorState::declared;
  if (!invalid_entry && location && app->size() == size_t(profiles_size) + 4) {
    const auto &selector = selectors[app->back()];
    if (selector)
      application.transport = entry(*selector, *location);
  }
  return true;
}
} // namespace

bool ApplicationRoute::same_ait_source(const ApplicationRoute &other) const noexcept {
  return service.source.value == other.service.source.value &&
         service.value == other.service.value && context == other.context &&
         flow_generation == other.flow_generation && ait_packet == other.ait_packet;
}

bool ApplicationRoute::operator==(const ApplicationRoute &other) const noexcept {
  return same_ait_source(other) && mpt_packet == other.mpt_packet &&
         dt_message_flag == other.dt_message_flag && dt_packet == other.dt_packet &&
         document_resolution == other.document_resolution &&
         data_generation == other.data_generation && event_route_count == other.event_route_count &&
         event_routes == other.event_routes;
}

const ApplicationEntry *Application::entry(const ApplicationRoute &route) const noexcept {
  if (!transport ||
      (std::holds_alternative<BroadcastApplicationEntry>(*transport) && !route.dt_packet))
    return nullptr;
  return &*transport;
}

std::optional<MhAit> parse_mh_ait(Bytes message) {
  if (message.size() < 5 + 16 || message.size() > 5 + 4096 || u16(message) != 0x8000 ||
      u16(message.subspan(3)) != message.size() - 5)
    return std::nullopt;
  const auto section = message.subspan(5);
  const auto header = u16(section.subspan(1));
  // STD-B60 1.14-E1 §10.3.2.1 starts numbering at zero. TR-B39 2.5-E1
  // Table 6-9 uses 1/1. Accept both complete single-section forms.
  if (section[0] != 0x9c || (header & 0xf000) != 0xf000 ||
      (header & 0x0fff) != section.size() - 3 || u16(section.subspan(3)) != 0x0011 ||
      (section[5] & 0xc1) != 0xc1 || section[6] != section[7] || section[7] > 1 ||
      (u16(section.subspan(8)) & 0x0fff) != 0 ||
      (u16(section.subspan(10)) & 0x0fff) != section.size() - 16 ||
      !broadcast::section_crc_valid(std::as_bytes(section)))
    return std::nullopt;

  MhAit result;
  result.version = (section[5] >> 1) & 0x1f;
  Cursor loop{section.subspan(12, section.size() - 16)};
  while (!loop.remaining.empty()) {
    const auto app = loop.take(9);
    if (!app || result.applications.size() == 8)
      return std::nullopt;
    const auto descriptors = loop.take(u16(app->subspan(7)) & 0x0fff);
    if (!descriptors)
      return std::nullopt;
    Application application;
    application.organization_id = u16(*app);
    application.application_id = u32(app->subspan(2));
    application.control_code = (*app)[6];
    if (!application_descriptors(*descriptors, application))
      return std::nullopt;
    result.applications.push_back(std::move(application));
  }
  return result;
}
} // namespace kirino::mmt
