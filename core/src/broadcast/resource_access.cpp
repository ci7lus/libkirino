// SPDX-License-Identifier: MPL-2.0
#include "resource_access.hpp"
#include "api/status_boundary.hpp"
#include <kirino/broadcast_events.h>
using namespace kirino::broadcast;

namespace kirino::broadcast {
KirinoStatus reserve_copy(const std::shared_ptr<BroadcastBudget> &budget, size_t bytes,
                          KirinoInformationBytes **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!budget || bytes > SIZE_MAX - sizeof(KirinoInformationBytes) - 64)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto value = std::make_unique<KirinoInformationBytes>();
    value->broadcast_lease = budget->reserve(bytes + sizeof(KirinoInformationBytes) + 64, nullptr,
                                             false, LeaseKind::copied_bytes);
    *out = value.release();
    return KIRINO_OK;
  });
}

KirinoModuleKey public_key(const ModuleKey &k) {
  return {{{k.source}, k.epoch},
          {{k.source}, k.service},
          k.request,
          k.generation,
          k.download,
          k.transaction,
          k.pid,
          k.module_id,
          k.component,
          k.data_event,
          k.version};
}

ModuleKey internal_key(const KirinoModuleKey &k) {
  return {k.observation.source.value,
          k.observation.acquisition_epoch,
          k.request_revision,
          k.service.value,
          k.module_revision,
          k.download_id,
          k.transaction_id,
          k.pid,
          k.module_id,
          k.component_tag,
          k.data_event_id,
          k.wire_version};
}
} // namespace kirino::broadcast

namespace {
KirinoBroadcastStringView text(const std::optional<std::string> &s) {
  return s ? KirinoBroadcastStringView{s->data(), s->size(), true} : KirinoBroadcastStringView{};
}

KirinoBroadcastStringView text(const std::string &s) { return {s.data(), s.size(), true}; }

KirinoBroadcastAccessState current_scope(KirinoBroadcast &b, const KirinoModuleKey &key) {
  if (!(b.request.mask & KIRINO_BROADCAST_RESOURCES))
    return KIRINO_BROADCAST_ACCESS_DISABLED;
  auto root = b.load_publication();
  if (key.observation.source.value != b.observation.source.value ||
      key.service.source.value != key.observation.source.value ||
      key.observation.acquisition_epoch != b.observation.acquisition_epoch ||
      key.request_revision != b.generation || root->loss_generation != b.loss_generation)
    return KIRINO_BROADCAST_ACCESS_STALE;
  return KIRINO_BROADCAST_ACCESS_AVAILABLE;
}

std::shared_ptr<const ResourceProjection>
make_projection(KirinoBroadcast &b, std::shared_ptr<const ModuleMetadata> metadata) {
  if (auto shared = metadata->projection.lock())
    return shared;
  auto n = metadata->resources.size();
  size_t params = 0;
  for (const auto &r : metadata->resources)
    params += r.content_type_parameters.size();
  auto lease = b.budget->reserve(sizeof(ResourceProjection) + 128 + n * sizeof(KirinoResourceView) +
                                 params * sizeof(KirinoResourceParameterView));
  auto projection = std::make_shared<ResourceProjection>();
  projection->budget = b.budget;
  projection->metadata = std::move(metadata);
  projection->views.reserve(n);
  projection->parameters.reserve(params);
  projection->view.key = public_key(projection->metadata->key);
  projection->view.metadata_revision = projection->metadata->revision;
  for (const auto &r : projection->metadata->resources) {
    kirino::analysis::count_work(kirino::analysis::Work::resource_metadata_copies);
    kirino::analysis::count_work(kirino::analysis::Work::resource_metadata_copy_bytes,
                                 sizeof(KirinoResourceView) +
                                     r.content_type_parameters.size() *
                                         sizeof(KirinoResourceParameterView));
    auto begin = projection->parameters.size();
    for (const auto &[name, value] : r.content_type_parameters)
      projection->parameters.push_back({text(name), text(value)});
    projection->views.push_back(
        {projection->view.key, r.ordinal, r.length, text(r.content_type), text(r.content_location),
         text(r.locator),
         r.content_type_parameters.empty() ? nullptr : projection->parameters.data() + begin,
         r.content_type_parameters.size()});
  }
  projection->view.resources = projection->views.data();
  projection->view.resource_count = n;
  lease->commit_metadata(sizeof(ResourceProjection) + 128 + n * sizeof(KirinoResourceView) +
                         params * sizeof(KirinoResourceParameterView));
  projection->lease = std::move(lease);
  projection->metadata->projection = projection;
  return projection;
}

std::unique_ptr<KirinoModuleBundle> make_bundle(KirinoBroadcast &b,
                                                std::shared_ptr<const ModuleContent> content) {
  auto n = content->metadata->resources.size();
  auto lease = b.budget->reserve(sizeof(KirinoModuleBundle) + 128 + n * sizeof(KirinoResource),
                                 nullptr, true);
  auto bundle = std::make_unique<KirinoModuleBundle>();
  bundle->lease = std::move(lease);
  bundle->budget = b.budget;
  bundle->projection = make_projection(b, content->metadata);
  bundle->content = std::move(content);
  bundle->resources = std::make_unique<KirinoResource[]>(n);
  for (size_t i = 0; i < n; ++i)
    bundle->resources[i] = {bundle.get(), i};
  return bundle;
}

void retry_publication(KirinoBroadcast &b) {
  auto old = b.load_publication();
  auto quality = b.resource_state();
  if (old->summary.stamp.content_revision == b.broadcast_content_revision &&
      old->summary.progress_revision == b.broadcast_progress_revision &&
      old->summary.resources.state == quality.state &&
      old->summary.resources.reasons == quality.reasons)
    return;
  auto root = std::make_shared<Publication>(*old);
  root->summary.resources = quality;
  root->summary.progress_revision = b.broadcast_progress_revision;
  root->summary.stamp.content_revision = b.broadcast_content_revision;
  root->summary.stamp.state_revision = ++b.state_serial;
  ++root->summary.publication_sequence;
  if (root->summary.resources.state == KIRINO_ACQUISITION_AVAILABLE ||
      root->summary.resources.state == KIRINO_ACQUISITION_ABSENT)
    root->summary.observed_mask |= KIRINO_BROADCAST_RESOURCES;
  b.publish(std::move(root));
}
} // namespace

