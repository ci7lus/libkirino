// SPDX-License-Identifier: MPL-2.0
#include "raw_journal.hpp"
#include "si/detail/section_crc.hpp"
#include <algorithm>
#include <chrono>

extern "C" uint64_t kirino_broadcast_uptime_ns(void) {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

namespace kirino::broadcast {
static uint8_t u8(std::byte b) { return std::to_integer<uint8_t>(b); }

std::optional<RawLoss> validate_raw(std::span<const std::byte> bytes, RawSection &out) noexcept {
  if (bytes.size() < 3u)
    return RawLoss::malformed;
  const auto id = u8(bytes[0]);
  const bool program_table = id == 0x00u || id == 0x02u;
  const auto length = ((u8(bytes[1]) & 15u) << 8u) | u8(bytes[2]);
  if ((!program_table && (u8(bytes[1]) & 0x30u) != 0x30u) || length + 3u != bytes.size())
    return RawLoss::malformed;
  out.table_id = id;
  if (id == 0x70u || id == 0x73u) {
    // TDT/TOT use reserved_future_use=1 and section_syntax_indicator=0.
    if ((u8(bytes[1]) & 0xf0u) != 0x70u)
      return RawLoss::unsupported_header;
    if (id == 0x70u) {
      if (length != 5u)
        return RawLoss::malformed;
      return std::nullopt;
    }
    if (length > 1021u || bytes.size() < 14u || (u8(bytes[8]) & 0xf0u) != 0xf0u)
      return RawLoss::malformed;
    const auto descriptors = ((u8(bytes[8]) & 15u) << 8u) | u8(bytes[9]);
    if (descriptors + 14u != bytes.size())
      return RawLoss::malformed;
    // Descriptor envelope only; neither civil time nor descriptor payload is
    // decoded.
    std::size_t position = 10u;
    while (position < bytes.size() - 4u) {
      if (bytes.size() - 4u - position < 2u)
        return RawLoss::malformed;
      const auto count = u8(bytes[position + 1u]);
      position += 2u;
      if (count > bytes.size() - 4u - position)
        return RawLoss::malformed;
      position += count;
    }
  } else {
    const bool dsmcc = id >= 0x3b && id <= 0x3d;
    const bool mpeg = id == 0x00u || id == 0x02u || dsmcc;
    if (program_table ? (u8(bytes[1]) & 0x80u) == 0
                      : (u8(bytes[1]) & 0xf0u) != (mpeg ? 0xb0u : 0xf0u))
      return RawLoss::unsupported_header;
    // STD-B10 Part 2 section envelopes: EIT and BIT allow 4093;
    // PAT/PMT, NIT/BAT/SDT and TOT allow 1021. Payloads remain raw.
    const bool extended = dsmcc || (id >= 0x4eu && id <= 0x6fu) || id == 0xc4u;
    const std::size_t minimum = dsmcc                                         ? 12u
                                : id == 0x00u                                 ? 12u
                                : id == 0x02u                                 ? 16u
                                : (id == 0x40u || id == 0x41u || id == 0x4au) ? 16u
                                : (id == 0x42u || id == 0x46u)                ? 15u
                                : id == 0xc4u                                 ? 14u
                                                                              : 18u;
    if (length > (extended ? 4093u : 1021u) || bytes.size() < minimum ||
        (!program_table && !dsmcc && (u8(bytes[5]) & 0xc0u) != 0xc0u) ||
        u8(bytes[6]) > u8(bytes[7]))
      return RawLoss::malformed;
    out.table_id_extension = static_cast<std::uint16_t>((u8(bytes[3]) << 8u) | u8(bytes[4]));
    out.version = static_cast<std::uint8_t>((u8(bytes[5]) >> 1u) & 31u);
    out.current_next = (u8(bytes[5]) & 1u) != 0;
    out.section_number = u8(bytes[6]);
    out.last_section_number = u8(bytes[7]);
  }
  if (!section_crc_valid(bytes))
    return RawLoss::crc;
  out.crc_valid = true;
  return std::nullopt;
}

bool raw_table_supported(std::uint8_t id) noexcept {
  return (id >= 0x3b && id <= 0x3d) || id == 0x00u || id == 0x02u || id == 0x40u || id == 0x41u ||
         id == 0x42u || id == 0x46u || id == 0x4au || (id >= 0x4eu && id <= 0x6fu) || id == 0x70u ||
         id == 0x73u || id == 0xc4u;
}

RawJournal::RawJournal(std::shared_ptr<BroadcastBudget> budget, KirinoBroadcastLimits limits,
                       KirinoObservationID observation, uint64_t request_revision)
    : budget_(std::move(budget)), limits_(limits), observation_(observation),
      request_revision_(request_revision) {}

void RawJournal::note_loss(RawLoss reason) {
  std::lock_guard lock(mutex_);
  losses_ |= static_cast<uint32_t>(reason);
  if (loss_revision_ != UINT64_MAX)
    ++loss_revision_;
}

bool RawJournal::append(TSSectionObservation section) {
  auto owned = std::make_shared<RawSection>();
  bool unchecked = !section.bytes.empty() && !raw_table_supported(u8(section.bytes[0]));
  if (unchecked) {
    auto &w = section.bytes;
    if (w.size() < 3 || size_t(((u8(w[1]) & 15) << 8) | u8(w[2])) + 3 != w.size()) {
      note_loss(RawLoss::malformed);
      return false;
    }
    owned->table_id = u8(w[0]);
  }
  if (auto failure = unchecked ? std::optional<RawLoss>{} : validate_raw(section.bytes, *owned)) {
    note_loss(*failure);
    return false;
  }
  auto cost = sizeof(RawSection) + 128 + section.bytes.capacity();
  if (cost > limits_.max_raw_bytes) {
    note_loss(RawLoss::capacity);
    return false;
  }
  owned->lease = budget_->reserve(cost, nullptr, false, LeaseKind::storage, LeaseCategory::raw);
  owned->bytes = std::move(section.bytes);
  auto &v = owned->view;
  v.pid = section.pid;
  v.table_id = owned->table_id;
  v.source_offset = section.source_offset;
  v.completion_source_offset = section.completion_source_offset;
  v.complete = true;
  v.gap_before = section.gap_before;
  v.integrity = unchecked ? KIRINO_RAW_INTEGRITY_UNCHECKED
                          : (owned->crc_valid ? KIRINO_RAW_INTEGRITY_CHECKED
                                              : KIRINO_RAW_INTEGRITY_NOT_PRESENT);
  v.has_extended_header = owned->table_id_extension.has_value();
  v.table_id_extension = owned->table_id_extension.value_or(0);
  v.version = owned->version.value_or(0);
  v.current_next = owned->current_next.value_or(false);
  v.section_number = owned->section_number.value_or(0);
  v.last_section_number = owned->last_section_number.value_or(0);
  v.bytes = reinterpret_cast<const uint8_t *>(owned->bytes.data());
  v.size = owned->bytes.size();
  std::lock_guard lock(mutex_);
  if (sequence_ >= UINT64_MAX - 1)
    throw api::Error{KIRINO_LIMIT};
  v.sequence = sequence_ + 1;
  history_.push_back(std::move(owned));
  retained_bytes_ += cost;
  ++sequence_;
  while (history_.size() > limits_.max_raw_sections || retained_bytes_ > limits_.max_raw_bytes) {
    retained_bytes_ -= sizeof(RawSection) + 128 + history_.front()->bytes.capacity();
    history_.pop_front();
    losses_ |= KIRINO_BROADCAST_GAP_EVICTED;
    if (loss_revision_ != UINT64_MAX)
      ++loss_revision_;
  }
  return true;
}

RawStats RawJournal::stats() const {
  std::lock_guard lock(mutex_);
  return {sequence_, loss_revision_, losses_};
}

uint64_t RawJournal::sequence() const {
  std::lock_guard lock(mutex_);
  return sequence_;
}

std::unique_ptr<KirinoRawPage> RawJournal::read(const KirinoRawRequest &request) const {
  auto result = std::make_unique<KirinoRawPage>();
  const auto count = std::min(request.max_sections, limits_.max_raw_page_sections);
  const auto max_bytes = std::min(request.max_bytes, limits_.max_raw_page_bytes);
  result->lease = budget_->reserve(
      sizeof(KirinoRawPage) + count * (sizeof(KirinoRawSectionView) + sizeof(result->owners[0])),
      nullptr, true);
  result->owners.reserve(count);
  result->sections.reserve(count);
  const uint64_t filter = raw_filter_identity(request);
  std::lock_guard lock(mutex_);
  auto &v = result->view;
  const auto earliest = history_.empty() ? sequence_ + 1 : history_.front()->view.sequence;
  v.gap.first_available_sequence = earliest;
  v.gap.last_available_sequence = sequence_;
  auto &next = v.next_cursor;
  next.observation = observation_;
  next.request_revision = request_revision_;
  next.journal = KIRINO_BROADCAST_RAW_JOURNAL;
  next.next_sequence = earliest;
  next.filter_identity = filter;
  bool baseline = !request.has_cursor || request.resynchronize;
  if (!baseline) {
    auto &c = request.cursor;
    auto foreign = raw_cursor_gap(c, observation_, request_revision_, filter);
    if (foreign) {
      v.gap.reasons = foreign;
      v.end = KIRINO_RAW_STALE;
      v.coverage = {KIRINO_ACQUISITION_STALE, 0};
      return result;
    }
    if (!c.next_sequence || c.next_sequence > sequence_ + 1 || c.loss_revision > loss_revision_)
      throw api::Error{KIRINO_INVALID_DATA};
    next = c;
  } else {
    next.loss_revision = loss_revision_;
    next.resynchronizing = true;
  }
  if (next.next_sequence < earliest) {
    v.gap.reasons |= KIRINO_BROADCAST_GAP_EVICTED;
    v.gap.has_lost_range = true;
    v.gap.first_lost_sequence = next.next_sequence;
    v.gap.last_lost_sequence = earliest - 1;
    next.next_sequence = earliest;
  }
  if (next.loss_revision < loss_revision_ || next.resynchronizing)
    v.gap.reasons |= losses_;
  if (next.resynchronizing && next.loss_revision != loss_revision_)
    next.resynchronizing = false;
  size_t bytes = 0;
  v.end = KIRINO_RAW_PAGE_END;
  for (const auto &section : history_) {
    if (section->view.sequence < next.next_sequence)
      continue;
    if (request.deadline_uptime_ns && kirino_broadcast_uptime_ns() >= request.deadline_uptime_ns) {
      v.end = KIRINO_RAW_DEADLINE;
      break;
    }
    auto &s = section->view;
    bool matches = (!request.has_pid || request.pid == s.pid) &&
                   (!request.has_table_id || request.table_id == s.table_id);
    if (matches) {
      if (result->sections.size() >= count) {
        v.end = KIRINO_RAW_COUNT_LIMIT;
        break;
      }
      auto cost = sizeof(RawSection) + 128 + section->bytes.capacity();
      if (cost > max_bytes - bytes) {
        v.end = KIRINO_RAW_BYTE_LIMIT;
        break;
      }
      result->owners.push_back(section);
      result->sections.push_back(s);
      bytes += cost;
    }
    next.next_sequence = s.sequence + 1;
  }
  if (request.deadline_uptime_ns && kirino_broadcast_uptime_ns() >= request.deadline_uptime_ns)
    v.end = KIRINO_RAW_DEADLINE;
  if (v.end == KIRINO_RAW_PAGE_END) {
    next.next_sequence = sequence_ + 1;
    if (next.resynchronizing && next.loss_revision == loss_revision_)
      next.resynchronizing = false;
  }
  v.has_more = next.next_sequence <= sequence_;
  v.coverage = {(v.gap.reasons || v.end != KIRINO_RAW_PAGE_END)
                    ? KIRINO_ACQUISITION_PARTIAL
                    : (sequence_ ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_UNOBSERVED),
                0};
  v.sections = result->sections.data();
  v.section_count = result->sections.size();
  v.diagnostic_revision = loss_revision_;
  return result;
}
} // namespace kirino::broadcast
