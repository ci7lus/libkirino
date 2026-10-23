// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "si/si_work.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <kirino/broadcast_events.h>
#include <thread>
using namespace broadcast_test;

struct AccessInput {
  Analysis a = analysis();
  Broadcast b;
  uint64_t offset = 0;
  uint8_t cc = 0;
  std::array<std::byte, 3> payload{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};

  explicit AccessInput(const KirinoBroadcastLimits *limits = nullptr) : b(collector(limits)) {
    attach(a.get(), b.get(), KIRINO_BROADCAST_RESOURCES);
    Input headers;
    headers.add(0, pat());
    headers.add(0x100, data_pmt());
    headers.add(0x11, sdt());
    headers.add(0x24, bit());
    feed(a.get(), headers);
    offset += headers.bytes.size();
    process(b.get());
  }

  void section(const std::vector<std::byte> &wire) {
    Input data;
    data.cc[0x150] = cc;
    Bytes bytes;
    for (auto v : wire)
      bytes.push_back(std::to_integer<uint8_t>(v));
    data.add(0x150, bytes);
    cc = data.cc[0x150];
    feed(a.get(), data, offset);
    offset += data.bytes.size();
    process(b.get());
  }

  void roster(uint8_t version = 1) { section(carousel_test::dii(payload, 16, version)); }

  void body(uint8_t version = 1) { section(carousel_test::ddb(0, payload, version, 0)); }

  KirinoModuleKey key() {
    KirinoModuleSelector selector{100, 7, 0x40};
    KirinoModuleKey out{};
    CHECK_EQ(kirino_broadcast_module_key(b.get(), &selector, &out), KIRINO_OK);
    return out;
  }
};

using Bundle = std::unique_ptr<KirinoModuleBundle, decltype(&kirino_module_bundle_release)>;

static Bundle acquire(KirinoBroadcast *b, const KirinoModuleKey &key) {
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_acquire_module(b, &key, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
  CHECK(result.bundle);
  return {result.bundle, kirino_module_bundle_release};
}

static void projection_copy_bytes_include_parameter_rows() {
  using namespace kirino::analysis;
  AccessInput input;
  const std::string entity = "Content-Type: text/plain; charset=utf-8; note=brief\r\n\r\nbody";
  std::vector<std::byte> bytes;
  for (char c : entity)
    bytes.push_back(std::byte(c));
  input.section(carousel_test::dii(bytes, bytes.size()));
  input.section(carousel_test::ddb(0, bytes, 1, 0));
  const auto before = work_counts;
  auto bundle = acquire(input.b.get(), input.key());
  const auto *view = kirino_module_bundle_view(bundle.get());
  CHECK_EQ(view->resource_count, 1);
  CHECK_EQ(view->resources[0].parameter_count, 2);
  CHECK_EQ(work_counts.resource_metadata_copies - before.resource_metadata_copies, 1);
  CHECK_EQ(work_counts.resource_metadata_copy_bytes - before.resource_metadata_copy_bytes,
           sizeof(KirinoResourceView) + 2 * sizeof(KirinoResourceParameterView));
  auto shared = acquire(input.b.get(), input.key());
  CHECK_EQ(work_counts.resource_metadata_copy_bytes - before.resource_metadata_copy_bytes,
           sizeof(KirinoResourceView) + 2 * sizeof(KirinoResourceParameterView));
}

static void retained_body_survives_epoch_and_owner() {
  AccessInput input;
  input.roster();
  input.body();
  auto key = input.key();
  auto before = query(input.b.get());
  auto bundle = acquire(input.b.get(), key);
  CHECK_EQ(kirino_module_bundle_view(bundle.get())->resource_count, 1);
  KirinoResource *r = nullptr;
  CHECK_EQ(kirino_module_bundle_resource(bundle.get(), 0, &r), KIRINO_OK);
  CHECK_EQ(query(input.b.get()).outstanding_handles, before.outstanding_handles + 1);
  bundle.reset();
  auto ledger = input.b->budget;
  auto observation = query(input.b.get()).stamp.observation;
  ++observation.acquisition_epoch;
  input.b->reset(observation);
  KirinoModuleResult stale{};
  CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &key, &stale), KIRINO_OK);
  CHECK_EQ(stale.state, KIRINO_BROADCAST_ACCESS_STALE);
  CHECK(!stale.bundle);
  input.a.reset();
  input.b.reset();
  const uint8_t *bytes = nullptr;
  size_t count = 0;
  CHECK_EQ(kirino_resource_bytes(r, &bytes, &count), KIRINO_OK);
  CHECK_EQ(std::string(reinterpret_cast<const char *>(bytes), count), "one");
  kirino_resource_release(r);
  CHECK_EQ(ledger->retained_bytes(), 0);
  CHECK_EQ(ledger->handle_count(), 0);
}