extern "C" {
KirinoStatus kirino_broadcast_module_key(KirinoBroadcast *b, const KirinoModuleSelector *selector,
                                         KirinoModuleKey *out) {
  if (!b || !selector || !out)
    return KIRINO_INVALID_DATA;
  *out = {};
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    std::lock_guard control(b->ingress_mutex);
    if (!(b->request.mask & KIRINO_BROADCAST_RESOURCES) ||
        b->generation != b->processed_generation ||
        b->load_publication()->loss_generation != b->loss_generation)
      return KIRINO_AGAIN;
    for (const auto &[scope, entry] : b->carousels) {
      (void)scope;
      if (entry.context.service_id == selector->service_id &&
          entry.context.component_id == selector->component_tag) {
        auto key = entry.state->module_key(selector->module_id);
        if (key) {
          *out = public_key(*key);
          return KIRINO_OK;
        }
      }
    }
    return KIRINO_AGAIN;
  });
}

KirinoStatus kirino_broadcast_acquire_module(KirinoBroadcast *b, const KirinoModuleKey *key,
                                             KirinoModuleResult *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {KIRINO_BROADCAST_ACCESS_PENDING, 0, nullptr};
  if (!b || !key)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    uint64_t loss;
    {
      std::lock_guard control(b->ingress_mutex);
      out->state = current_scope(*b, *key);
      loss = b->loss_generation;
      if (out->state != KIRINO_BROADCAST_ACCESS_AVAILABLE)
        return KIRINO_OK;
    }
    out->state = KIRINO_BROADCAST_ACCESS_PENDING;
    auto found = b->carousels.find({key->service.value, key->component_tag, key->pid});
    if (found == b->carousels.end() || !b->catalog ||
        !b->catalog->current_service(found->second.context.service_id)) {
      out->state = KIRINO_BROADCAST_ACCESS_STALE;
      return KIRINO_OK;
    }
    auto &entry = found->second;
    auto expected = internal_key(*key);
    if (entry.state->module_key(key->module_id) != expected) {
      out->state = KIRINO_BROADCAST_ACCESS_STALE;
      return KIRINO_OK;
    }
    if (entry.state->module_list().dii_state != BMLDIIState::accepted) {
      out->state = KIRINO_BROADCAST_ACCESS_STALE;
      return KIRINO_OK;
    }
    if (entry.state->conflicted(key->module_id)) {
      out->state = KIRINO_BROADCAST_ACCESS_STALE;
      out->reason = KIRINO_ACQUISITION_REASON_CONFLICT;
      return KIRINO_OK;
    }
    try {
      auto transaction = b->budget->reserve(64, nullptr, false, LeaseKind::reservation);
      auto completion =
          entry.state->retry_completion(key->module_id, b->load_publication()->summary.stamp);
      if (completion.content_changed)
        ++b->broadcast_content_revision;
      if (completion.progress_changed)
        ++b->broadcast_progress_revision;
      auto wire = entry.state->completed(key->module_id);
      if (!wire) {
        out->state = completion.status == CarouselStatus::capacity_exceeded
                         ? KIRINO_BROADCAST_ACCESS_LIMITED
                         : KIRINO_BROADCAST_ACCESS_PENDING;
        return KIRINO_OK;
      }
      if (entry.state->completed_count() == entry.state->module_list().modules.size())
        entry.wire_fault_reasons &= ~uint32_t(KIRINO_ACQUISITION_REASON_LIMIT);
      auto record = entry.resources.find(key->module_id);
      bool retry = record == entry.resources.end() ||
                   record->second->outcome.status == ResourceBuildStatus::capacity_exceeded;
      if (retry)
        b->build_module_resources(entry, wire);
      auto result = entry.resources.at(key->module_id);
      out->reason = result->outcome.status == ResourceBuildStatus::malformed
                        ? KIRINO_ACQUISITION_REASON_INVALID
                    : result->outcome.status == ResourceBuildStatus::capacity_exceeded
                        ? KIRINO_ACQUISITION_REASON_LIMIT
                        : 0;
      std::unique_ptr<KirinoModuleBundle> bundle;
      bool admission_limited = false;
      try {
        if (result->outcome.content)
          bundle = make_bundle(*b, result->outcome.content);
      } catch (const kirino::api::Error &e) {
        if (e.status != KIRINO_LIMIT)
          throw;
        admission_limited = true;
      }
      std::lock_guard control(b->ingress_mutex);
      auto state = current_scope(*b, *key);
      if (state != KIRINO_BROADCAST_ACCESS_AVAILABLE || loss != b->loss_generation) {
        out->state =
            state == KIRINO_BROADCAST_ACCESS_AVAILABLE ? KIRINO_BROADCAST_ACCESS_STALE : state;
        return KIRINO_OK;
      }
      if (retry || completion.content_changed ||
          b->load_publication()->summary.stamp.content_revision != b->broadcast_content_revision)
        retry_publication(*b);
      if (bundle) {
        out->state = KIRINO_BROADCAST_ACCESS_AVAILABLE;
        out->bundle = bundle.release();
      } else
        out->state =
            (admission_limited || result->outcome.status == ResourceBuildStatus::capacity_exceeded)
                ? KIRINO_BROADCAST_ACCESS_LIMITED
                : KIRINO_BROADCAST_ACCESS_UNSUPPORTED;
    } catch (const kirino::api::Error &e) {
      if (e.status != KIRINO_LIMIT)
        throw;
      out->state = KIRINO_BROADCAST_ACCESS_LIMITED;
    }
    return KIRINO_OK;
  });
}

