// SPDX-License-Identifier: MPL-2.0
#include "tlv_index.hpp"
#include "catalog/service_selection.hpp"
#include "input/input_internal.hpp"
#include "limits.hpp"
#include "mmt/association.hpp"
#include "timing/mmt_origin_head.hpp"
#include <algorithm>

namespace kirino::dvr {
namespace {
// Non-RAP checkpoints keep range ends and live edges current without
// indexing every access unit.
constexpr int64_t checkpoint_us = 250000;
// A presentation regression beyond this on one track starts a new timeline.
constexpr int64_t regression_us = 2000000;

bool at_least_apart(KirinoTime later, KirinoTime earlier, int64_t microseconds) {
  return __int128(later.value) * 1000000 * earlier.timescale -
             __int128(earlier.value) * 1000000 * later.timescale >=
         __int128(microseconds) * later.timescale * earlier.timescale;
}

mmt::Limits parse_limits() {
  mmt::Limits l;
  l.parser = {24 * 1024 * 1024, 256};
  l.catalog = {2 * 1024 * 1024, 256};
  l.samples = {18 * 1024 * 1024, 64};
  l.max_pending_samples = 16;
  l.index = {64 * 1024, 64};
  l.raw = {64 * 1024, 1};
  l.captions = {2 * 1024 * 1024, 64};
  l.caller_retention = {18 * 1024 * 1024, 256};
  return l;
}
} // namespace

bool TLVFramer::header(std::span<const uint8_t> b) noexcept {
  return b.size() >= 2 && b[0] == 0x7f &&
         (b[1] == 1 || b[1] == 2 || b[1] == 3 || b[1] == 0xfe || b[1] == 0xff);
}

void TLVFramer::feed(std::span<const uint8_t> bytes, uint64_t raw, TLVSink &sink) {
  if (bytes.size() > UINT64_MAX - raw)
    throw api::Error{KIRINO_INVALID_DATA};
  if (started_ && raw != next_) {
    if (synced_)
      sink.tlv_gap(next_);
    buffer_.clear();
    started_ = synced_ = false;
  }
  if (!started_) {
    buffer_offset_ = raw;
    started_ = true;
  }
  next_ = raw + bytes.size();
  while (!bytes.empty()) {
    const auto n = std::min(slice, bytes.size());
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.begin() + n);
    bytes = bytes.subspan(n);
    pump(sink);
  }
}

void TLVFramer::pump(TLVSink &sink) {
  size_t at = 0;
  const auto size = buffer_.size();
  while (size - at >= 4) {
    const auto *b = buffer_.data() + at;
    const auto available = size - at;
    if (!header({b, 2})) {
      if (synced_) {
        sink.tlv_gap(buffer_offset_ + at);
        synced_ = false;
      }
      ++at;
      continue;
    }
    const size_t total = 4 + (size_t(b[2]) << 8 | b[3]);
    if (available < total)
      break;
    if (!synced_) {
      // A lone 0x7F inside a payload is not a boundary; confirm the chain.
      if (available < total + 2)
        break;
      if (!header({b + total, 2})) {
        ++at;
        continue;
      }
      synced_ = true;
    }
    sink.tlv_packet({b, total}, buffer_offset_ + at);
    at += total;
  }
  buffer_.erase(buffer_.begin(), buffer_.begin() + ptrdiff_t(at));
  buffer_offset_ += at;
}

TLVIndex::TLVIndex(KirinoSourceIdentity *identity, uint64_t id, const KirinoDVRLimits &limits,
                   std::shared_ptr<Budget> budget)
    : limits_(resolve_limits(limits)), dvr_id_(id), identity_(identity),
      source_(kirino_source_identity_id(identity)), parent_(std::move(budget)),
      metadata_(
          std::make_shared<Budget>(size_t(limits.max_index_bytes), KIRINO_DVR_RESOURCE_INDEX)),
      parse_budget_(parse_limits()) {
  if (!limits.max_index_bytes || !limits_.max_index_entries || !limits.max_snapshot_bytes)
    throw api::Error{KIRINO_INVALID_DATA};
  allocation_ = parent_->reserve(size_t(limits.max_index_bytes), LeaseKind::reservation,
                                 AllocationDomain::history);
  KirinoObservationID observation{};
  auto status = next_acquisition(*identity_, observation);
  if (status != KIRINO_OK)
    throw api::Error{status};
  receipts_lease_ = metadata_->reserve(max_receipts * sizeof(Receipt) + 64);
  parser_ = std::make_unique<mmt::Parser>(
      observation, identity_->catalog, observation.acquisition_epoch, parse_budget_,
      mmt::Collection::playback, selection::Intent{selection::Automatic{}});
}

