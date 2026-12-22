// SPDX-License-Identifier: MPL-2.0
#include "commercial/end_marker.hpp"
#include "broadcast/event_authority.hpp"
#include "si/detail/section_assembler.hpp"
#include "transport/ts_framer.hpp"
#include <algorithm>
#include <compare>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace kirino::commercial {
namespace {
namespace ts = kirino::broadcast;
using SectionStatus = ts::TSSectionStatus;

constexpr size_t kMaxEventSections = 128;
constexpr size_t kMaxMarkers = 64;
constexpr uint64_t kTicksPerUs = 27;
constexpr uint64_t kClockPeriod = (uint64_t{1} << 33) * 300;
constexpr uint64_t kMaxClockGap = 200'000 * kTicksPerUs;
constexpr uint64_t kMaxNoticeAge = 1'000'000 * kTicksPerUs;

uint64_t clock_delta(uint64_t first, uint64_t last) {
  return last >= first ? last - first : kClockPeriod - first + last;
}

struct ClockInterval {
  uint64_t start, length;

  bool contains(uint64_t before, uint64_t gap) const {
    const auto position = clock_delta(start, before);
    return position <= length && gap <= length - position;
  }
};

struct ClockSample {
  uint64_t ticks, offset;
};

struct EventScope {
  uint16_t pid;
  uint8_t data_event_id;
  auto operator<=>(const EventScope &) const = default;
};

struct EventGroup {
  EventScope scope;
  uint16_t id;
  auto operator<=>(const EventGroup &) const = default;
};

struct NcNotice {
  uint16_t message_id;
  uint64_t completion_offset, preceding_clock;
};

struct GroupEvidence {
  std::optional<uint8_t> version;
  std::optional<NcNotice> notice;
  std::optional<NcNotice> recent_notice;
  std::string recent_payload;
};

struct PendingMarker {
  EventGroup group;
  uint64_t completion_offset, notice_clock;
};

bool is_nc_notice(std::string_view payload) {
  return payload.size() == 6 && payload.starts_with("NC") && payload.back() == ' ' &&
         std::all_of(payload.begin() + 2, payload.begin() + 5,
                     [](char digit) { return digit >= '0' && digit <= '9'; });
}

class MarkerScan final : public transport::PacketSink {
public:
  MarkerScan(uint16_t service, uint16_t audio, ClockInterval interval, bool fresh_only)
      : service_(service), audio_(audio), interval_(interval), fresh_only_(fresh_only) {
    failed_ = sections_.subscribe(0) != SectionStatus::accepted;
  }

  EndMarkerStatus status() const {
    if (confirmed_)
      return EndMarkerStatus::confirmed;
    // A routed service needs a clock pair in the interval. A pending end needs
    // its closing clock, even if earlier pairs were complete.
    if (failed_ || !pcr_pid_ || lost_event_route_ || pending_ ||
        (!routes_.empty() && !has_clock_pair_))
      return EndMarkerStatus::unavailable;
    // Without an event route there is nothing the rest of the interval could add.
    if (!routes_.empty() && !clock_covers_interval())
      return EndMarkerStatus::partial;
    return EndMarkerStatus::absent;
  }

private:
  // Clock gaps fail the scan, so the first and last samples bound what it saw.
  bool clock_covers_interval() const {
    if (!first_clock_ || !clock_)
      return false;
    const auto first = clock_delta(interval_.start, *first_clock_);
    const auto last = clock_delta(interval_.start, clock_->ticks);
    const bool from_start = !first || first >= kClockPeriod / 2;
    return from_start && last >= interval_.length && last < kClockPeriod / 2;
  }

  void packet(std::span<const uint8_t> packet, uint64_t offset, size_t) override {
    if (failed_ || confirmed_)
      return;
    const uint16_t pid = uint16_t(((packet[1] & 0x1f) << 8) | packet[2]);
    if (pcr_pid_ && pid == *pcr_pid_) {
      observe_clock(packet, offset);
      if (failed_ || confirmed_)
        return;
    }
    const bool is_pmt = program_ && pid == program_->pmt_pid;
    auto route = routes_.find(pid);
    if (pid != 0 && !is_pmt && route == routes_.end())
      return;
    const auto result = sections_.feed_packet(std::as_bytes(packet), offset);
    if (result.status == SectionStatus::gap || result.status == SectionStatus::malformed ||
        result.status == SectionStatus::capacity_exceeded ||
        std::any_of(result.sections.begin(), result.sections.end(),
                    [](const auto &section) { return section.gap_before; })) {
      if (pid == 0 || is_pmt) {
        failed_ = true;
      } else {
        // Other carousel PIDs may carry only modules. Losing the last route or
        // one that already supplied events makes a negative scan inconclusive.
        routes_.erase(route);
        const auto removed =
            std::erase_if(groups_, [&](const auto &group) { return group.first.scope.pid == pid; });
        if (routes_.empty() || removed)
          lost_event_route_ = true;
        if (pending_ && pending_->group.scope.pid == pid)
          pending_.reset();
      }
      return;
    }
    for (const auto &section : result.sections) {
      if (pid == 0 && section.bytes[0] == std::byte{0x00})
        observe_pat(section.bytes);
      else if (is_pmt && section.bytes[0] == std::byte{0x02})
        observe_pmt(section.bytes);
      else if (route != routes_.end() && section.bytes[0] == std::byte{0x3d})
        observe_event(section, route->second);
      if (failed_)
        return;
    }
  }

