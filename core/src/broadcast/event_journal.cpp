// SPDX-License-Identifier: MPL-2.0
#include "event_journal.hpp"
#include <algorithm>

namespace kirino::broadcast {
namespace {
size_t record_bytes(const EventRecord &record) {
  size_t bytes =
      sizeof(EventRecord) + 128 + record.observations.capacity() * sizeof(EventObservation);
  for (const auto &value : record.observations)
    if (const auto *event = std::get_if<SemanticEvent>(&value))
      bytes += event->private_data.capacity() + event->raw_time_descriptor.capacity();
  return bytes;
}

KirinoBroadcastEventTimeKind time_kind(EventTimeKind kind) {
  switch (kind) {
  case EventTimeKind::immediate:
    return KIRINO_BROADCAST_TIME_IMMEDIATE;
  case EventTimeKind::utc_jst_mjd:
    return KIRINO_BROADCAST_TIME_UTC_JST_MJD;
  case EventTimeKind::npt:
    return KIRINO_BROADCAST_TIME_NPT;
  case EventTimeKind::relative:
    return KIRINO_BROADCAST_TIME_RELATIVE;
  case EventTimeKind::unknown:
    return KIRINO_BROADCAST_TIME_UNKNOWN;
  }
}
} // namespace

KirinoBroadcastEventView event_view(const EventRecord &record, size_t index) {
  KirinoBroadcastEventView out{};
  out.stamp = record.stamp;
  out.service = record.context.service;
  out.pid = record.context.pid;
  out.component_tag = record.context.component_id.value_or(0);
  out.group_id = record.group;
  out.version = record.version;
  out.sequence = record.first_sequence + index;
  out.section_first_sequence = record.first_sequence;
  out.section_last_sequence = record.last_sequence;
  out.has_source_offset = record.context.source_offset.has_value();
  out.source_offset = record.context.source_offset.value_or(0);
  out.has_completion_source_offset = record.context.completion_source_offset.has_value();
  out.completion_source_offset = record.context.completion_source_offset.value_or(0);
  const auto &value = record.observations[index];
  if (const auto *event = std::get_if<SemanticEvent>(&value)) {
    out.kind = KIRINO_BROADCAST_EVENT_SEMANTIC;
    out.data_event_id = event->data_event_id;
    out.descriptor_ordinal = event->descriptor_ordinal.value_or(0);
    out.time = {time_kind(event->time_kind), event->raw_time_mode, event->raw_time_value,
                reinterpret_cast<const uint8_t *>(event->raw_time_descriptor.data()),
                event->raw_time_descriptor.size()};
    out.message_type = event->message_type;
    out.message_id = event->message_id;
    out.private_bytes = reinterpret_cast<const uint8_t *>(event->private_data.data());
    out.private_size = event->private_data.size();
  } else {
    const auto &ref = std::get<NPTReferenceObservation>(value);
    out.kind = KIRINO_BROADCAST_EVENT_NPT_REFERENCE;
    out.data_event_id = ref.data_event_id;
    out.descriptor_ordinal = ref.descriptor_ordinal.value_or(0);
    out.npt = {ref.content_id,    ref.post_discontinuity, ref.stc_reference_90khz,
               ref.npt_reference, ref.scale_numerator,    ref.scale_denominator};
  }
  return out;
}

EventJournal::EventJournal(std::shared_ptr<BroadcastBudget> budget, KirinoBroadcastLimits limits,
                           KirinoObservationID observation, uint64_t request)
    : budget_(std::move(budget)), limits_(limits), observation_(observation), request_(request) {}

CarouselStatus EventJournal::accept(std::span<const std::byte> wire,
                                    const ComponentContext &context,
                                    const KirinoBroadcastStamp &stamp) {
  if (context.observation.source.value != observation_.source.value ||
      context.observation.acquisition_epoch != observation_.acquisition_epoch ||
      context.request_revision != request_ ||
      context.service.source.value != observation_.source.value)
    return CarouselStatus::stale;
  if (!context.component_id)
    return CarouselStatus::unsupported;
  const Scope key{context.service.value, *context.component_id, context.pid};
  auto found = streams_.find(key);
  if (found == streams_.end() && streams_.size() >= limits_.max_components) {
    ++loss_revision_;
    loss_reasons_ |= KIRINO_BROADCAST_GAP_OVERFLOW;
    return CarouselStatus::capacity_exceeded;
  }
  const auto old_bytes = found == streams_.end() ? 0 : found->second.bytes;
  const auto required = sizeof(ParseResult) + 16384 + wire.size() * 128 + old_bytes * 4;
  if (required > limits_.max_metadata_bytes) {
    ++loss_revision_;
    loss_reasons_ |= KIRINO_BROADCAST_GAP_OVERFLOW;
    return CarouselStatus::capacity_exceeded;
  }
  auto work = budget_->reserve(required, nullptr, false, LeaseKind::storage, LeaseCategory::event);
  work->commit_metadata(required);
  auto parsed = parse_dsmcc(wire, context);
  if (parsed.status != CarouselStatus::accepted || parsed.message.kind != CarouselMessageKind::es) {
    ++loss_revision_;
    loss_reasons_ |= KIRINO_BROADCAST_GAP_INVALID;
    if (found != streams_.end())
      found->second.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_INVALID};
    return parsed.message.kind != CarouselMessageKind::es &&
                   parsed.status == CarouselStatus::accepted
               ? CarouselStatus::unsupported
               : parsed.status;
  }
  if (found == streams_.end())
    found = streams_.try_emplace(key).first;
  auto &stream = found->second;
  try {
    auto limits = CarouselLimits{};
    const auto remaining_records =
        limits_.max_dedupe_records -
        std::min(limits_.max_dedupe_records, dedupe_records_ - stream.authority_records);
    const auto remaining_storage =
        limits_.max_dedupe_bytes -
        std::min(limits_.max_dedupe_bytes, dedupe_bytes_ - stream.authority_storage);
    limits.max_event_history = limits_.max_events;
    stream.authority.set_authority_limit(remaining_records / 3);
    limits.max_event_history_bytes = limits_.max_event_bytes;
    limits.max_event_registry_bytes = remaining_storage / 4;
    limits.max_event_group_registry_bytes = remaining_storage / 4;
    limits.max_working_bytes = required;
    stream.authority.set_limits(limits);
    const auto old_loss = stream.authority.loss_revision(),
               old_scope = stream.authority.scope_revision();
    auto status = stream.authority.accept(wire, context, parsed.message);
    if (status == CarouselStatus::duplicate || status == CarouselStatus::stale)
      return status;
    auto payload = stream.authority.take_payload();
    auto record = std::make_shared<EventRecord>();
    record->stamp = stamp;
    record->context = context;
    record->group = parsed.message.table_id_extension;
    record->version = parsed.message.section_version;
    record->observations.reserve(payload.events.size() + payload.references.size());
    for (auto &event : payload.events)
      record->observations.emplace_back(std::move(event));
    for (auto &reference : payload.references)
      record->observations.emplace_back(reference);
    std::sort(
        record->observations.begin(), record->observations.end(), [](const auto &a, const auto &b) {
          return std::visit([](const auto &x) { return x.descriptor_ordinal.value_or(0); }, a) <
                 std::visit([](const auto &x) { return x.descriptor_ordinal.value_or(0); }, b);
        });
    const auto count = record->observations.size();
    if (count > UINT64_MAX - next_)
      throw api::Error{KIRINO_LIMIT};
    record->first_sequence = next_;
    record->last_sequence = count ? next_ + count - 1 : next_;
    if (old_scope && old_scope != stream.authority.scope_revision()) {
      stream.baseline.clear();
      ++loss_revision_;
      loss_reasons_ |= KIRINO_BROADCAST_GAP_TRANSPORT;
    }
    if (stream.authority.loss_revision() != old_loss) {
      ++loss_revision_;
      loss_reasons_ |= status == CarouselStatus::conflict ? KIRINO_BROADCAST_GAP_INVALID
                       : status == CarouselStatus::capacity_exceeded
                           ? KIRINO_BROADCAST_GAP_OVERFLOW
                           : KIRINO_BROADCAST_GAP_DEDUPLICATION_LOST;
    }
    for (size_t i = 0; i < count; ++i)
      if (auto *reference = std::get_if<NPTReferenceObservation>(&record->observations[i])) {
        reference->sequence = next_ + i;
        stream.baseline.insert_or_assign(reference->content_id,
                                         BaselineNPT{stamp, context, *reference});
      }
    stream.context = context;
    stream.data_event = parsed.message.data_event_id;
    stream.complete = stream.authority.complete();
    stream.quality = {stream.authority.conflicted() ? KIRINO_ACQUISITION_STALE
                      : stream.complete             ? KIRINO_ACQUISITION_AVAILABLE
                                                    : KIRINO_ACQUISITION_PARTIAL,
                      stream.authority.conflicted() ? KIRINO_ACQUISITION_REASON_CONFLICT
                      : !stream.complete            ? KIRINO_ACQUISITION_REASON_INCOMPLETE
                                                    : 0u};
    if (status == CarouselStatus::capacity_exceeded) {
      stream.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
      loss_reasons_ |= KIRINO_BROADCAST_GAP_OVERFLOW;
    } else if (status == CarouselStatus::gap)
      stream.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_INCOMPLETE};
    const auto actual_records = stream.authority.authority_count(),
               actual_storage = stream.authority.authority_bytes();
    if (actual_records > remaining_records || actual_storage > remaining_storage) {
      stream.authority.discard_exact_copies();
      ++loss_revision_;
      loss_reasons_ |= KIRINO_BROADCAST_GAP_DEDUPLICATION_LOST;
      stream.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
      status = CarouselStatus::capacity_exceeded;
    }
    next_ += count;
    try {
      if (count && status == CarouselStatus::accepted) {
        auto cost = record_bytes(*record);
        if (count > limits_.max_events || cost > limits_.max_event_bytes)
          throw api::Error{KIRINO_LIMIT};
        record->lease =
            budget_->reserve(cost, nullptr, false, LeaseKind::storage, LeaseCategory::event);
        record->lease->commit_metadata(cost);
        history_.push_back(record);
        event_count_ += count;
        payload_bytes_ += cost;
        while (event_count_ > limits_.max_events || payload_bytes_ > limits_.max_event_bytes) {
          const auto &old = history_.front();
          event_count_ -= old->observations.size();
          payload_bytes_ -= record_bytes(*old);
          evicted_through_ = old->last_sequence;
          history_.pop_front();
        }
      }
    } catch (const api::Error &e) {
      if (e.status != KIRINO_LIMIT)
        throw;
      status = CarouselStatus::capacity_exceeded;
    }
    if (count && status != CarouselStatus::accepted) {
      if (!first_lost_)
        first_lost_ = record->first_sequence;
      last_lost_ = record->last_sequence;
      ++loss_revision_;
      loss_reasons_ |= KIRINO_BROADCAST_GAP_OVERFLOW;
      stream.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
    }
    record.reset();
    parsed = {};
    payload = {};
    retain_stream(stream, work);
    return status;
  } catch (...) {
    parsed = {};
    retain_stream(stream, work);
    ++loss_revision_;
    loss_reasons_ |= KIRINO_BROADCAST_GAP_OVERFLOW;
    stream.quality = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
    throw;
  }
}