TLVIndex::~TLVIndex() = default;

KirinoDVRPosition TLVIndex::position(const Point &point) const {
  KirinoDVRPosition result{};
  result.dvr_id = dvr_id_;
  result.source = source_;
  result.service = {source_, point.service};
  result.timeline_epoch = point.epoch;
  result.index_revision = point.revision;
  result.transport = KIRINO_DVR_TRANSPORT_TLV;
  result.timescale = point.timescale;
  result.tlv = {point.pts, point.begin};
  return result;
}

size_t TLVIndex::resident_bytes() const {
  return metadata_->storage() + parse_budget_.usage().bytes;
}

void TLVIndex::push(Point point) {
  if (protected_window_ && points_.size() >= limits_.max_index_entries)
    throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, points_.size(),
                        limits_.max_index_entries);
  while (points_.size() >= limits_.max_index_entries)
    points_.pop_front();
  point.lease = metadata_->reserve(sizeof(Point) + index_point_overhead);
  points_.push_back(std::move(point));
}

void TLVIndex::restart(uint64_t offset) {
  for (auto &[track, tail] : tails_) {
    (void)track;
    if (points_.empty() || points_.back().begin != tail.begin)
      push(tail);
  }
  tails_.clear();
  kept_.clear();
  receipts_.clear();
  for (auto service : epoch_services_) {
    if (boundaries_.size() >= limits_.max_index_entries)
      throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, boundaries_.size(),
                          limits_.max_index_entries);
    boundaries_.push_back(
        {{source_, service}, epoch_, offset, metadata_->reserve(sizeof(Boundary) + 64)});
  }
  epoch_services_.clear();
  if (epoch_ == UINT64_MAX)
    throw api::Error{KIRINO_LIMIT};
  ++epoch_;
  epoch_start_ = offset;
  ++revision_;
  KirinoObservationID observation{};
  auto status = next_acquisition(*identity_, observation);
  if (status == KIRINO_OK)
    status = parser_->reset(observation);
  if (status != KIRINO_OK)
    throw api::Error{status};
}

void TLVIndex::gap(uint64_t offset) { restart(offset); }

void TLVIndex::note_receipt() {
  const auto service = parser_->selection_info().selected_service;
  if (!service.value)
    return;
  const auto receipt = parser_->restart_receipt(service);
  if (!receipt || receipt->header_begin < epoch_start_)
    return;
  if (!receipts_.empty() && receipts_.back().service == service.value &&
      receipts_.back().header_begin == receipt->header_begin &&
      receipts_.back().mpt == receipt->mpt_range)
    return;
  while (receipts_.size() >= max_receipts)
    receipts_.pop_front();
  receipts_.push_back({service.value, receipt->header_begin, receipt->mpt_range});
}

void TLVIndex::trim(uint64_t begin) noexcept {
  retained_begin_ = begin;
  while (!boundaries_.empty() && boundaries_.front().offset < begin)
    boundaries_.pop_front();
  std::erase_if(points_, [&](const Point &p) { return p.begin < begin; });
  for (auto &p : points_)
    if (p.bootstrap && *p.bootstrap < begin)
      p.bootstrap.reset();
  std::erase_if(tails_, [&](const auto &entry) { return entry.second.begin < begin; });
  while (!receipts_.empty() && receipts_.front().header_begin < begin)
    receipts_.pop_front();
  while (!spans_.empty() && spans_.front().begin + spans_.front().count <= begin)
    spans_.pop_front();
}