void kirino_module_bundle_retain(KirinoModuleBundle *p) {
  if (p)
    ++p->references;
}

void kirino_module_bundle_release(KirinoModuleBundle *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoModuleBundleView *kirino_module_bundle_view(const KirinoModuleBundle *p) {
  return p ? &p->projection->view : nullptr;
}

KirinoStatus kirino_module_bundle_resource(const KirinoModuleBundle *p, size_t ordinal,
                                           KirinoResource **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!p || ordinal >= p->projection->view.resource_count)
    return KIRINO_INVALID_DATA;
  auto result = &p->resources[ordinal];
  kirino_module_bundle_retain(result->bundle);
  *out = result;
  return KIRINO_OK;
}

void kirino_resource_retain(KirinoResource *p) {
  if (p)
    kirino_module_bundle_retain(p->bundle);
}

void kirino_resource_release(KirinoResource *p) {
  if (p)
    kirino_module_bundle_release(p->bundle);
}

const KirinoResourceView *kirino_resource_view(const KirinoResource *p) {
  return p ? &p->bundle->projection->views[p->ordinal] : nullptr;
}

KirinoStatus kirino_resource_bytes(const KirinoResource *p, const uint8_t **out, size_t *count) {
  if (!out || !count)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  *count = 0;
  if (!p)
    return KIRINO_INVALID_DATA;
  auto bytes = p->bundle->content->body(p->ordinal);
  *out = reinterpret_cast<const uint8_t *>(bytes.data());
  *count = bytes.size();
  return KIRINO_OK;
}