void EventJournal::retain_stream(Stream &stream, std::unique_ptr<BroadcastLease> &work) {
  auto bytes = sizeof(Stream) + 128 + stream.authority.retained_bytes() +
               stream.baseline.size() * (sizeof(std::pair<const uint8_t, BaselineNPT>) + 64);
  work->resize(bytes);
  auto records = stream.authority.authority_count(),
       authority_bytes = stream.authority.authority_bytes();
  dedupe_records_ = dedupe_records_ - stream.authority_records + records;
  dedupe_bytes_ = dedupe_bytes_ - stream.authority_storage + authority_bytes;
  stream.authority_records = records;
  stream.authority_storage = authority_bytes;
  stream.bytes = bytes;
  stream.lease = std::move(work);
}

KirinoAcquisitionItem EventJournal::coverage(size_t expected) const {
  size_t complete = 0;
  bool stale = false;
  uint32_t reasons = 0;
  for (const auto &[key, stream] : streams_) {
    (void)key;
    complete += stream.quality.state == KIRINO_ACQUISITION_AVAILABLE;
    stale |= stream.quality.state == KIRINO_ACQUISITION_STALE;
    reasons |= stream.quality.reasons;
  }
  if (stale)
    return {KIRINO_ACQUISITION_STALE, reasons};
  if (streams_.empty()) {
    if (loss_reasons_)
      return {KIRINO_ACQUISITION_STALE, loss_reasons_ & KIRINO_BROADCAST_GAP_OVERFLOW
                                            ? KIRINO_ACQUISITION_REASON_LIMIT
                                        : loss_reasons_ & KIRINO_BROADCAST_GAP_INVALID
                                            ? KIRINO_ACQUISITION_REASON_INVALID
                                            : KIRINO_ACQUISITION_REASON_INCOMPLETE};
    return {};
  }
  if (complete >= std::max(expected, streams_.size()))
    return {KIRINO_ACQUISITION_AVAILABLE, 0};
  return {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE};
}

