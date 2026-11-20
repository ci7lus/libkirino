// SPDX-License-Identifier: MPL-2.0
#include "mmt/application_data.hpp"
#include "mmt/application_directory.hpp"
#include "si/si_internal.hpp"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace {
using namespace kirino;
using namespace kirino::mmt;
constexpr size_t shared_control_bytes = 2 * sizeof(void *);
constexpr size_t default_history = 64;
constexpr size_t default_bytes = 8 * 1024 * 1024;
constexpr size_t page_bytes = sizeof(KirinoMMTApplicationPage);
constexpr size_t page_change_bytes = sizeof(KirinoMMTApplicationChangeView) +
                                     sizeof(std::shared_ptr<const ApplicationTable>) +
                                     sizeof(std::shared_ptr<const ApplicationDirectories>) +
                                     sizeof(std::shared_ptr<const ApplicationLayout>) +
                                     sizeof(std::shared_ptr<const ApplicationNotification>);
constexpr size_t minimum_change_page_bytes = page_bytes + page_change_bytes;

uint64_t next_collector_id() {
  static std::atomic<uint64_t> next{1};
  auto id = next.load(std::memory_order_relaxed);
  do {
    if (id == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
  } while (!next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
  return id;
}

size_t array_bytes(size_t base, size_t count, size_t each) {
  if (count > (SIZE_MAX - base) / each)
    throw api::Error{KIRINO_LIMIT};
  return base + count * each;
}

bool equal(KirinoServiceID a, KirinoServiceID b) {
  return a.source.value == b.source.value && a.value == b.value;
}

bool equal(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

template <class T> struct TableArray {
  std::unique_ptr<T[]> items;
  size_t used = 0;

  explicit TableArray(size_t count) : items(count ? std::make_unique<T[]>(count) : nullptr) {}

  T *append(size_t count) {
    if (!count)
      return nullptr;
    auto *out = items.get() + used;
    used += count;
    return out;
  }
};

struct TableSize {
  size_t applications, profiles = 0, permissions = 0, urls = 0, bytes = 0;
  bool broadcast = false;

  explicit TableSize(const MhAit &ait) : applications(ait.applications.size()) {
    // All counts and string bytes come from a single checked MH-AIT section.
    for (const auto &app : ait.applications) {
      profiles += app.profiles.size();
      permissions += app.permissions.size();
      for (const auto &rule : app.permissions) {
        urls += rule.managed_urls.size();
        for (const auto &url : rule.managed_urls)
          bytes += url.size();
      }
      if (app.transport) {
        if (const auto *b = std::get_if<BroadcastApplicationEntry>(&*app.transport)) {
          broadcast = true;
          bytes += b->base_directory.size() + b->initial_path.size();
        } else {
          bytes += std::get<HttpApplicationEntry>(*app.transport).url.size();
        }
      }
    }
  }
};

KirinoMMTApplicationPermissionState permission_state(ApplicationPermissionState state) noexcept {
  switch (state) {
  case ApplicationPermissionState::missing:
    return KIRINO_MMT_APPLICATION_PERMISSION_MISSING;
  case ApplicationPermissionState::invalid:
    return KIRINO_MMT_APPLICATION_PERMISSION_INVALID;
  case ApplicationPermissionState::declared:
    return KIRINO_MMT_APPLICATION_PERMISSION_DECLARED;
  }
}
} // namespace

namespace kirino::mmt {
struct ApplicationWire {
  storage::RetainedLease lease;
  const uint8_t version;
  const std::vector<uint8_t> bytes;

  static size_t retained_bytes(size_t size) {
    return sizeof(ApplicationWire) + shared_control_bytes + size;
  }

  ApplicationWire(const std::shared_ptr<storage::RetainedBudget> &budget, uint8_t v,
                  std::span<const uint8_t> wire)
      : lease(budget, retained_bytes(wire.size())), version(v), bytes(wire.begin(), wire.end()) {}

  bool matches(uint8_t v, std::span<const uint8_t> wire) const noexcept {
    return version == v && std::equal(wire.begin(), wire.end(), bytes.begin(), bytes.end());
  }
};

struct ApplicationTable {
  storage::RetainedLease lease;
  const KirinoMMTApplicationReceipt receipt;
  const size_t count;
  TableArray<KirinoMMTApplicationView> rows, dt_rows;
  TableArray<KirinoMMTApplicationProfileView> profiles;
  TableArray<KirinoMMTApplicationPermissionView> permissions;
  TableArray<KirinoBytesView> urls;
  TableArray<uint8_t> bytes;

  static size_t retained_bytes(const TableSize &n) {
    return sizeof(ApplicationTable) + shared_control_bytes +
           (n.broadcast ? 2 : 1) * n.applications * sizeof(KirinoMMTApplicationView) +
           n.profiles * sizeof(KirinoMMTApplicationProfileView) +
           n.permissions * sizeof(KirinoMMTApplicationPermissionView) +
           n.urls * sizeof(KirinoBytesView) + n.bytes;
  }

  ApplicationTable(storage::RetainedLease reservation, KirinoMMTApplicationReceipt r,
                   const MhAit &ait, const TableSize &n)
      : lease(std::move(reservation)), receipt(r), count(n.applications), rows(count),
        dt_rows(n.broadcast ? count : 0), profiles(n.profiles), permissions(n.permissions),
        urls(n.urls), bytes(n.bytes) {
    for (const auto &app : ait.applications) {
      auto &row = *rows.append(1);
      row.organization_id = app.organization_id;
      row.application_id = app.application_id;
      row.control_code = app.control_code;
      switch (app.descriptor_state) {
      case ApplicationDescriptorState::missing:
        row.descriptor.state = KIRINO_MMT_APPLICATION_DESCRIPTOR_MISSING;
        break;
      case ApplicationDescriptorState::invalid:
        row.descriptor.state = KIRINO_MMT_APPLICATION_DESCRIPTOR_INVALID;
        break;
      case ApplicationDescriptorState::declared:
        row.descriptor.state = KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED;
        break;
      }
      row.descriptor.visibility = app.visibility;
      row.descriptor.service_bound = app.service_bound;
      row.descriptor.application_priority = app.application_priority;
      row.descriptor.present_application_priority =
          app.present_application_priority.value_or(false);
      row.recording_support = app.recording_supported
                                  ? KIRINO_MMT_APPLICATION_RECORDING_SUPPORTED
                                  : KIRINO_MMT_APPLICATION_RECORDING_UNSUPPORTED;
      row.permission_state = permission_state(app.permission_state);
      auto *p = profiles.append(app.profiles.size());
      row.descriptor.profiles = p;
      row.descriptor.profile_count = app.profiles.size();
      for (const auto &profile : app.profiles)
        *p++ = {profile.id, profile.major, profile.minor, profile.micro};

      auto *rules = permissions.append(app.permissions.size());
      row.permissions = rules;
      row.permission_count = app.permissions.size();
      for (const auto &rule : app.permissions) {
        auto *managed = urls.append(rule.managed_urls.size());
        *rules++ = {rule.bitmap, managed, rule.managed_urls.size()};
        for (const auto &url : rule.managed_urls)
          *managed++ = text(url);
      }
      if (app.transport) {
        if (const auto *http = std::get_if<HttpApplicationEntry>(&*app.transport))
          row.entry = {KIRINO_MMT_APPLICATION_ENTRY_HTTP, {.http_url = text(http->url)}};
      }
      if (dt_rows.items) {
        auto &dt_row = *dt_rows.append(1);
        dt_row = row;
        if (app.transport)
          if (const auto *b = std::get_if<BroadcastApplicationEntry>(&*app.transport))
            dt_row.entry = {KIRINO_MMT_APPLICATION_ENTRY_BROADCAST,
                            {.broadcast = {text(b->base_directory), text(b->initial_path)}}};
      }
    }
  }

  const KirinoMMTApplicationView *applications(bool has_dt) const noexcept {
    return has_dt && dt_rows.items ? dt_rows.items.get() : rows.items.get();
  }

  KirinoBytesView text(std::string_view string) noexcept {
    auto *out = bytes.append(string.size());
    if (out)
      std::memcpy(out, string.data(), string.size());
    return {out, string.size()};
  }
};
} // namespace kirino::mmt

KirinoMMTApplicationData::KirinoMMTApplicationData(KirinoMMTApplicationLimits limits)
    : id_(next_collector_id()),
      history_limit_(limits.max_history ? limits.max_history : default_history),
      budget_(std::make_shared<storage::RetainedBudget>(
          limits.max_retained_bytes ? limits.max_retained_bytes : default_bytes)),
      lease_(budget_,
             array_bytes(sizeof(*this) + sizeof(storage::RetainedBudget) + shared_control_bytes,
                         history_limit_, sizeof(Change))) {
  if (budget_->available() < minimum_change_page_bytes)
    throw api::Error{KIRINO_LIMIT};
  history_ = std::make_unique<Change[]>(history_limit_);
  resources_ = std::make_unique<ApplicationResources>(*this, limits.max_resource_bytes);
}

KirinoMMTApplicationData::~KirinoMMTApplicationData() { resources_->stop(); }

KirinoStatus KirinoMMTApplicationData::attach(const analysis::MMTState *owner,
                                              KirinoObservationID observation,
                                              KirinoServiceID service) {
  std::unique_lock lock(mutex_);
  if (owner_ && owner_ != owner)
    return KIRINO_INVALID_DATA;
  if (owner_ == owner && equal(service_, service))
    return KIRINO_OK;
  owner_ = owner;
  observation_ = observation;
  service_ = service;
  ++request_;
  reset(KIRINO_OK);
  lock.unlock();
  signal_update();
  return KIRINO_OK;
}

void KirinoMMTApplicationData::detach() noexcept {
  std::unique_lock lock(mutex_);
  owner_ = nullptr;
  service_ = {};
  ++request_;
  reset(KIRINO_CANCELLED);
  lock.unlock();
  signal_update();
}

void KirinoMMTApplicationData::begin_epoch(KirinoObservationID observation) noexcept {
  std::unique_lock lock(mutex_);
  observation_ = observation;
  reset(KIRINO_OK);
  lock.unlock();
  signal_update();
}

void KirinoMMTApplicationData::invalidate(KirinoStatus status) noexcept {
  std::unique_lock lock(mutex_);
  route_.reset();
  dt_incarnation_ = 0;
  accepted_wire_.reset();
  lose_publication(status);
  lock.unlock();
  signal_update();
}

KirinoMMTApplicationStateView KirinoMMTApplicationData::state() const noexcept {
  KirinoMMTApplicationStateView view{};
  view.service = service_;
  if (route_) {
    view.has_route = true;
    view.route = {context_view(route_->context),
                  route_->flow_generation,
                  route_->ait_packet,
                  route_->dt_message_flag,
                  route_->dt_packet.has_value(),
                  route_->dt_packet.value_or(0),
                  dt_incarnation_,
                  route_->document_resolution,
                  {},
                  0,
                  route_->completion_offset};
    view.route.event_route_count = route_->event_route_count;
    for (size_t i = 0; i < route_->event_route_count; ++i)
      view.route.event_routes[i] = {route_->event_routes[i].tag, route_->event_routes[i].packet};
  }
  if (table_) {
    view.has_ait = true;
    view.receipt = table_->receipt;
    view.applications = table_->applications(view.route.has_dt_packet);
    view.application_count = table_->count;
    if (table_->dt_rows.items)
      if (const auto &directories = resources_->directories()) {
        view.directories = directories->views.data();
        view.directory_count = directories->views.size();
      }
  }
  view.resource_status = resources_->status();
  view.layout = layout_ ? &layout_->view : nullptr;
  return view;
}

void KirinoMMTApplicationData::evict() noexcept {
  auto &old = history_[first_];
  evicted_through_ = old.view.sequence;
  old = {};
  first_ = (first_ + 1) % history_limit_;
  --count_;
}

void KirinoMMTApplicationData::publish(
    KirinoMMTApplicationChangeKind kind,
    std::shared_ptr<const ApplicationNotification> notification) noexcept {
  if (count_ == history_limit_)
    evict();
  ++sequence_;
  const auto view = state();
  KirinoMMTApplicationChangeView change{kind,    sequence_, view,      nullptr,
                                        nullptr, nullptr,   input_end_};
  if (kind == KIRINO_MMT_APPLICATION_ROUTE && route_)
    change.completion_offset = route_->completion_offset;
  if (kind == KIRINO_MMT_APPLICATION_AIT && table_)
    change.completion_offset = table_->receipt.completion_offset;
  if (kind == KIRINO_MMT_APPLICATION_LAYOUT && layout_)
    change.completion_offset = layout_->view.completion_offset;
  if (notification) {
    change.completion_offset = kind == KIRINO_MMT_APPLICATION_EVENT
                                   ? notification->event.receipt.completion_offset
                               : kind == KIRINO_MMT_APPLICATION_NPT_REFERENCE
                                   ? notification->reference.receipt.completion_offset
                                   : notification->viewer.receipt.completion_offset;
    if (kind == KIRINO_MMT_APPLICATION_EVENT)
      change.event = &notification->event;
    if (kind == KIRINO_MMT_APPLICATION_NPT_REFERENCE)
      change.npt_reference = &notification->reference;
    if (kind == KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION)
      change.viewer = &notification->viewer;
  }
  if (!notification)
    state_completion_ = change.completion_offset;
  const ApplicationActivation activation(change.completion_offset, latest_clock_);
  if (!notification)
    baseline_activation_ = activation;
  switch (kind) {
  case KIRINO_MMT_APPLICATION_ROUTE:
    timing_.route = activation;
    break;
  case KIRINO_MMT_APPLICATION_AIT:
    timing_.ait = activation;
    break;
  case KIRINO_MMT_APPLICATION_LAYOUT:
    timing_.layout = activation;
    break;
  case KIRINO_MMT_APPLICATION_DIRECTORY:
    timing_.directory = activation;
    break;
  default:
    break;
  }
  history_[(first_ + count_) % history_limit_] = {
      change,
      table_,
      view.directory_count ? resources_->directories() : nullptr,
      layout_,
      std::move(notification),
      presentation_history_ ? resources_->snapshot() : nullptr,
      references_,
      activation,
      timing_,
      reference_timing_};
  ++count_;
}

void KirinoMMTApplicationData::reset(KirinoStatus status) noexcept {
  state_completion_ = 0;
  latest_clock_.reset();
  timing_ = {};
  baseline_activation_ = {};
  reference_timing_ = {};
  timing_limited_ = false;
  processed_end_ = 0;
  references_.reset();
  layout_.reset();
  route_.reset();
  dt_incarnation_ = 0;
  accepted_wire_.reset();
  table_.reset();
  resources_->reset();
  while (count_)
    evict();
  evicted_through_ = sequence_;
  lost_at_ = 0;
  status_ = status;
}

void KirinoMMTApplicationData::lose_publication(KirinoStatus status) noexcept {
  references_.reset();
  layout_.reset();
  table_.reset();
  resources_->reset();
  while (count_)
    evict();
  lost_at_ = ++sequence_;
  loss_status_ = status_ = status;
}

void KirinoMMTApplicationData::on_application_route(
    const std::optional<ApplicationRoute> &next) noexcept {
  std::unique_lock lock(mutex_);
  if (!owner_ || route_ == next)
    return;
  const bool same_source = route_ && next && route_->same_ait_source(*next);
  if (!same_source || route_->event_routes != next->event_routes ||
      route_->event_route_count != next->event_route_count) {
    references_.reset();
    reference_timing_ = {};
  }
  if (!same_source) {
    accepted_wire_.reset();
    table_.reset();
    layout_.reset();
    timing_.ait = {};
    timing_.layout = {};
    status_ = KIRINO_OK;
  }
  const auto previous_dt = dt_incarnation_;
  if (!next || !next->dt_packet)
    dt_incarnation_ = 0;
  else if (!same_source || route_->dt_packet != next->dt_packet ||
           route_->data_generation != next->data_generation)
    dt_incarnation_ = sequence_ + 1;
  if (dt_incarnation_ != previous_dt) {
    resources_->reset();
    timing_.directory = {};
  }
  route_ = next;
  publish(KIRINO_MMT_APPLICATION_ROUTE);
  lock.unlock();
  signal_update();
}

void KirinoMMTApplicationData::on_application_route_repeat(const ApplicationRoute &route,
                                                           uint64_t offset) noexcept {
  std::lock_guard lock(mutex_);
  if (!owner_ || !route_ || !(*route_ == route))
    return;
  timing_.route.reconfirm(offset, latest_clock_);
  if (state_completion_ == route.completion_offset)
    baseline_activation_.reconfirm(offset, latest_clock_);
  for (size_t i = 0; i < count_; ++i) {
    auto &entry = history_[(first_ + i) % history_limit_];
    const auto &old = entry.view.state.route;
    if (!entry.view.state.has_route || !equal(entry.view.state.service, route.service) ||
        !context_matches(old.context, route.context) ||
        old.flow_generation != route.flow_generation || old.ait_packet != route.ait_packet ||
        old.dt_incarnation != dt_incarnation_ || old.completion_offset != route.completion_offset)
      continue;
    entry.timing.route.reconfirm(offset, latest_clock_);
    if (entry.view.kind == KIRINO_MMT_APPLICATION_ROUTE)
      entry.activation.reconfirm(offset, latest_clock_);
  }
}

bool KirinoMMTApplicationData::on_mh_ait(const MhAit &ait, std::span<const uint8_t> wire) noexcept {
  std::unique_lock lock(mutex_);
  if (!owner_ || !route_)
    return false;
  if (accepted_wire_ && accepted_wire_->version == ait.version &&
      !accepted_wire_->matches(ait.version, wire))
    return false;
  if (accepted_wire_ && accepted_wire_->version != ait.version)
    accepted_wire_.reset();

  table_.reset();
  const TableSize sizes(ait);
  const auto retained = ApplicationTable::retained_bytes(sizes);
  const bool same_wire = accepted_wire_ && accepted_wire_->matches(ait.version, wire);
  const auto required = retained + minimum_change_page_bytes +
                        (same_wire ? 0 : ApplicationWire::retained_bytes(wire.size()));
  while (count_ && (count_ == history_limit_ || budget_->available() < required))
    evict();
  const auto status = api::boundary([&] {
    if (budget_->available() < required)
      return KIRINO_LIMIT;
    const KirinoMMTApplicationReceipt receipt{
        id_,           request_,    observation_,         route_->service,
        sequence_ + 1, ait.version, ait.completion_offset};
    auto accepted =
        same_wire ? accepted_wire_ : std::make_shared<ApplicationWire>(budget_, ait.version, wire);
    storage::RetainedLease reservation(budget_, retained);
    table_ = std::make_shared<ApplicationTable>(std::move(reservation), receipt, ait, sizes);
    accepted_wire_ = std::move(accepted);
    return KIRINO_OK;
  });
  if (status != KIRINO_OK) {
    lose_publication(status);
  } else {
    if (!table_->dt_rows.items)
      resources_->reset();
    status_ = KIRINO_OK;
    publish(KIRINO_MMT_APPLICATION_AIT);
  }
  lock.unlock();
  signal_update();
  return status == KIRINO_OK;
}

void KirinoMMTApplicationData::on_mh_ait_repeat(const MhAit &ait,
                                                std::span<const uint8_t> wire) noexcept {
  std::unique_lock lock(mutex_);
  if (!owner_ || !route_)
    return;
  if (!accepted_wire_ || !accepted_wire_->matches(ait.version, wire))
    return;
  if (!table_) {
    lock.unlock();
    (void)on_mh_ait(ait, wire);
    return;
  }
  timing_.ait.reconfirm(ait.completion_offset, latest_clock_);
  if (state_completion_ == table_->receipt.completion_offset)
    baseline_activation_.reconfirm(ait.completion_offset, latest_clock_);
  for (size_t i = 0; i < count_; ++i) {
    auto &entry = history_[(first_ + i) % history_limit_];
    if (entry.table != table_)
      continue;
    entry.timing.ait.reconfirm(ait.completion_offset, latest_clock_);
    if (entry.view.kind == KIRINO_MMT_APPLICATION_AIT)
      entry.activation.reconfirm(ait.completion_offset, latest_clock_);
  }
}

void KirinoMMTApplicationData::on_application_ntp(const NtpObservation *ntp) noexcept {
  std::lock_guard lock(mutex_);
  if (!owner_)
    return;
  ApplicationClock clock;
  const auto status = api::boundary([&] {
    if (ntp)
      if (const auto received = owner_->application_clock(ntp->observed_offset))
        clock = std::make_shared<ApplicationClockReceipt>(budget_, *received);
    return KIRINO_OK;
  });
  timing_limited_ = status != KIRINO_OK;
  latest_clock_ = clock;
  timing_.observe(clock);
  baseline_activation_.observe(clock);
  for (auto &activation : reference_timing_)
    activation.observe(clock);
  for (size_t i = 0; i < count_; ++i) {
    auto &entry = history_[(first_ + i) % history_limit_];
    entry.activation.observe(clock);
    entry.timing.observe(clock);
    for (auto &activation : entry.reference_timing)
      activation.observe(clock);
  }
}

void KirinoMMTApplicationData::on_layout(const aribtlv::LayoutConfiguration &layout) noexcept {
  std::unique_lock lock(mutex_);
  if (!owner_ || !route_)
    return;
  const auto required = ApplicationLayout::retained_bytes(layout) + minimum_change_page_bytes;
  while (count_ && budget_->available() < required)
    evict();
  const auto status = api::boundary([&] {
    if (budget_->available() < required)
      return KIRINO_LIMIT;
    layout_ = std::make_shared<ApplicationLayout>(budget_, layout, observation_, service_,
                                                  route_->flow_generation, sequence_ + 1);
    publish(KIRINO_MMT_APPLICATION_LAYOUT);
    return KIRINO_OK;
  });
  if (status != KIRINO_OK)
    lose_publication(status);
  lock.unlock();
  signal_update();
}

template <class T>
bool KirinoMMTApplicationData::receive_notification(const T &source, uint8_t tag,
                                                    uint8_t version) noexcept {
  std::unique_lock lock(mutex_);
  if (!owner_ || !route_)
    return false;
  size_t payload = 0;
  if constexpr (std::is_same_v<T, aribtlv::StreamEvent>)
    payload = source.private_data.size();
  size_t required = ApplicationNotification::retained_bytes(payload) + minimum_change_page_bytes;
  if constexpr (std::is_same_v<T, aribtlv::StreamEvent>)
    if (source.npt_reference_message)
      required += sizeof(ApplicationReferenceSet) + 64;
  while (count_ && budget_->available() < required)
    evict();
  const auto status = api::boundary([&] {
    if (budget_->available() < required)
      return KIRINO_LIMIT;
    KirinoMMTApplicationSignalReceipt receipt{observation_,
                                              service_,
                                              context_view(route_->context),
                                              route_->flow_generation,
                                              sequence_ + 1,
                                              source.input_end_offset,
                                              source.source_packet_id,
                                              tag,
                                              version};
    auto notification = std::make_shared<ApplicationNotification>(budget_, source, receipt);
    const auto kind = notification->kind;
    if (kind == KIRINO_MMT_APPLICATION_NPT_REFERENCE) {
      references_ = std::make_shared<ApplicationReferenceSet>(budget_, references_, notification);
      for (size_t i = 0; i < references_->values.size(); ++i)
        if (references_->values[i] == notification)
          reference_timing_[i] = ApplicationActivation(receipt.completion_offset, latest_clock_);
    }
    publish(kind, std::move(notification));
    return KIRINO_OK;
  });
  if (status != KIRINO_OK)
    lose_publication(status);
  lock.unlock();
  signal_update();
  return status == KIRINO_OK;
}

bool KirinoMMTApplicationData::on_stream_event(const aribtlv::StreamEvent &event,
                                               uint8_t tag) noexcept {
  return receive_notification(event, tag, event.table_version);
}

bool KirinoMMTApplicationData::on_viewer(const aribtlv::ViewerParticipationNotification &viewer,
                                         uint8_t tag) noexcept {
  return receive_notification(viewer, tag, viewer.version);
}

KirinoStatus KirinoMMTApplicationData::read(const KirinoMMTApplicationCursor *cursor,
                                            KirinoMMTApplicationPage **out) const {
  std::lock_guard lock(mutex_);
  auto kind = KIRINO_MMT_APPLICATION_BASELINE;
  auto gap = KIRINO_MMT_APPLICATION_NO_GAP;
  auto status = status_;
  uint64_t next_sequence = sequence_;
  size_t count = 0, offset = 0;
  if (cursor) {
    if (cursor->collector_id != id_ || cursor->request_revision > request_ ||
        cursor->sequence > sequence_)
      return KIRINO_INVALID_DATA;
    if (cursor->request_revision != request_)
      gap = KIRINO_MMT_APPLICATION_REQUEST_CHANGED;
    else if (!equal(cursor->observation, observation_))
      gap = KIRINO_MMT_APPLICATION_ACQUISITION_CHANGED;
    else if (cursor->sequence < lost_at_) {
      gap = KIRINO_MMT_APPLICATION_PUBLICATION_LOST;
      status = loss_status_;
    } else if (cursor->sequence < evicted_through_)
      gap = KIRINO_MMT_APPLICATION_HISTORY_LOST;

    if (gap != KIRINO_MMT_APPLICATION_NO_GAP)
      kind = KIRINO_MMT_APPLICATION_GAP;
    else if (cursor->sequence == sequence_)
      return KIRINO_AGAIN;
    else {
      const auto available = budget_->available();
      if (available < minimum_change_page_bytes)
        return KIRINO_LIMIT;
      kind = KIRINO_MMT_APPLICATION_CHANGES;
      const auto pending = size_t(sequence_ - cursor->sequence);
      count = std::min(pending, (available - page_bytes) / page_change_bytes);
      offset = count_ - pending;
      next_sequence = cursor->sequence + count;
    }
  }
  storage::RetainedLease reservation(budget_, array_bytes(page_bytes, count, page_change_bytes));
  auto page = std::make_unique<KirinoMMTApplicationPage>();
  page->lease = std::move(reservation);
  page->view.kind = kind;
  page->view.status = status;
  page->view.gap = gap;
  if (kind != KIRINO_MMT_APPLICATION_GAP)
    page->view.next = {id_, request_, observation_, next_sequence};
  if (!cursor) {
    page->view.baseline = state();
    page->baseline = table_;
    page->baseline_layout = layout_;
    if (page->view.baseline.directory_count)
      page->baseline_directories = resources_->directories();
  } else if (count) {
    page->changes = std::make_unique<KirinoMMTApplicationChangeView[]>(count);
    page->tables = std::make_unique<std::shared_ptr<const ApplicationTable>[]>(count);
    page->directories = std::make_unique<std::shared_ptr<const ApplicationDirectories>[]>(count);
    page->layouts = std::make_unique<std::shared_ptr<const ApplicationLayout>[]>(count);
    page->notifications = std::make_unique<std::shared_ptr<const ApplicationNotification>[]>(count);
    for (size_t i = 0; i < count; ++i) {
      const auto &entry = history_[(first_ + offset + i) % history_limit_];
      page->changes[i] = entry.view;
      page->tables[i] = entry.table;
      page->directories[i] = entry.directories;
      page->layouts[i] = entry.layout;
      page->notifications[i] = entry.notification;
    }
    page->view.changes = page->changes.get();
    page->view.change_count = count;
  }
  *out = page.release();
  return KIRINO_OK;
}

bool KirinoMMTApplicationData::is_current(
    const KirinoMMTApplicationReceipt &receipt) const noexcept {
  std::lock_guard lock(mutex_);
  if (!table_)
    return false;
  const auto &r = table_->receipt;
  return r.collector_id == receipt.collector_id && r.request_revision == receipt.request_revision &&
         equal(r.observation, receipt.observation) && equal(r.service, receipt.service) &&
         r.ait_incarnation == receipt.ait_incarnation && r.wire_version == receipt.wire_version;
}

void KirinoMMTApplicationData::set_wake(KirinoMMTApplicationWake callback, void *context) noexcept {
  std::lock_guard lock(wake_mutex_);
  wake_ = callback;
  wake_context_ = context;
}

void KirinoMMTApplicationData::signal_update() const noexcept {
  std::lock_guard lock(wake_mutex_);
  if (wake_)
    wake_(wake_context_);
}

aribtlv::storage::Resource KirinoMMTApplicationData::application_data_storage() const noexcept {
  return resources_->storage();
}

bool KirinoMMTApplicationData::accepts_resource_input() const noexcept {
  return dt_incarnation_ && (!table_ || table_->dt_rows.items);
}

template <class T, class... Args>
void KirinoMMTApplicationData::enqueue_resource(T &&value, Args... args) noexcept {
  std::unique_lock lock(mutex_);
  if (!accepts_resource_input())
    return;
  const auto sequence = sequence_;
  const auto status = api::boundary([&] {
    resources_->enqueue(std::forward<T>(value), args...);
    return KIRINO_OK;
  });
  if (status != KIRINO_OK)
    resources_->lose(status);
  const bool changed = sequence != sequence_;
  lock.unlock();
  if (changed)
    signal_update();
}

void KirinoMMTApplicationData::on_data_directory(const aribtlv::DataDirectoryTable &table,
                                                 size_t size) noexcept {
  enqueue_resource(table, size);
}

void KirinoMMTApplicationData::on_data_management(const aribtlv::DataAssetManagementTable &table,
                                                  size_t size) noexcept {
  enqueue_resource(table, size);
}

void KirinoMMTApplicationData::on_data_unit(aribtlv::DataUnit &&unit) noexcept {
  enqueue_resource(std::move(unit));
}

void KirinoMMTApplicationData::on_application_data_loss(KirinoStatus status) noexcept {
  std::unique_lock lock(mutex_);
  if (!accepts_resource_input())
    return;
  const auto sequence = sequence_;
  resources_->lose(status);
  const bool changed = sequence != sequence_;
  lock.unlock();
  if (changed)
    signal_update();
}

KirinoStatus
KirinoMMTApplicationData::read_resource(const KirinoMMTApplicationResourceScope &scope,
                                        std::string_view path,
                                        KirinoMMTApplicationResourceResult &out) const {
  std::lock_guard lock(mutex_);
  return resources_->read(scope, path, out);
}

bool KirinoMMTApplicationData::is_current(
    const KirinoMMTApplicationResourceReceipt &receipt) const noexcept {
  std::lock_guard lock(mutex_);
  return resources_->is_current(receipt);
}

KirinoStatus KirinoMMTApplicationData::directory(const KirinoMMTApplicationResourceScope &scope,
                                                 std::string_view prefix,
                                                 KirinoMMTApplicationDirectoryResult &out) const {
  std::lock_guard lock(mutex_);
  return resources_->directory(scope, prefix, out);
}

KirinoStatus
KirinoMMTApplicationData::cache_directory(const KirinoMMTApplicationResourceScope &scope,
                                          std::string_view prefix,
                                          KirinoMMTApplicationDirectoryCacheResult &out) const {
  std::lock_guard lock(mutex_);
  return resources_->cache_directory(scope, prefix, out);
}

bool KirinoMMTApplicationData::is_current(
    const KirinoMMTApplicationDirectorySnapshot &proof) const noexcept {
  std::lock_guard lock(mutex_);
  return resources_->is_current(proof);
}