void TLVIndex::observe(std::span<const uint8_t> packet, uint64_t offset, uint64_t raw,
                       uint64_t retained_begin) {
  trim(retained_begin);
  if (!spans_.empty() && spans_.back().raw_begin + spans_.back().count == raw &&
      spans_.back().begin + spans_.back().count == offset)
    spans_.back().count += packet.size();
  else {
    if (spans_.size() >= limits_.max_index_entries)
      throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, spans_.size(),
                          limits_.max_index_entries);
    spans_.push_back({raw, offset, packet.size(), metadata_->reserve(sizeof(Span) + 64)});
  }
  auto status = parser_->feed(packet, offset);
  if (status == KIRINO_OK)
    note_receipt();
  while (status == KIRINO_OK) {
    std::shared_ptr<const mmt::Sample> sample;
    status = parser_->next(sample);
    if (status == KIRINO_OK)
      record(*sample);
  }
  if (status == KIRINO_AGAIN || status == KIRINO_END)
    return;
  if (status == KIRINO_NO_MEMORY || status == KIRINO_CANCELLED)
    throw api::Error{status};
  // Malformed or oversized input ends this acquisition; a new parser state
  // reacquires from the next complete bootstrap.
  restart(offset + packet.size());
}

void TLVIndex::record(const mmt::Sample &s) {
  const auto &d = s.configuration->data.description;
  if (d.kind != KIRINO_MEDIA_VIDEO && d.kind != KIRINO_MEDIA_AUDIO)
    return;
  const auto &h = s.header;
  if (!h.input_range || !h.pts.valid || h.pts.timescale <= 0 || h.input_range->begin < epoch_start_)
    return;
  if (h.input_range->begin < retained_begin_)
    return;
  auto pts = h.pts;
  if (auto tail = tails_.find(d.track.value);
      tail != tails_.end() && at_least_apart(tail->second.time(), pts, regression_us)) {
    restart(h.input_range->begin);
    return;
  }
  pts.epoch = epoch_;
  uint64_t dependencies = h.input_range->begin;
  if (h.source_timing)
    for (const auto &receipt :
         {h.source_timing->timestamp_receipt, h.source_timing->extended_timestamp_receipt})
      if (receipt.range.end > receipt.range.begin)
        dependencies = std::min(dependencies, receipt.range.begin);
  // The latest observed restart receipt (full IP header context, then the
  // MPT) that precedes every byte this access unit's timing depends on.
  std::optional<uint64_t> bootstrap;
  for (auto r = receipts_.rbegin(); r != receipts_.rend(); ++r)
    if (r->service == d.service.value && r->header_begin <= dependencies &&
        r->mpt.begin <= dependencies && r->mpt.end <= h.input_range->begin &&
        r->header_begin >= epoch_start_) {
      bootstrap = r->header_begin;
      break;
    }
  bool requires_video = d.kind == KIRINO_MEDIA_VIDEO;
  if (const auto root = parser_->information(); root && root->inventory)
    for (const auto &track : root->inventory->tracks)
      requires_video |= track->data.description.service.value == d.service.value &&
                        track->data.description.kind == KIRINO_MEDIA_VIDEO;
  if (revision_ == UINT64_MAX)
    throw api::Error{KIRINO_LIMIT};
  Point point{d.service.value,
              epoch_,
              ++revision_,
              pts.value,
              h.input_range->begin,
              std::max(h.input_range->end, h.parse_dependency_end.value_or(0)),
              bootstrap,
              d.track,
              {},
              pts.timescale,
              d.kind,
              h.random_access || d.kind == KIRINO_MEDIA_AUDIO,
              requires_video};
  epoch_services_.insert(d.service.value);
  auto kept = kept_.find(d.track.value);
  bool keep = (d.kind == KIRINO_MEDIA_VIDEO && h.random_access && bootstrap) ||
              kept == kept_.end() || at_least_apart(pts, kept->second, checkpoint_us);
  if (keep) {
    if (kept_.size() >= limits_.max_index_entries && kept == kept_.end())
      throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, kept_.size(),
                          limits_.max_index_entries);
    kept_[d.track.value] = pts;
    push(point);
  }
  tails_.insert_or_assign(d.track.value, std::move(point));
}