static void module_acquisition_is_one_revision() {
  AccessInput input;
  input.roster();
  input.body();
  auto key = input.key();
  auto held = acquire(input.b.get(), key);
  input.roster(2);
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &key, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_STALE);
  auto next = input.key();
  CHECK(next.module_revision != key.module_revision);
  CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &next, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_PENDING);
  input.body(2);
  auto fresh = acquire(input.b.get(), next);
  CHECK_EQ(kirino_module_bundle_view(held.get())->key.wire_version, 1);
  CHECK_EQ(kirino_module_bundle_view(fresh.get())->key.wire_version, 2);
}

static void wait_and_reservation_release() {
  KirinoBroadcastLimits limits{};
  limits.max_handles = 1;
  limits.max_waiters = 8;
  limits.max_copied_bytes = 256;
  AccessInput input(&limits);
  input.roster();
  auto key = input.key();
  auto baseline = query(input.b.get());
  KirinoBroadcastWait *wait = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &wait), KIRINO_OK);
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_wait_poll(wait, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_PENDING);
  input.body();
  auto held = acquire(input.b.get(), key);
  auto retained = query(input.b.get());
  CHECK_EQ(kirino_broadcast_wait_poll(wait, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_LIMITED);
  CHECK(!result.bundle);
  CHECK_EQ(query(input.b.get()).retained_bytes, retained.retained_bytes);
  held.reset();
  CHECK_EQ(kirino_broadcast_wait_poll(wait, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
  CHECK(result.bundle);
  Bundle available(result.bundle, kirino_module_bundle_release);
  auto reserved = query(input.b.get()).retained_bytes;
  KirinoInformationBytes *copy = nullptr;
  CHECK_EQ(kirino_module_bundle_reserve_copied_bytes(available.get(), 80, &copy), KIRINO_OK);
  KirinoInformationBytes *rejected = nullptr;
  CHECK_EQ(kirino_module_bundle_reserve_copied_bytes(available.get(), 200, &rejected),
           KIRINO_LIMIT);
  CHECK(!rejected);
  kirino_information_bytes_release(copy);
  CHECK_EQ(query(input.b.get()).retained_bytes, reserved);
  available.reset();
  kirino_broadcast_wait_release(wait);
  CHECK_EQ(query(input.b.get()).outstanding_handles, baseline.outstanding_handles);
  auto after = query(input.b.get());
  auto once = acquire(input.b.get(), key);
  auto charged = query(input.b.get());
  CHECK_GT(charged.retained_bytes, after.retained_bytes);
  once.reset();
  CHECK_EQ(query(input.b.get()).retained_bytes, after.retained_bytes);
}

static void wait_limits_cancel_deadline_and_disable() {
  AccessInput input;
  input.roster();
  auto key = input.key();
  auto before = query(input.b.get());
  std::vector<KirinoBroadcastWait *> waits;
  for (size_t i = 0; i < 8; ++i) {
    KirinoBroadcastWait *wait = nullptr;
    CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &wait), KIRINO_OK);
    waits.push_back(wait);
  }
  KirinoBroadcastWait *extra = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &extra), KIRINO_LIMIT);
  CHECK(!extra);
  kirino_broadcast_wait_cancel(waits[0]);
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 1, &extra), KIRINO_OK);
  std::this_thread::sleep_for(std::chrono::milliseconds(3));
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_wait_poll(extra, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_DEADLINE);
  kirino_broadcast_wait_release(extra);
  CHECK_EQ(kirino_broadcast_wait_poll(waits[0], &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_CANCELLED);
  input.roster(2);
  CHECK_EQ(kirino_broadcast_wait_poll(waits[1], &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_STALE);
  auto current = input.key();
  KirinoBroadcastWait *disabled = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &current, 0, &disabled), KIRINO_OK);
  attach(input.a.get(), input.b.get(), 0);
  for (size_t i = 2; i < waits.size(); ++i) {
    CHECK_EQ(kirino_broadcast_wait_poll(waits[i], &result), KIRINO_OK);
    CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_STALE);
  }
  CHECK_EQ(kirino_broadcast_wait_poll(disabled, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_DISABLED);
  kirino_broadcast_wait_release(disabled);
  for (auto wait : waits)
    kirino_broadcast_wait_release(wait);
  CHECK_EQ(query(input.b.get()).outstanding_handles, before.outstanding_handles);
}