  void gap(uint64_t) override {
    if (!confirmed_)
      failed_ = true;
  }

  void observe_pat(std::span<const std::byte> section) {
    const auto status = pat_.ingest(section);
    if (status == SectionStatus::duplicate || status == SectionStatus::unsupported ||
        (status == SectionStatus::incomplete && !program_))
      return;
    if (status != SectionStatus::accepted) {
      failed_ = true;
      return;
    }
    const auto &snapshot = *pat_.snapshot();
    const auto selected =
        std::find_if(snapshot.programs.begin(), snapshot.programs.end(),
                     [&](const auto &program) { return program.first == service_; });
    if (selected == snapshot.programs.end()) {
      failed_ = true;
      return;
    }
    const ts::ProgramMapIdentity identity{
        {}, snapshot.transport_stream_id, service_, selected->second};
    if (program_) {
      failed_ = *program_ != identity;
      return;
    }
    program_ = identity;
    failed_ = sections_.subscribe(identity.pmt_pid) != SectionStatus::accepted;
  }

  void observe_pmt(std::span<const std::byte> section) {
    const bool had_map = pmt_.snapshot().has_value();
    const auto status = pmt_.ingest(*program_, section);
    if (status == SectionStatus::duplicate || status == SectionStatus::unsupported ||
        (status == SectionStatus::incomplete && !had_map))
      return;
    if (status != SectionStatus::accepted || had_map) {
      failed_ = true;
      return;
    }
    const auto &map = *pmt_.snapshot();
    if (map.pcr_pid == 0x1fff ||
        std::none_of(map.components.begin(), map.components.end(),
                     [&](const auto &component) { return component.elementary_pid == audio_; })) {
      failed_ = true;
      return;
    }
    pcr_pid_ = map.pcr_pid;
    for (const auto &component : map.components) {
      if (!component.component_id || !component.bxml_info || !component.bxml_info->carousel_info ||
          !component.bxml_info->carousel_info->event_section)
        continue;
      const auto pid = component.elementary_pid;
      if (sections_.subscribe(pid) != SectionStatus::accepted) {
        failed_ = true;
        return;
      }
      ts::TransportContext context;
      context.pid = pid;
      context.component_id = component.component_id;
      context.data_event_id = component.bxml_info->carousel_info->data_event_id;
      routes_.emplace(pid, context);
    }
  }

  void observe_clock(std::span<const uint8_t> packet, uint64_t offset) {
    if ((packet[1] & 0x80) || (packet[3] & 0xc0) || !(packet[3] & 0x30)) {
      failed_ = true;
      return;
    }
    if (!(packet[3] & 0x20) || packet[4] == 0)
      return;
    if (packet[4] > 183 || (packet[5] & 0x80)) {
      failed_ = true;
      return;
    }
    if (!(packet[5] & 0x10))
      return;
    const uint16_t extension = uint16_t(((packet[10] & 1) << 8) | packet[11]);
    if (packet[4] < 7 || extension >= 300) {
      failed_ = true;
      return;
    }
    const uint64_t base = (uint64_t(packet[6]) << 25) | (uint64_t(packet[7]) << 17) |
                          (uint64_t(packet[8]) << 9) | (uint64_t(packet[9]) << 1) |
                          (packet[10] >> 7);
    const ClockSample sample{base * 300 + extension, offset + 6};
    if (clock_) {
      const auto elapsed = clock_delta(clock_->ticks, sample.ticks);
      if (!elapsed || elapsed > kMaxClockGap) {
        failed_ = true;
        return;
      }
      const bool in_interval = interval_.contains(clock_->ticks, elapsed);
      has_clock_pair_ |= in_interval;
      confirmed_ = pending_ && clock_->offset < pending_->completion_offset &&
                   pending_->completion_offset <= sample.offset && in_interval &&
                   clock_delta(pending_->notice_clock, sample.ticks) <= kMaxNoticeAge;
    }
    pending_.reset();
    clock_ = sample;
    if (!first_clock_)
      first_clock_ = sample.ticks;
  }