KirinoBroadcastCursor EventJournal::cursor() const {
  return {observation_, request_, KIRINO_BROADCAST_EVENT_JOURNAL, next_, 0, loss_revision_, false};
}

std::unique_ptr<KirinoBroadcastEventPage> EventJournal::page(const KirinoBroadcastCursor *input,
                                                             size_t maximum) {
  auto lease = budget_->reserve(sizeof(KirinoBroadcastEventPage) + 128, nullptr, true);
  auto page = std::make_unique<KirinoBroadcastEventPage>();
  page->lease = std::move(lease);
  auto cursor_value = input ? *input : cursor();
  if (!input) {
    cursor_value.next_sequence = history_.empty() ? next_ : history_.front()->first_sequence;
    cursor_value.loss_revision = 0;
  }
  page->view.next_cursor = cursor_value;
  page->view.coverage = coverage();
  if (cursor_value.observation.source.value != observation_.source.value ||
      cursor_value.observation.acquisition_epoch != observation_.acquisition_epoch ||
      cursor_value.request_revision != request_ ||
      cursor_value.journal != KIRINO_BROADCAST_EVENT_JOURNAL || !cursor_value.next_sequence ||
      cursor_value.next_sequence > next_ || cursor_value.loss_revision > loss_revision_ ||
      cursor_value.filter_identity != 0) {
    page->view.end = KIRINO_BROADCAST_EVENT_STALE;
    page->view.gap.reasons = cursor_value.request_revision != request_
                                 ? KIRINO_BROADCAST_GAP_REQUEST_CHANGED
                                 : KIRINO_BROADCAST_GAP_SOURCE_CHANGED;
    return page;
  }
  auto &gap = page->view.gap;
  gap.first_available_sequence = history_.empty() ? next_ : history_.front()->first_sequence;
  gap.last_available_sequence = history_.empty() ? next_ - 1 : history_.back()->last_sequence;
  if (cursor_value.next_sequence <= evicted_through_) {
    gap.reasons |= KIRINO_BROADCAST_GAP_EVICTED;
    gap.has_lost_range = true;
    gap.first_lost_sequence = cursor_value.next_sequence;
    gap.last_lost_sequence = evicted_through_;
  }
  if (cursor_value.loss_revision != loss_revision_) {
    gap.reasons |= loss_reasons_;
    if (last_lost_ >= cursor_value.next_sequence) {
      auto first = std::max(first_lost_, cursor_value.next_sequence);
      gap.first_lost_sequence =
          gap.has_lost_range ? std::min(gap.first_lost_sequence, first) : first;
      gap.last_lost_sequence = std::max(gap.last_lost_sequence, last_lost_);
      gap.has_lost_range = true;
    }
  }
  maximum = cursor_value.next_sequence >= next_
                ? 0
                : std::min({maximum, limits_.max_events, event_count_});
  page->lease->resize(
      sizeof(KirinoBroadcastEventPage) + 128 +
      maximum * (sizeof(KirinoBroadcastEventView) + sizeof(std::shared_ptr<const EventRecord>)));
  page->events.reserve(maximum);
  page->owners.reserve(maximum);
  for (const auto &record : history_) {
    if (record->last_sequence < cursor_value.next_sequence)
      continue;
    bool retained = false;
    for (size_t i = 0; i < record->observations.size(); ++i) {
      const auto sequence = record->first_sequence + i;
      if (sequence < cursor_value.next_sequence)
        continue;
      if (page->events.size() == maximum) {
        page->view.has_more = true;
        break;
      }
      if (!retained) {
        page->owners.push_back(record);
        retained = true;
      }
      page->events.push_back(event_view(*record, i));
      page->view.next_cursor.next_sequence = sequence + 1;
    }
    if (page->view.has_more)
      break;
  }
  if (!page->view.has_more)
    page->view.next_cursor.next_sequence = next_;
  page->view.end =
      page->view.has_more ? KIRINO_BROADCAST_EVENT_COUNT_LIMIT : KIRINO_BROADCAST_EVENT_PAGE_END;
  page->view.events = page->events.data();
  page->view.event_count = page->events.size();
  return page;
}