static void disable_recovers_wait_quota_before_poll() {
  AccessInput input;
  input.roster();
  auto key = input.key();
  std::vector<KirinoBroadcastWait *> old;
  for (size_t i = 0; i < 8; ++i) {
    KirinoBroadcastWait *wait = nullptr;
    CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &wait), KIRINO_OK);
    old.push_back(wait);
  }
  attach(input.a.get(), input.b.get(), 0);
  auto baseline = query(input.b.get()).retained_bytes;
  KirinoBroadcastWait *next = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &next), KIRINO_OK);
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_wait_poll(next, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_DISABLED);
  CHECK_GT(query(input.b.get()).retained_bytes, baseline);
  kirino_broadcast_wait_release(next);
  CHECK_EQ(query(input.b.get()).retained_bytes, baseline);
  for (auto wait : old)
    kirino_broadcast_wait_release(wait);
}

static void capacity_retry_publishes_without_ingress() {
  AccessInput input;
  input.roster();
  auto key = input.key();
  auto &budget = *input.b->budget;
  auto filler = budget.reserve(input.b->limits.max_metadata_bytes - budget.metadata_bytes() - 1);
  filler->commit_metadata(input.b->limits.max_metadata_bytes - budget.metadata_bytes() - 1);
  input.body();
  CHECK_EQ(query(input.b.get()).resources.state, KIRINO_ACQUISITION_STALE);
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &key, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_LIMITED);
  CHECK(!result.bundle);
  filler.reset();
  auto before = query(input.b.get());
  auto bundle = acquire(input.b.get(), key);
  auto after = query(input.b.get());
  CHECK_EQ(after.resources.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_GT(after.stamp.content_revision, before.stamp.content_revision);
  CHECK_GT(after.publication_sequence, before.publication_sequence);
}

static void wire_completion_retries_without_new_ddb() {
  AccessInput input;
  std::vector<std::byte> payload(128 * 1024, std::byte{'q'});
  input.section(carousel_test::dii(payload, 1024));
  for (size_t block = 0; block < 127; ++block)
    input.section(
        carousel_test::ddb(block, std::span(payload).subspan(block * 1024, 1024), 1, 127));
  auto &budget = *input.b->budget;
  auto filler = budget.reserve(budget.max_bytes() - budget.retained_bytes() - 64 * 1024);
  input.section(carousel_test::ddb(127, std::span(payload).last(1024), 1, 127));
  CHECK_EQ(query(input.b.get()).resources.state, KIRINO_ACQUISITION_STALE);
  CHECK_EQ(input.b->carousels.begin()->second.state->received_blocks(), 128);
  CHECK_EQ(input.b->carousels.begin()->second.state->completed_count(), 0);
  auto key = input.key();
  filler.reset();
  auto bundle = acquire(input.b.get(), key);
  CHECK_EQ(kirino_module_bundle_view(bundle.get())->resources[0].byte_count, payload.size());
  CHECK_EQ(query(input.b.get()).resources.state, KIRINO_ACQUISITION_AVAILABLE);
}

static void group_admits_257_resources_once() {
  AccessInput input;
  std::string entity = "Content-Type: multipart/mixed; boundary=p\r\n\r\n";
  for (size_t i = 0; i < 257; ++i)
    entity += "--p\r\nContent-Type: text/plain\r\nContent-Location: "
              "../same\r\n\r\nx\r\n";
  entity += "--p--\r\n";
  std::vector<std::byte> payload;
  for (auto c : entity)
    payload.push_back(std::byte(uint8_t(c)));
  input.section(carousel_test::dii(payload, 512));
  for (size_t start = 0; start < payload.size(); start += 512)
    input.section(carousel_test::ddb(
        start / 512,
        std::span(payload).subspan(start, std::min<size_t>(512, payload.size() - start)), 1,
        uint8_t((payload.size() + 511) / 512 - 1)));
  auto baseline = query(input.b.get());
  auto bundle = acquire(input.b.get(), input.key());
  CHECK_EQ(kirino_module_bundle_view(bundle.get())->resource_count, 257);
  auto admitted = query(input.b.get());
  std::vector<KirinoResource *> resources;
  for (size_t i = 0; i < 257; ++i) {
    KirinoResource *resource = nullptr;
    CHECK_EQ(kirino_module_bundle_resource(bundle.get(), i, &resource), KIRINO_OK);
    resources.push_back(resource);
    CHECK_EQ(kirino_resource_view(resource)->ordinal, i);
    const uint8_t *body = nullptr;
    size_t count = 0;
    CHECK_EQ(kirino_resource_bytes(resource, &body, &count), KIRINO_OK);
    CHECK_EQ(count, 1);
    CHECK_EQ(body[0], 'x');
  }
  CHECK_EQ(query(input.b.get()).retained_bytes, admitted.retained_bytes);
  CHECK_EQ(query(input.b.get()).outstanding_handles, baseline.outstanding_handles + 1);
  bundle.reset();
  for (auto resource : resources)
    kirino_resource_release(resource);
  CHECK_EQ(query(input.b.get()).retained_bytes, baseline.retained_bytes);
}