size_t TLVIndex::visit_ranges(uint64_t begin, uint64_t end, void *context,
                              void (*emit)(void *, const KirinoDVRRange &)) const {
  std::vector<std::pair<uint64_t, uint64_t>> seen;
  size_t count = 0;
  for (const auto &first : points_) {
    if (!first.has_bootstrap(begin, end) || !first.playback_accessible())
      continue;
    const std::pair key{first.service, first.epoch};
    if (std::find(seen.begin(), seen.end(), key) != seen.end())
      continue;
    seen.push_back(key);
    KirinoDVRRange range{position(first), position(first)};
    each([&](const Point &p) {
      if (p.service != key.first || p.epoch != key.second)
        return;
      if (p.playback_accessible() && p.has_bootstrap(begin, end) &&
          compare_time(p.time(), position_time(range.begin)) < 0)
        range.begin = position(p);
      if (p.retained(begin, end) && compare_time(p.time(), position_time(range.end)) >= 0)
        range.end = position(p);
    });
    ++range.end.tlv.pts;
    if (emit)
      emit(context, range);
    ++count;
  }
  return count;
}

std::optional<uint64_t> TLVIndex::position_end(const KirinoDVRPosition &pos, uint64_t begin,
                                               uint64_t end) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TLV || pos.dvr_id != dvr_id_ ||
      pos.tlv.tlv_offset == UINT64_MAX || pos.tlv.tlv_offset < begin || pos.tlv.tlv_offset >= end)
    return {};
  std::optional<uint64_t> result;
  each([&](const Point &p) {
    if (p.begin == pos.tlv.tlv_offset && p.service == pos.service.value &&
        p.epoch == pos.timeline_epoch && p.retained(begin, end))
      result = p.end;
  });
  if (result)
    return result;
  if (epoch_at(pos.tlv.tlv_offset) != pos.timeline_epoch)
    return {};
  return pos.tlv.tlv_offset + 1;
}

const TLVIndex::Point *TLVIndex::access_point(const KirinoDVRPosition &pos, uint64_t begin,
                                              uint64_t end) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TLV || pos.timescale <= 0)
    return nullptr;
  const Point *best = nullptr;
  for (const auto &p : points_)
    if (p.service == pos.service.value && p.epoch == pos.timeline_epoch &&
        p.playback_accessible() && p.has_bootstrap(begin, end) &&
        compare_time(p.time(), position_time(pos)) <= 0 &&
        (pos.tlv.tlv_offset == UINT64_MAX || p.begin <= pos.tlv.tlv_offset) &&
        (!best || compare_time(p.time(), best->time()) > 0))
      best = &p;
  return best;
}

const TLVIndex::Point *TLVIndex::latest_access_point(uint64_t begin, uint64_t end) const {
  const Point *best = nullptr;
  for (const auto &p : points_)
    if (p.playback_accessible() && p.has_bootstrap(begin, end) && (!best || p.begin > best->begin))
      best = &p;
  return best;
}

std::optional<EntryPoint> TLVIndex::entry(const KirinoDVRPosition &pos, uint64_t begin,
                                          uint64_t end) const {
  const auto *best = access_point(pos, begin, end);
  if (!best)
    return {};
  const auto origin = parser_->timeline_origin();
  KirinoDVRClockBinding clock{};
  clock.coordinate_kind = KIRINO_DVR_NORMALIZED_TLV;
  clock.dvr_id = dvr_id_;
  clock.source = pos.source;
  clock.service = pos.service;
  clock.timeline_epoch = pos.timeline_epoch;
  clock.bootstrap_begin = *best->bootstrap;
  clock.bootstrap_end = best->end;
  clock.transport = KIRINO_DVR_TRANSPORT_TLV;
  clock.tlv = {position_time(pos), origin.has_value(), origin.value_or(0)};
  return EntryPoint{position(*best), *best->bootstrap, best->end, clock};
}