void EventJournal::note_loss(uint32_t reasons) {
  ++loss_revision_;
  loss_reasons_ |= reasons;
  auto acquisition = reasons & KIRINO_BROADCAST_GAP_OVERFLOW ? KIRINO_ACQUISITION_REASON_LIMIT
                     : reasons & KIRINO_BROADCAST_GAP_INVALID
                         ? KIRINO_ACQUISITION_REASON_INVALID
                         : KIRINO_ACQUISITION_REASON_INCOMPLETE;
  for (auto &[key, stream] : streams_) {
    (void)key;
    stream.quality = {KIRINO_ACQUISITION_STALE, uint32_t(acquisition)};
  }
}

void EventJournal::gap(uint32_t reasons) {
  note_loss(reasons);
  if (!history_.empty())
    evicted_through_ = history_.back()->last_sequence;
  history_.clear();
  event_count_ = payload_bytes_ = 0;
  for (auto &[key, stream] : streams_) {
    (void)key;
    stream.authority.note_gap();
  }
}

void EventJournal::retain_components(std::span<const ComponentContext> components) {
  bool removed = false;
  for (auto it = streams_.begin(); it != streams_.end();) {
    const auto &current = it->second.context;
    auto found = std::find_if(components.begin(), components.end(), [&](const auto &c) {
      return c.service.value == current.service.value && c.pid == current.pid &&
             c.component_id == current.component_id && c.carousel_id == current.carousel_id &&
             (!c.data_event_id || *c.data_event_id == 0xf ||
              *c.data_event_id == it->second.data_event);
    });
    if (found == components.end()) {
      dedupe_records_ -= it->second.authority_records;
      dedupe_bytes_ -= it->second.authority_storage;
      it = streams_.erase(it);
      removed = true;
    } else
      ++it;
  }
  if (removed) {
    ++loss_revision_;
    loss_reasons_ |= KIRINO_BROADCAST_GAP_REQUEST_CHANGED;
  }
}