static void update_acquisition_stress() {
  AccessInput input;
  input.payload[0] = std::byte{1};
  input.roster();
  input.body();
  auto writer = std::async(std::launch::async, [&] {
    for (uint8_t version = 2; version < 64; ++version) {
      input.payload[0] = std::byte(version);
      input.roster(version);
      input.body(version);
    }
  });
  for (size_t i = 0; i < 1000; ++i) {
    auto key = input.key();
    KirinoModuleResult result{};
    CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &key, &result), KIRINO_OK);
    Bundle owner(result.bundle, kirino_module_bundle_release);
    if (result.state != KIRINO_BROADCAST_ACCESS_AVAILABLE) {
      CHECK(result.state == KIRINO_BROADCAST_ACCESS_PENDING ||
            result.state == KIRINO_BROADCAST_ACCESS_STALE);
      continue;
    }
    CHECK_EQ(kirino_module_bundle_view(owner.get())->key.module_revision, key.module_revision);
    KirinoResource *resource = nullptr;
    CHECK_EQ(kirino_module_bundle_resource(owner.get(), 0, &resource), KIRINO_OK);
    const uint8_t *body = nullptr;
    size_t count = 0;
    CHECK_EQ(kirino_resource_bytes(resource, &body, &count), KIRINO_OK);
    CHECK_EQ(count, 3);
    CHECK_EQ(body[0], key.wire_version);
    kirino_resource_release(resource);
  }
  writer.get();
}

static void roster_change_recovers_wait_quota_before_poll() {
  KirinoBroadcastLimits limits{};
  limits.max_waiters = 1;
  AccessInput input(&limits);
  input.roster();
  auto old_key = input.key();
  KirinoBroadcastWait *old = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &old_key, 0, &old), KIRINO_OK);
  input.roster(2);
  auto key = input.key();
  KirinoBroadcastWait *next = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &next), KIRINO_OK);
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_wait_poll(old, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_STALE);
  kirino_broadcast_wait_release(old);
  kirino_broadcast_wait_release(next);
}

static void conflict_invalidates_pending_access() {
  AccessInput input;
  input.roster();
  input.body();
  auto key = input.key();
  KirinoBroadcastWait *wait = nullptr;
  CHECK_EQ(kirino_broadcast_wait_begin(input.b.get(), &key, 0, &wait), KIRINO_OK);
  input.payload[0] = std::byte{'t'};
  input.body();
  KirinoModuleResult result{};
  CHECK_EQ(kirino_broadcast_wait_poll(wait, &result), KIRINO_OK);
  CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_STALE);
  kirino_broadcast_wait_release(wait);
}

static void partial_pmt_notifies_module_invalidation() {
  AccessInput input;
  input.roster();
  input.body();
  KirinoBroadcastDelta *delta = nullptr;
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), nullptr, &delta), KIRINO_OK);
  auto cursor = kirino_broadcast_delta_view(delta)->next_cursor;
  kirino_broadcast_delta_release(delta);
  Input changed;
  changed.cc[0x100] = 1;
  changed.add(0x100, data_pmt(1, 0, 1));
  feed(input.a.get(), changed, input.offset);
  process(input.b.get());
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
  auto view = kirino_broadcast_delta_view(delta);
  CHECK_EQ(view->module_count, 1);
  CHECK_EQ(view->modules[0].state, KIRINO_BROADCAST_ACCESS_STALE);
  kirino_broadcast_delta_release(delta);
}

static void change_history_requires_explicit_resynchronization() {
  KirinoBroadcastLimits limits{};
  limits.max_changes = 2;
  AccessInput input(&limits);
  KirinoBroadcastDelta *delta = nullptr;
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), nullptr, &delta), KIRINO_OK);
  auto cursor = kirino_broadcast_delta_view(delta)->next_cursor;
  kirino_broadcast_delta_release(delta);
  for (uint8_t version = 1; version < 5; ++version) {
    input.roster(version);
    input.body(version);
  }
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
  auto view = kirino_broadcast_delta_view(delta);
  CHECK(view->resync_required);
  CHECK(view->gap.has_lost_range);
  cursor = view->next_cursor;
  kirino_broadcast_delta_release(delta);
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
  CHECK(kirino_broadcast_delta_view(delta)->resync_required);
  kirino_broadcast_delta_release(delta);
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), nullptr, &delta), KIRINO_OK);
  view = kirino_broadcast_delta_view(delta);
  CHECK(!view->resync_required);
  CHECK_EQ(view->module_count, 1);
  cursor = view->next_cursor;
  kirino_broadcast_delta_release(delta);
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
  CHECK(!kirino_broadcast_delta_view(delta)->resync_required);
  CHECK_EQ(kirino_broadcast_delta_view(delta)->module_count, 0);
  kirino_broadcast_delta_release(delta);
}