KirinoStatus kirino_module_bundle_reserve_copied_bytes(const KirinoModuleBundle *p, size_t count,
                                                       KirinoInformationBytes **out) {
  return reserve_copy(p ? p->budget : nullptr, count, out);
}
}

void KirinoBroadcast::invalidate_waiters(KirinoBroadcastAccessState state) {
  for (auto &weak : waiters)
    if (auto control = weak.lock())
      control->invalidate(state);
  waiters.clear();
}

void KirinoBroadcast::revalidate_waiters() {
  std::erase_if(waiters, [&](const auto &weak) {
    auto control = weak.lock();
    if (!control)
      return true;
    const auto &key = control->key;
    auto found = carousels.find({key.service, key.component, key.pid});
    if (found == carousels.end() || found->second.state->module_key(key.module_id) != key ||
        found->second.state->conflicted(key.module_id) ||
        found->second.state->module_list().dii_state != BMLDIIState::accepted ||
        !catalog->current_service(found->second.context.service_id))
      control->invalidate(KIRINO_BROADCAST_ACCESS_STALE);
    return control->invalidated.load() != KIRINO_BROADCAST_ACCESS_PENDING;
  });
}

KirinoBroadcastWait::~KirinoBroadcastWait() {
  kirino_module_bundle_release(result.bundle);
  if (collector) {
    {
      std::lock_guard lock(collector->ingress_mutex);
      std::erase_if(collector->waiters, [&](const auto &weak) {
        auto value = weak.lock();
        return !value || value == control;
      });
    }
    kirino_broadcast_release(collector);
  }
}