bool TLVIndex::observed_from(const KirinoDVRPosition &pos, uint64_t end) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TLV || pos.timescale <= 0)
    return false;
  bool observed = false;
  each([&](const Point &p) {
    observed |= p.service == pos.service.value && p.epoch == pos.timeline_epoch &&
                compare_time(p.time(), position_time(pos)) >= 0 && p.end <= end;
  });
  return observed;
}

uint64_t TLVIndex::boundary_end(KirinoServiceID service, uint64_t epoch, uint64_t end) const {
  for (const auto &b : boundaries_)
    if (b.service.value == service.value && b.epoch == epoch)
      end = std::min(end, b.offset);
  return end;
}

std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>>
TLVIndex::selected_edge(const KirinoDVRPlaybackSelection &selection, uint64_t begin,
                        uint64_t end) const {
  const auto &scope = selection.scope;
  if (scope.transport != KIRINO_DVR_TRANSPORT_TLV)
    return {};
  std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>> result;
  // A zero track selects every indexed track of that kind in the service.
  auto include = [&](KirinoMediaKind kind, KirinoTrackID track) {
    const Point *first = nullptr, *last = nullptr;
    each([&](const Point &p) {
      if (p.service != scope.service.value || p.epoch != scope.timeline_epoch || p.kind != kind ||
          (track.value && p.track.value != track.value) || !p.retained(begin, end))
        return;
      if (p.random_access && p.has_bootstrap(begin, end) &&
          (!first || compare_time(p.time(), first->time()) < 0))
        first = &p;
      if (!last || compare_time(p.time(), last->time()) > 0)
        last = &p;
    });
    if (!first || !last)
      return false;
    if (!result)
      result = std::pair{position(*first), position(*last)};
    else {
      if (compare_time(first->time(), position_time(result->first)) > 0)
        result->first = position(*first);
      if (compare_time(last->time(), position_time(result->second)) < 0)
        result->second = position(*last);
    }
    return true;
  };
  if ((selection.has_video && !include(KIRINO_MEDIA_VIDEO, selection.video_track)) ||
      (selection.has_audio && !include(KIRINO_MEDIA_AUDIO, selection.audio_track)))
    return {};
  if (result && compare_time(position_time(result->first), position_time(result->second)) > 0)
    return {};
  return result;
}

uint64_t TLVIndex::playable_end(uint64_t begin, uint64_t end) const {
  uint64_t result = begin;
  bool accessible = false;
  for (const auto &p : points_)
    accessible |= p.playback_accessible() && p.has_bootstrap(begin, end);
  if (!accessible)
    return result;
  each([&](const Point &p) {
    if (p.retained(begin, end))
      result = std::max(result, p.end);
  });
  return result;
}

KirinoStatus TLVIndex::admit_live_origin(const timing::MMTOriginHeadCertificate &proof,
                                         const KirinoDVRClockBinding &clock, uint64_t raw_anchor,
                                         uint64_t &anchor) const {
  if (epoch_ != 1 || clock.timeline_epoch != 1 || !clock.tlv.has_timeline_origin ||
      !parser_->timeline_origin() || *parser_->timeline_origin() != clock.tlv.timeline_origin_us)
    return KIRINO_SOURCE_CHANGED;
  if (proof.coverage_begin >= proof.coverage_end || raw_anchor < proof.coverage_begin ||
      raw_anchor >= proof.coverage_end)
    return KIRINO_AGAIN;
  uint64_t covered = proof.coverage_begin, expected = 0;
  bool first = true;
  for (const auto &span : spans_) {
    if (span.raw_begin != covered || (!first && span.begin != expected))
      return KIRINO_AGAIN;
    first = false;
    covered += span.count;
    expected = span.begin + span.count;
    if (covered >= proof.coverage_end)
      break;
  }
  if (covered < proof.coverage_end)
    return KIRINO_AGAIN;
  auto mapped = normalized(raw_anchor);
  if (!mapped)
    return KIRINO_AGAIN;
  anchor = *mapped;
  auto root = parser_->information();
  if (!root || !root->inventory)
    return KIRINO_AGAIN;
  auto selected = std::find_if(
      root->inventory->services.begin(), root->inventory->services.end(), [&](const auto &s) {
        return s.id.value == clock.service.value && s.mpt_acquired &&
               s.transport.context == proof.context && s.transport.package == proof.package;
      });
  if (selected == root->inventory->services.end())
    return KIRINO_SOURCE_CHANGED;
  auto flow = std::find_if(root->flows.begin(), root->flows.end(),
                           [&](const auto &f) { return f->context == proof.context; });
  if (flow == root->flows.end() || (*flow)->flow != proof.flow ||
      mmt::route_generation(root.get(), proof.context) != 1)
    return KIRINO_SOURCE_CHANGED;
  return KIRINO_OK;
}