static void pending_loss_is_visible_in_delta() {
  AccessInput input;
  input.roster();
  input.body();
  input.b->note_gap(KIRINO_ACQUISITION_REASON_LIMIT);
  KirinoBroadcastDelta *delta = nullptr;
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), nullptr, &delta), KIRINO_OK);
  auto view = kirino_broadcast_delta_view(delta);
  CHECK(view->resync_required);
  CHECK_EQ(view->summary.resources.state, KIRINO_ACQUISITION_STALE);
  CHECK(!(view->gap.reasons & KIRINO_BROADCAST_GAP_REQUEST_CHANGED));
  kirino_broadcast_delta_release(delta);
}

static void rejected_journal_metadata_does_not_retain_uncharged_storage() {
  KirinoBroadcastLimits limits{};
  limits.max_metadata_bytes = 1;
  auto b = collector(&limits);
  b->record_catalog_change();
  CHECK(b->change_loss != 0);
  CHECK(b->changes.capacity() * sizeof(kirino::broadcast::ModuleChangeRecord) <=
        b->budget->retained_bytes());
}

int main() {
  projection_copy_bytes_include_parameter_rows();
  rejected_journal_metadata_does_not_retain_uncharged_storage();
  pending_loss_is_visible_in_delta();
  partial_pmt_notifies_module_invalidation();
  change_history_requires_explicit_resynchronization();
  conflict_invalidates_pending_access();
  {
    AccessInput input;
    input.roster();
    input.body();
    auto key = input.key();
    KirinoModuleMetadataResult result{};
    CHECK_EQ(kirino_broadcast_module_metadata(input.b.get(), &key, &result), KIRINO_OK);
    CHECK_EQ(result.state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
    CHECK(result.metadata);
    auto metadata = result.metadata;
    auto bundle = acquire(input.b.get(), key);
    CHECK_EQ(kirino_module_metadata_view(metadata), kirino_module_bundle_view(bundle.get()));
    auto wire = input.b->carousels.begin()->second.resources.at(7)->module;
    std::weak_ptr<const kirino::broadcast::CompletedModule> weak = wire;
    wire.reset();
    bundle.reset();
    input.a.reset();
    input.b.reset();
    CHECK(weak.expired());
    CHECK_EQ(kirino_module_metadata_view(metadata)->resource_count, 1);
    CHECK_EQ(kirino_module_metadata_view(metadata)->resources[0].byte_count, 3);
    kirino_module_metadata_release(metadata);
  }
  {
    AccessInput input;
    input.roster();
    KirinoBroadcastDelta *delta = nullptr;
    CHECK_EQ(kirino_broadcast_changes(input.b.get(), nullptr, &delta), KIRINO_OK);
    CHECK(delta);
    auto view = kirino_broadcast_delta_view(delta);
    CHECK_EQ(view->module_count, 1);
    CHECK_EQ(view->modules[0].state, KIRINO_BROADCAST_ACCESS_PENDING);
    auto cursor = view->next_cursor;
    kirino_broadcast_delta_release(delta);
    input.body();
    CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
    view = kirino_broadcast_delta_view(delta);
    CHECK(!view->resync_required);
    CHECK_EQ(view->module_count, 1);
    CHECK_EQ(view->modules[0].state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
    cursor = view->next_cursor;
    kirino_broadcast_delta_release(delta);
    CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &delta), KIRINO_OK);
    CHECK_EQ(kirino_broadcast_delta_view(delta)->module_count, 0);
    kirino_broadcast_delta_release(delta);
  }
  roster_change_recovers_wait_quota_before_poll();
  disable_recovers_wait_quota_before_poll();
  wire_completion_retries_without_new_ddb();
  capacity_retry_publishes_without_ingress();
  group_admits_257_resources_once();
  update_acquisition_stress();
  retained_body_survives_epoch_and_owner();
  module_acquisition_is_one_revision();
  wait_and_reservation_release();
  wait_limits_cancel_deadline_and_disable();
  std::cout << "broadcast access passed\n";
}