  void observe_event(const ts::TSSectionObservation &section, const ts::TransportContext &route) {
    if (++event_sections_ > kMaxEventSections) {
      failed_ = true;
      return;
    }
    ts::ParsedCarouselMessage parsed;
    using Status = ts::CarouselStatus;
    const auto parsed_status = ts::parse_ts_dsmcc_section(section.bytes, route, parsed);
    if (parsed_status != Status::accepted) {
      if (parsed_status != Status::unsupported)
        lost_event_route_ = true;
      return;
    }
    const EventScope scope{section.pid, parsed.data_event_id};
    const EventGroup key{scope, parsed.table_id_extension};
    auto &authority = authorities_.try_emplace(scope).first->second;
    const auto before_loss = authority.loss_revision();
    const auto status = authority.accept(section.bytes, route, parsed);
    const bool lost_scope = status == Status::gap || (status != Status::conflict &&
                                                      authority.loss_revision() != before_loss);
    if (lost_scope || status == Status::conflict || status == Status::capacity_exceeded ||
        status == Status::malformed)
      lost_event_route_ = true;
    if (lost_scope) {
      std::erase_if(groups_, [&](const auto &entry) { return entry.first.scope == scope; });
      if (pending_ && pending_->group.scope == scope)
        pending_.reset();
    }
    auto &group = groups_[key];
    const bool replaces_version =
        status == Status::accepted && group.version && *group.version != parsed.section_version;
    if (status == Status::accepted)
      group.version = parsed.section_version;
    if (status == Status::conflict) {
      group.notice.reset();
      group.recent_notice.reset();
    }
    const auto preceding_notice = fresh_only_ ? group.recent_notice : group.notice;
    if (replaces_version)
      group.notice.reset();
    if (pending_ && pending_->group == key && (status == Status::conflict || replaces_version))
      pending_.reset();
    const auto payload = authority.take_payload();
    const auto &events = status == Status::accepted ? payload.events : parsed.events;
    const bool coherent = clock_ && !authority.gap();
    for (const auto &event : events) {
      if (event.time_kind != ts::EventTimeKind::immediate || event.message_type != 1 ||
          event.private_data.size() != 6)
        continue;
      const std::string_view message(reinterpret_cast<const char *>(event.private_data.data()), 6);
      if (is_nc_notice(message)) {
        if (coherent && (status == Status::accepted || status == Status::duplicate)) {
          group.recent_notice = group.notice =
              NcNotice{event.message_id, section.completion_source_offset, clock_->ticks};
          group.recent_payload = message;
        } else if (coherent && status == Status::stale && group.recent_notice &&
                   group.recent_notice->message_id == event.message_id &&
                   group.recent_payload == message) {
          // Only an identical, previously admitted notice can refresh the clock.
          // It can support a fresh end, never the legacy stale-end fallback.
          group.recent_notice =
              NcNotice{event.message_id, section.completion_source_offset, clock_->ticks};
        }
        continue;
      }
      if (fresh_only_ && status != Status::accepted)
        continue;
      if (message != "CM_END")
        continue;
      // Count the first observation even when it has no eligible clock bracket.
      const auto identity = std::pair{key, event.message_id};
      if (seen_.contains(identity))
        continue;
      if (seen_.size() >= kMaxMarkers) {
        failed_ = true;
        return;
      }
      seen_.insert(identity);
      // Some broadcasts interleave ES versions. The adjacent message IDs tie
      // the end to a current notice even when its ES version is older.
      if (coherent && !pending_ && (status == Status::accepted || status == Status::stale) &&
          preceding_notice &&
          preceding_notice->completion_offset < section.completion_source_offset &&
          clock_delta(preceding_notice->preceding_clock, clock_->ticks) < kMaxNoticeAge &&
          uint16_t(preceding_notice->message_id + 1) == event.message_id)
        pending_ =
            PendingMarker{key, section.completion_source_offset, preceding_notice->preceding_clock};
    }
  }

  uint16_t service_, audio_;
  ClockInterval interval_;
  bool fresh_only_;
  ts::TSSectionExtractor sections_;
  ts::ProgramAssociationCatalog pat_;
  ts::ProgramMapCatalog pmt_;
  std::optional<ts::ProgramMapIdentity> program_;
  std::optional<uint16_t> pcr_pid_;
  std::map<uint16_t, ts::TransportContext> routes_;
  std::map<EventScope, ts::EventAuthority> authorities_;
  std::map<EventGroup, GroupEvidence> groups_;
  std::set<std::pair<EventGroup, uint16_t>> seen_;
  std::optional<ClockSample> clock_;
  std::optional<PendingMarker> pending_;
  std::optional<uint64_t> first_clock_;
  size_t event_sections_ = 0;
  bool failed_ = false;
  bool lost_event_route_ = false;
  bool has_clock_pair_ = false;
  bool confirmed_ = false;
};
} // namespace

EndMarkerStatus check_break_end_marker(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                                       uint16_t audio_pid, EndMarkerInterval interval,
                                       bool fresh_only) {
  const auto length = (__int128(interval.last_us) - interval.first_us) * kTicksPerUs;
  if (bytes.empty() || bytes.size() > kMaxCompleteEndMarkerBytes || !ts_service_id || !audio_pid ||
      audio_pid >= 0x1fff || length <= 0 || length >= kClockPeriod / 2)
    return EndMarkerStatus::unavailable;
  // Compare PCR and audio in one clock cycle, including brackets that wrap.
  auto start = (__int128(interval.first_us) * kTicksPerUs) % kClockPeriod;
  if (start < 0)
    start += kClockPeriod;
  MarkerScan scan(ts_service_id, audio_pid, {uint64_t(start), uint64_t(length)}, fresh_only);
  transport::TSFramer framer;
  framer.feed(bytes, 0, true, scan);
  return scan.status();
}
} // namespace kirino::commercial