std::vector<BaselineNPT> EventJournal::baseline() const {
  std::vector<BaselineNPT> out;
  for (const auto &[key, stream] : streams_) {
    (void)key;
    for (const auto &[id, ref] : stream.baseline) {
      (void)id;
      out.push_back(ref);
    }
  }
  return out;
}

size_t EventJournal::baseline_count() const {
  size_t count = 0;
  for (const auto &[key, stream] : streams_) {
    (void)key;
    count += stream.baseline.size();
  }
  return count;
}

KirinoBroadcastEventView npt_view(const BaselineNPT &baseline) {
  const auto &reference = baseline.reference;
  KirinoBroadcastEventView out{};
  out.kind = KIRINO_BROADCAST_EVENT_NPT_REFERENCE;
  out.stamp = baseline.stamp;
  out.service = baseline.context.service;
  out.pid = baseline.context.pid;
  out.component_tag = baseline.context.component_id.value_or(0);
  out.data_event_id = reference.data_event_id;
  out.group_id = reference.group_id;
  out.version = reference.section_version;
  out.descriptor_ordinal = reference.descriptor_ordinal.value_or(0);
  out.sequence = reference.sequence;
  out.has_source_offset = baseline.context.source_offset.has_value();
  out.source_offset = baseline.context.source_offset.value_or(0);
  out.has_completion_source_offset = baseline.context.completion_source_offset.has_value();
  out.completion_source_offset = baseline.context.completion_source_offset.value_or(0);
  out.npt = {reference.content_id,    reference.post_discontinuity, reference.stc_reference_90khz,
             reference.npt_reference, reference.scale_numerator,    reference.scale_denominator};
  return out;
}
} // namespace kirino::broadcast