extern "C" {
KirinoStatus kirino_broadcast_wait_begin(KirinoBroadcast *b, const KirinoModuleKey *key,
                                         uint32_t timeout, KirinoBroadcastWait **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b || !key || timeout > 30000)
    return KIRINO_INVALID_DATA;
  const auto start = kirino_broadcast_uptime_ns();
  return kirino::api::boundary([&] {
    auto storage = b->budget->reserve(sizeof(KirinoBroadcastWait) + sizeof(WaitControl) + 192);
    auto quota = b->budget->reserve(0, nullptr, false, LeaseKind::waiter);
    auto wait = std::make_unique<KirinoBroadcastWait>();
    wait->storage = std::move(storage);
    wait->control = std::make_shared<WaitControl>();
    wait->control->key = internal_key(*key);
    wait->control->quota = std::move(quota);
    wait->key = *key;
    wait->deadline = start + uint64_t(timeout ? timeout : 5000) * 1000000;
    kirino_broadcast_retain(b);
    wait->collector = b;
    {
      std::lock_guard lock(b->ingress_mutex);
      std::erase_if(b->waiters, [](const auto &weak) {
        auto value = weak.lock();
        return !value || value->invalidated.load() != KIRINO_BROADCAST_ACCESS_PENDING ||
               !std::atomic_load(&value->quota);
      });
      auto state = current_scope(*b, *key);
      if (state != KIRINO_BROADCAST_ACCESS_AVAILABLE)
        wait->control->invalidate(state);
      else
        b->waiters.push_back(wait->control);
    }
    *out = wait.release();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_wait_poll(KirinoBroadcastWait *p, KirinoModuleResult *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {KIRINO_BROADCAST_ACCESS_PENDING, 0, nullptr};
  if (!p)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard lock(p->mutex);
    if (!p->terminal) {
      if (p->cancelled.load())
        p->result.state = KIRINO_BROADCAST_ACCESS_CANCELLED;
      else if (p->control->invalidated.load() != KIRINO_BROADCAST_ACCESS_PENDING)
        p->result.state = p->control->invalidated.load();
      else if (kirino_broadcast_uptime_ns() >= p->deadline)
        p->result.state = KIRINO_BROADCAST_ACCESS_DEADLINE;
      else {
        auto status = kirino_broadcast_acquire_module(p->collector, &p->key, &p->result);
        if (status != KIRINO_OK)
          return status;
        if (p->cancelled.load() ||
            p->control->invalidated.load() != KIRINO_BROADCAST_ACCESS_PENDING ||
            kirino_broadcast_uptime_ns() >= p->deadline) {
          kirino_module_bundle_release(p->result.bundle);
          p->result.bundle = nullptr;
          p->result.state = p->cancelled.load() ? KIRINO_BROADCAST_ACCESS_CANCELLED
                            : p->control->invalidated.load() != KIRINO_BROADCAST_ACCESS_PENDING
                                ? p->control->invalidated.load()
                                : KIRINO_BROADCAST_ACCESS_DEADLINE;
        }
      }
      p->terminal = p->result.state != KIRINO_BROADCAST_ACCESS_PENDING &&
                    p->result.state != KIRINO_BROADCAST_ACCESS_LIMITED;
      if (p->terminal)
        std::atomic_store(&p->control->quota, std::shared_ptr<BroadcastLease>{});
    }
    *out = p->result;
    kirino_module_bundle_retain(out->bundle);
    return KIRINO_OK;
  });
}

void kirino_broadcast_wait_cancel(KirinoBroadcastWait *p) {
  if (!p)
    return;
  p->cancelled.store(true);
  std::lock_guard lock(p->mutex);
  if (!p->terminal) {
    p->terminal = true;
    p->result = {KIRINO_BROADCAST_ACCESS_CANCELLED, 0, nullptr};
    std::atomic_store(&p->control->quota, std::shared_ptr<BroadcastLease>{});
  }
}

void kirino_broadcast_wait_release(KirinoBroadcastWait *p) { delete p; }
}
extern "C" {
KirinoStatus kirino_broadcast_module_metadata(KirinoBroadcast *b, const KirinoModuleKey *key,
                                              KirinoModuleMetadataResult *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {KIRINO_BROADCAST_ACCESS_PENDING, 0, nullptr};
  if (!b || !key)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    {
      std::lock_guard control(b->ingress_mutex);
      out->state = current_scope(*b, *key);
      if (out->state != KIRINO_BROADCAST_ACCESS_AVAILABLE)
        return KIRINO_OK;
    }
    auto summary = b->module_summary(internal_key(*key));
    out->state = summary.state;
    out->reasons = summary.reasons;
    if (out->state != KIRINO_BROADCAST_ACCESS_AVAILABLE)
      return KIRINO_OK;
    auto &entry = b->carousels.at({key->service.value, key->component_tag, key->pid});
    auto lease = b->budget->reserve(sizeof(KirinoModuleMetadata) + 64, nullptr, true);
    auto value = std::make_unique<KirinoModuleMetadata>();
    value->projection =
        make_projection(*b, entry.resources.at(key->module_id)->outcome.content->metadata);
    value->lease = std::move(lease);
    std::lock_guard control(b->ingress_mutex);
    out->state = current_scope(*b, *key);
    if (out->state == KIRINO_BROADCAST_ACCESS_AVAILABLE)
      out->metadata = value.release();
    return KIRINO_OK;
  });
}

void kirino_module_metadata_retain(KirinoModuleMetadata *p) {
  if (p)
    ++p->references;
}

void kirino_module_metadata_release(KirinoModuleMetadata *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoModuleBundleView *kirino_module_metadata_view(const KirinoModuleMetadata *p) {
  return p ? &p->projection->view : nullptr;
}

KirinoStatus kirino_module_metadata_reserve_copied_bytes(const KirinoModuleMetadata *p,
                                                         size_t count,
                                                         KirinoInformationBytes **out) {
  return reserve_copy(p ? p->projection->budget : nullptr, count, out);
}
}

extern "C" KirinoStatus kirino_module_bundle_metadata(const KirinoModuleBundle *p,
                                                      KirinoModuleMetadata **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!p)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto value = std::make_unique<KirinoModuleMetadata>();
    value->lease = p->budget->reserve(sizeof(KirinoModuleMetadata) + 64, nullptr, true);
    value->projection = p->projection;
    *out = value.release();
    return KIRINO_OK;
  });
}