std::optional<uint64_t> TLVIndex::normalized(uint64_t raw) const {
  for (const auto &s : spans_)
    if (raw >= s.raw_begin && raw - s.raw_begin < s.count)
      return s.begin + (raw - s.raw_begin);
  return {};
}

uint64_t TLVIndex::epoch_at(uint64_t offset) const {
  auto epoch = epoch_;
  for (auto b = boundaries_.rbegin(); b != boundaries_.rend(); ++b)
    if (offset < b->offset)
      epoch = b->epoch;
  return epoch;
}

std::optional<KirinoDVRPosition> TLVIndex::resolve(const KirinoDVRSourcePosition &proof,
                                                   bool is_normalized, uint64_t begin,
                                                   uint64_t end) const {
  const auto &time = proof.tlv_time;
  if (proof.transport != KIRINO_DVR_TRANSPORT_TLV || !time.valid || time.timescale <= 0 ||
      !proof.has_timeline_origin)
    return {};
  const auto offset =
      is_normalized ? std::optional(proof.tlv_raw_offset) : normalized(proof.tlv_raw_offset);
  const auto origin = parser_->timeline_origin();
  if (!offset || *offset < begin || *offset >= end || !origin)
    return {};
  const auto epoch = epoch_at(*offset);
  // Independent NTP origins can differ by a fraction of a media tick.
  constexpr int64_t microseconds_per_second = 1000000;
  const auto shift_us = __int128(proof.timeline_origin_us) - *origin;
  const auto scaled_shift = shift_us * time.timescale;
  const auto half_tick = microseconds_per_second / 2;
  const auto tick_shift = (scaled_shift < 0 ? scaled_shift - half_tick : scaled_shift + half_tick) /
                          microseconds_per_second;
  const auto value = __int128(time.value) + tick_shift;
  if (value < INT64_MIN || value > INT64_MAX)
    return {};
  KirinoTime pts{int64_t(value), time.timescale, epoch, true};
  const Point *access = nullptr;
  for (const auto &p : points_)
    if (p.epoch == epoch && p.begin <= *offset && p.playback_accessible() &&
        p.has_bootstrap(begin, end) && compare_time(p.time(), pts) <= 0 &&
        (!access || p.begin > access->begin))
      access = &p;
  if (!access && is_normalized && proof.timeline_origin_us == *origin) {
    for (const auto &p : points_) {
      if (p.epoch != epoch || p.begin != *offset || !p.playback_accessible() ||
          !p.has_bootstrap(begin, end))
        continue;
      const auto difference = __int128(p.pts) * pts.timescale - __int128(pts.value) * p.timescale;
      const auto origin_rounding_bound = __int128(std::max(p.timescale, pts.timescale)) * 1000000 +
                                         __int128(p.timescale) * pts.timescale;
      if (difference > 0 && difference * 1000000 <= origin_rounding_bound) {
        access = &p;
        pts = p.time();
        break;
      }
    }
  }
  if (!access)
    return {};
  auto resolved = position(*access);
  resolved.index_revision = revision_;
  resolved.timescale = pts.timescale;
  resolved.tlv = {pts.value, *offset};
  return resolved;
}
} // namespace kirino::dvr
