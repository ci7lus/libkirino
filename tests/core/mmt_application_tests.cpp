// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "kirino/mmt_application_data.h"
#include "mmt_application_fixture.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>

namespace {
using namespace mmt_application_fixture;
using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Snapshot = std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>;
using Data =
    std::unique_ptr<KirinoMMTApplicationData, decltype(&kirino_mmt_application_data_release)>;
using Page =
    std::unique_ptr<KirinoMMTApplicationPage, decltype(&kirino_mmt_application_page_release)>;
using Resource = std::unique_ptr<KirinoMMTApplicationResource,
                                 decltype(&kirino_mmt_application_resource_release)>;

Data create(KirinoMMTApplicationLimits limits = {}) {
  KirinoMMTApplicationData *out = nullptr;
  CHECK_EQ(kirino_mmt_application_data_create(&limits, &out), KIRINO_OK);
  return {out, kirino_mmt_application_data_release};
}

Page read(Data &data, const KirinoMMTApplicationCursor *cursor = nullptr,
          KirinoStatus expected = KIRINO_OK) {
  KirinoMMTApplicationPage *out = nullptr;
  CHECK_EQ(kirino_mmt_application_data_read(data.get(), cursor, &out), expected);
  CHECK_EQ(out != nullptr, expected == KIRINO_OK);
  return {out, kirino_mmt_application_page_release};
}

const KirinoMMTApplicationPageView &view(const Page &page) {
  return *kirino_mmt_application_page_view(page.get());
}

std::string_view string(KirinoBytesView bytes) {
  return {reinterpret_cast<const char *>(bytes.data), bytes.size};
}

struct Input {
  Analysis analysis{nullptr, kirino_analysis_destroy};
  uint64_t offset = 0;
  KirinoServiceID service{}, other{};

  explicit Input(KirinoAnalysisMode mode = KIRINO_ANALYSIS_CONTINUOUS, size_t input_limit = 0,
                 KirinoSourceIdentity *identity = nullptr) {
    KirinoAnalysisConfig config{};
    config.identity = identity;
    config.transport = KIRINO_TRANSPORT_MMT;
    config.mode = mode;
    config.max_input_bytes = input_limit;
    KirinoAnalysis *out = nullptr;
    CHECK_EQ(kirino_analysis_create(&config, &out), KIRINO_OK);
    analysis.reset(out);
    auto wire = signal(1,
                       mmt_package_fixture::package_list(
                           1, {{service_package, mpt_packet}, {other_package, other_mpt_packet}}),
                       0);
    append(wire, signal(1, mpt(declaration()), mpt_packet));
    append(wire, signal(1, mpt(declaration(ait_packet + 2), 8, other_package), other_mpt_packet));
    feed(std::move(wire));
    KirinoSISnapshot *raw = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(analysis.get(), 0, &raw), KIRINO_OK);
    Snapshot snapshot(raw, kirino_si_snapshot_release);
    const auto &v = *kirino_si_snapshot_view(snapshot.get());
    CHECK_EQ(v.service_count, 2u);
    KirinoAcquisitionSummary summary{};
    CHECK_EQ(kirino_analysis_query(analysis.get(), &summary), KIRINO_OK);
    CHECK_EQ(summary.selection.selected_service.value, 0u);
    for (size_t i = 0; i < v.service_count; ++i) {
      const auto &s = v.services[i];
      const auto package = s.transport.value.mmt.package_id;
      CHECK_EQ(package.size, 2u);
      (package.data[1] == service_package ? service : other) = s.id;
    }
    CHECK(service.value && other.value);
  }

  void feed(Bytes wire, KirinoStatus expected = KIRINO_OK) {
    input_test::pad_tlv(wire);
    CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), wire.size(), offset), expected);
    offset += wire.size();
  }

  void attach(Data &data, KirinoServiceID id = {}) {
    CHECK_EQ(kirino_analysis_set_mmt_application_data(analysis.get(), data.get(),
                                                      id.value ? id : service),
             KIRINO_OK);
  }

  void route(std::optional<uint16_t> dt = {}, uint8_t version = 8, uint8_t resolution = 0,
             uint16_t pid = ait_packet) {
    auto descriptor = declaration(pid, dt);
    descriptor[4] = (descriptor[4] & 0x0f) | (resolution << 4);
    feed(signal(version + 1, mpt(std::move(descriptor), version), mpt_packet));
  }

  void table(uint8_t sequence, uint8_t version, bool broadcast = false, uint8_t control = 1) {
    feed(signal(sequence, ait(application_descriptors(broadcast), version, control), ait_packet));
  }
};

void application_descriptor_visibility_and_status() {
  Input input;
  auto data = create();
  input.attach(data);
  input.route();
  for (uint8_t visibility = 0; visibility != 4; ++visibility) {
    auto descriptors = application_descriptor(0x42, uint8_t(0x81 | (visibility << 5)));
    append(descriptors, selector(3, http_base));
    descriptor(descriptors, 0x802b, bytes(http_path));
    input.feed(signal(10 + visibility, ait(descriptors, visibility), ait_packet));
    const auto page = read(data);
    const auto &app = view(page).baseline.applications[0];
    CHECK_EQ(app.descriptor.state, KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED);
    CHECK_EQ(app.descriptor.visibility, visibility);
    CHECK(app.descriptor.service_bound);
    CHECK(app.descriptor.present_application_priority);
    CHECK_EQ(app.descriptor.application_priority, 255);
    CHECK_EQ(app.descriptor.profile_count, 1u);
    CHECK_EQ(app.entry.kind, KIRINO_MMT_APPLICATION_ENTRY_HTTP);
  }
  for (unsigned kind = 0; kind != 4; ++kind) {
    Bytes descriptors;
    if (kind == 1)
      descriptor(descriptors, 0x8029, {5, 0});
    if (kind == 2) {
      descriptors = application_descriptor();
      append(descriptors, application_descriptor());
    }
    if (kind == 3) {
      descriptors = application_descriptor();
      descriptor(descriptors, 0x803b, {}); // MH-playback application descriptor.
    }
    descriptor(descriptors, 0x802c, {1, 0, 0x40, 0});
    input.feed(signal(20 + kind, ait(descriptors, 10 + kind, 4), ait_packet));
    const auto page = read(data);
    const auto &app = view(page).baseline.applications[0];
    CHECK_EQ(app.control_code, 4);
    CHECK_EQ(app.permission_state, KIRINO_MMT_APPLICATION_PERMISSION_DECLARED);
    CHECK_EQ(app.descriptor.state, kind == 0   ? KIRINO_MMT_APPLICATION_DESCRIPTOR_MISSING
                                   : kind == 3 ? KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED
                                               : KIRINO_MMT_APPLICATION_DESCRIPTOR_INVALID);
    CHECK_EQ(app.recording_support, kind == 3 ? KIRINO_MMT_APPLICATION_RECORDING_UNSUPPORTED
                                              : KIRINO_MMT_APPLICATION_RECORDING_SUPPORTED);
  }
}

void same_feed_orders_control_and_owns_exact_facts() {
  Input input(KIRINO_ANALYSIS_FINITE);
  auto data = create();
  input.attach(data);
  input.route();
  const auto initial = read(data);
  const auto cursor = view(initial).next;
  CHECK_EQ(view(initial).kind, KIRINO_MMT_APPLICATION_BASELINE);
  CHECK(view(initial).baseline.has_route);
  CHECK(!view(initial).baseline.has_ait);
  auto descriptors = application_descriptor();
  append(descriptors, selector(0x0003, http_base));
  descriptor(descriptors, 0x802b, bytes(http_path));
  Bytes permission{1, 0, 0x20, 2};
  string8(permission, "https://app.example.test/bs4k/");
  string8(permission, "https://sub.example.test/");
  permission.insert(permission.end(), {1, 0, 1, 0});
  descriptor(descriptors, 0x802c, permission);
  auto wire = signal(1, ait(descriptors, 31, 1), ait_packet);
  append(wire, signal(2, ait({}, 0, 4), ait_packet));
  append(wire, signal(3, ait(descriptors, 1, 1), ait_packet));
  append(wire, signal(4, ait(descriptors, 1, 1), ait_packet));
  input.feed(std::move(wire));
  const auto page = read(data, &cursor);
  const auto &v = view(page);
  CHECK_EQ(v.kind, KIRINO_MMT_APPLICATION_CHANGES);
  CHECK_EQ(v.change_count, 3u);
  const auto &a = v.changes[0].state;
  const auto &b = v.changes[1].state;
  const auto &c = v.changes[2].state;
  CHECK_EQ(v.changes[0].kind, KIRINO_MMT_APPLICATION_AIT);
  CHECK_EQ(v.changes[1].sequence, v.changes[0].sequence + 1);
  CHECK_EQ(v.changes[2].sequence, v.changes[1].sequence + 1);
  CHECK_EQ(a.application_count, 1u);
  CHECK_EQ(a.applications[0].organization_id, 0x1234u);
  CHECK_EQ(a.applications[0].application_id, 0x01020304u);
  CHECK_EQ(a.applications[0].control_code, 1u);
  CHECK_EQ(b.applications[0].control_code, 4u);
  CHECK_EQ(b.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_NONE);
  CHECK_EQ(c.applications[0].control_code, 1u);
  CHECK_EQ(a.receipt.wire_version, 31u);
  CHECK_EQ(b.receipt.wire_version, 0u);
  CHECK_EQ(c.receipt.wire_version, 1u);
  CHECK(a.receipt.ait_incarnation < b.receipt.ait_incarnation);
  CHECK(b.receipt.ait_incarnation < c.receipt.ait_incarnation);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &a.receipt));
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &b.receipt));
  CHECK(kirino_mmt_application_data_is_current(data.get(), &c.receipt));
  auto forged = c.receipt;
  forged.service.value = input.other.value;
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &forged));
  forged = c.receipt;
  ++forged.wire_version;
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &forged));
  auto foreign = create();
  CHECK(!kirino_mmt_application_data_is_current(foreign.get(), &c.receipt));
  read(foreign, &v.next, KIRINO_INVALID_DATA);
  auto future = v.next;
  ++future.sequence;
  read(data, &future, KIRINO_INVALID_DATA);
  read(data, &v.next, KIRINO_AGAIN);
  CHECK_EQ(kirino_analysis_finish(input.analysis.get()), KIRINO_OK);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &c.receipt));
  CHECK_EQ(view(read(data)).baseline.receipt.ait_incarnation, c.receipt.ait_incarnation);
  input.analysis.reset();
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &c.receipt));
  CHECK_EQ(view(read(data)).status, KIRINO_CANCELLED);
  data.reset();
  CHECK_EQ(c.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_HTTP);
  CHECK_EQ(string(c.applications[0].entry.value.http_url), http_url);
  CHECK_EQ(c.applications[0].descriptor.state, KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED);
  CHECK(c.applications[0].descriptor.present_application_priority);
  CHECK_EQ(c.applications[0].descriptor.profile_count, 1u);
  CHECK_EQ(c.applications[0].descriptor.profiles[0].id, 0x10u);
  CHECK_EQ(c.applications[0].permission_state, KIRINO_MMT_APPLICATION_PERMISSION_DECLARED);
  CHECK_EQ(c.applications[0].permission_count, 2u);
  const auto *rules = c.applications[0].permissions;
  CHECK_EQ(rules[0].bitmap, 0x20u);
  CHECK_EQ(rules[0].managed_url_count, 2u);
  CHECK_EQ(string(rules[0].managed_urls[1]), "https://sub.example.test/");
  CHECK_EQ(rules[1].bitmap, 1u);
  CHECK_EQ(rules[1].managed_url_count, 0u);
}

void small_history_reports_gap_then_atomic_baseline() {
  Input input;
  auto data = create({2, 0});
  input.attach(data);
  input.route();
  const auto start = view(read(data)).next;
  auto wire = signal(1, ait(application_descriptors(), 1), ait_packet);
  append(wire, signal(2, ait({}, 2, 4), ait_packet));
  append(wire, signal(3, ait(application_descriptors(), 3), ait_packet));
  input.feed(std::move(wire));
  auto page = read(data, &start);
  CHECK_EQ(view(page).kind, KIRINO_MMT_APPLICATION_GAP);
  CHECK_EQ(view(page).gap, KIRINO_MMT_APPLICATION_HISTORY_LOST);
  CHECK_EQ(view(page).change_count, 0u);
  auto adjacent = start;
  ++adjacent.sequence;
  CHECK_EQ(view(read(data, &adjacent)).change_count, 2u);
  page = read(data);
  CHECK_EQ(view(page).baseline.receipt.wire_version, 3u);
  read(data, &view(page).next, KIRINO_AGAIN);
}

void dt_and_resolution_changes_keep_ait_authority() {
  Input input;
  auto data = create();
  input.attach(data);
  input.route();
  input.table(1, 1, true);
  const auto pending = read(data);
  CHECK_EQ(view(pending).baseline.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_NONE);
  input.route(dt_packet, 9, 0x0e);
  const auto broadcast = read(data, &view(pending).next);
  CHECK_EQ(view(broadcast).change_count, 1u);
  CHECK_EQ(view(broadcast).changes[0].kind, KIRINO_MMT_APPLICATION_ROUTE);
  const auto &b = view(broadcast).changes[0].state;
  CHECK_EQ(b.route.document_resolution, 0x0eu);
  CHECK(b.route.has_dt_packet && b.route.dt_incarnation);
  CHECK_EQ(b.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_BROADCAST);
  CHECK_EQ(string(b.applications[0].entry.value.broadcast.base_directory), base_directory);
  CHECK_EQ(string(b.applications[0].entry.value.broadcast.initial_path), broadcast_path);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &view(pending).baseline.receipt));
  input.route(other_dt_packet, 10, 1);
  const auto dt_changed = read(data);
  CHECK(view(dt_changed).baseline.route.dt_incarnation > b.route.dt_incarnation);
  input.table(2, 2);
  const auto http = read(data);
  const auto &h = view(http).baseline;
  CHECK_EQ(h.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_HTTP);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &b.receipt));
  input.route(other_dt_packet, 11, 2);
  const auto hint_changed = read(data);
  CHECK_EQ(view(hint_changed).baseline.route.dt_incarnation, h.route.dt_incarnation);
  CHECK_EQ(view(hint_changed).baseline.route.document_resolution, 2u);
  input.route({}, 12, 2);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &h.receipt));
  CHECK_EQ(view(read(data)).baseline.route.dt_incarnation, 0u);
  input.route(dt_packet, 13, 2);
  input.table(3, 3, true);
  CHECK_EQ(view(read(data)).baseline.applications[0].entry.kind,
           KIRINO_MMT_APPLICATION_ENTRY_BROADCAST);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &h.receipt));
}

void withdrawn_route_drops_old_message_and_fragment() {
  Input input;
  auto data = create();
  input.attach(data);
  input.route();
  input.table(1, 1);
  const auto old = read(data);
  const auto old_receipt = view(old).baseline.receipt;
  const auto next = ait(application_descriptors(), 2);
  const size_t split = next.size() / 2;
  input.feed(signal(2, Bytes(next.begin(), next.begin() + split), ait_packet, 1, 1));
  input.feed(signal(10, mpt({}, 9), mpt_packet));
  const auto gone = read(data);
  CHECK(!view(gone).baseline.has_route);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &old_receipt));
  input.table(3, 3);
  read(data, &view(gone).next, KIRINO_AGAIN);
  input.route({}, 10);
  input.feed(signal(3, Bytes(next.begin() + split, next.end()), ait_packet, 1, 3));
  CHECK(!view(read(data)).baseline.has_ait);
  input.table(4, 1);
  CHECK(view(read(data)).baseline.has_ait);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &old_receipt));
  auto invalid = ait(application_descriptors(), 4);
  invalid.back() ^= 1;
  const auto stable = read(data);
  input.feed(signal(5, invalid, ait_packet));
  input.feed(signal(1, ait(application_descriptors(), 4), ait_packet, 2));
  read(data, &view(stable).next, KIRINO_AGAIN);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &view(stable).baseline.receipt));
}

void attachment_scopes_request_and_epoch() {
  KirinoSourceIdentity *raw = nullptr;
  CHECK_EQ(kirino_source_identity_create(&raw), KIRINO_OK);
  const std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      raw, kirino_source_identity_release);
  Input input(KIRINO_ANALYSIS_CONTINUOUS, 0, raw);
  Input shared(KIRINO_ANALYSIS_CONTINUOUS, 0, raw);
  Input foreign;
  auto data = create();
  CHECK_EQ(
      kirino_analysis_set_mmt_application_data(input.analysis.get(), data.get(), foreign.service),
      KIRINO_SOURCE_CHANGED);
  auto unknown = input.service;
  unknown.value = UINT64_MAX;
  CHECK_EQ(kirino_analysis_set_mmt_application_data(input.analysis.get(), data.get(), unknown),
           KIRINO_INVALID_DATA);
  input.attach(data);
  CHECK_EQ(
      kirino_analysis_set_mmt_application_data(shared.analysis.get(), data.get(), shared.service),
      KIRINO_INVALID_DATA);
  input.route();
  input.table(1, 6);
  const auto old = read(data);
  const auto &o = view(old);
  input.attach(data);
  read(data, &o.next, KIRINO_AGAIN);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &o.baseline.receipt));
  input.attach(data, input.other);
  CHECK_EQ(view(read(data, &o.next)).gap, KIRINO_MMT_APPLICATION_REQUEST_CHANGED);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &o.baseline.receipt));
  input.table(2, 7);
  CHECK(!view(read(data)).baseline.has_ait);
  input.feed(signal(2, mpt(declaration(ait_packet + 2), 8, other_package), other_mpt_packet));
  input.feed(signal(1, ait(application_descriptors(), 6), ait_packet + 2));
  auto second = read(data);
  CHECK_EQ(view(second).baseline.receipt.service.value, input.other.value);
  CHECK_EQ(kirino_analysis_begin_epoch(input.analysis.get(), input.offset, nullptr), KIRINO_OK);
  CHECK_EQ(view(read(data, &view(second).next)).gap, KIRINO_MMT_APPLICATION_ACQUISITION_CHANGED);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &view(second).baseline.receipt));
  auto wire = signal(1,
                     mmt_package_fixture::package_list(
                         1, {{service_package, mpt_packet}, {other_package, other_mpt_packet}}),
                     0);
  append(wire, signal(1, mpt(declaration(ait_packet + 2), 8, other_package), other_mpt_packet));
  append(wire, signal(1, ait(application_descriptors(), 6), ait_packet + 2));
  input.feed(std::move(wire));
  const auto current = read(data);
  CHECK_EQ(view(current).baseline.receipt.wire_version, 6u);
  CHECK(view(current).baseline.receipt.ait_incarnation >
        view(second).baseline.receipt.ait_incarnation);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(input.analysis.get(), nullptr, {}), KIRINO_OK);
  CHECK_EQ(view(read(data, &view(current).next)).status, KIRINO_CANCELLED);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &view(current).baseline.receipt));
  shared.attach(data);
  CHECK_EQ(view(read(data)).status, KIRINO_OK);
}

size_t minimum_readable_budget(size_t history) {
  const auto readable = [&](size_t bytes) {
    const KirinoMMTApplicationLimits limits{history, bytes};
    KirinoMMTApplicationData *raw = nullptr;
    auto status = kirino_mmt_application_data_create(&limits, &raw);
    Data data(raw, kirino_mmt_application_data_release);
    if (status == KIRINO_LIMIT)
      return false;
    CHECK_EQ(status, KIRINO_OK);
    KirinoMMTApplicationPage *result = nullptr;
    status = kirino_mmt_application_data_read(data.get(), nullptr, &result);
    Page page(result, kirino_mmt_application_page_release);
    if (status == KIRINO_LIMIT)
      return false;
    CHECK_EQ(status, KIRINO_OK);
    return true;
  };
  size_t low = 1, high = 16 * 1024;
  CHECK(readable(high));
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (readable(middle))
      high = middle;
    else
      low = middle + 1;
  }
  return low;
}

void application_publication_keeps_baseline_readable() {
  constexpr size_t history = 2;
  const auto minimum = minimum_readable_budget(history);
  bool saw_accepted = false, saw_publication_limit = false;
  for (size_t extra = 0; extra <= 1024; extra += 32) {
    Input input;
    auto data = create({history, minimum + extra});
    input.attach(data);
    input.route();
    const auto cursor = view(read(data)).next;
    input.table(1, 1);
    input.table(2, 2);

    auto page = read(data);
    const auto &current = view(page);
    CHECK(current.baseline.has_route);
    if (current.baseline.has_ait) {
      CHECK_EQ(current.status, KIRINO_OK);
      CHECK_EQ(current.baseline.receipt.wire_version, 2u);
      saw_accepted = true;
    } else {
      CHECK_EQ(current.status, KIRINO_LIMIT);
      page.reset();
      const auto gap = read(data, &cursor);
      CHECK_EQ(view(gap).gap, KIRINO_MMT_APPLICATION_PUBLICATION_LOST);
      CHECK_EQ(view(gap).status, KIRINO_LIMIT);
      saw_publication_limit = true;
    }
  }
  CHECK(saw_accepted && saw_publication_limit);
}

void limited_change_pages_resume_in_order() {
  constexpr size_t history = 4;
  Input input;
  auto data = create({history, minimum_readable_budget(history)});
  input.attach(data);
  auto cursor = view(read(data)).next;
  for (uint8_t i = 0; i < history; ++i)
    input.route({}, 8 + i, i);

  size_t seen = 0, pages = 0;
  while (seen < history) {
    const auto page = read(data, &cursor);
    const auto &batch = view(page);
    CHECK_EQ(batch.kind, KIRINO_MMT_APPLICATION_CHANGES);
    CHECK_GT(batch.change_count, 0u);
    CHECK_LE(batch.change_count, history - seen);
    for (size_t i = 0; i < batch.change_count; ++i) {
      const auto &change = batch.changes[i];
      CHECK_EQ(change.kind, KIRINO_MMT_APPLICATION_ROUTE);
      CHECK_EQ(change.sequence, cursor.sequence + i + 1);
      CHECK_EQ(change.state.route.document_resolution, seen);
      ++seen;
    }
    CHECK_EQ(batch.next.sequence, cursor.sequence + batch.change_count);
    cursor = batch.next;
    ++pages;
  }
  CHECK_GT(pages, 1u);
  read(data, &cursor, KIRINO_AGAIN);
}

std::vector<Page> exhaust_page_budget(Data &data) {
  std::vector<Page> held;
  for (size_t i = 0; i < 128; ++i) {
    KirinoMMTApplicationPage *out = nullptr;
    const auto status = kirino_mmt_application_data_read(data.get(), nullptr, &out);
    if (status == KIRINO_LIMIT) {
      CHECK(!out);
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(out, kirino_mmt_application_page_release);
  }
  CHECK(!held.empty() && held.size() < 128);
  return held;
}

void held_pages_cap_retention_without_stopping_analysis() {
  Input input;
  auto data = create({2, 4096});
  input.attach(data);
  input.route();
  input.table(1, 1);
  const auto initial = read(data);
  const auto old_receipt = view(initial).baseline.receipt;
  auto held = exhaust_page_budget(data);
  input.table(2, 2);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &old_receipt));
  CHECK_EQ(string(view(held.front()).baseline.applications[0].entry.value.http_url), http_url);
  held.clear();
  const auto lost = read(data, &view(initial).next);
  CHECK_EQ(view(lost).kind, KIRINO_MMT_APPLICATION_GAP);
  CHECK_EQ(view(lost).status, KIRINO_LIMIT);
  CHECK(!view(read(data)).baseline.has_ait);
  input.table(3, 2);
  const auto recovered = read(data);
  CHECK(view(recovered).baseline.has_ait);
  CHECK_EQ(view(recovered).baseline.receipt.wire_version, 2u);
  input.table(4, 2);
  read(data, &view(recovered).next, KIRINO_AGAIN);
  KirinoAcquisitionSummary summary{};
  CHECK_EQ(kirino_analysis_query(input.analysis.get(), &summary), KIRINO_OK);
  CHECK_EQ(summary.inventory.state, KIRINO_ACQUISITION_AVAILABLE);
}

void wire_version_wrap_recovers_after_publication_loss() {
  Input input;
  auto data = create({2, 4096});
  input.attach(data);
  input.route();
  input.table(1, 1);
  const auto old = read(data);
  auto held = exhaust_page_budget(data);

  for (uint8_t sequence = 2; sequence <= 32; ++sequence)
    input.table(sequence, sequence & 31);
  held.clear();
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &view(old).baseline.receipt));
  const auto lost = read(data, &view(old).next);
  CHECK_EQ(view(lost).gap, KIRINO_MMT_APPLICATION_PUBLICATION_LOST);
  CHECK_EQ(view(lost).status, KIRINO_LIMIT);

  input.table(33, 1, false, 4);
  const auto recovered = read(data);
  const auto &state = view(recovered).baseline;
  CHECK(state.has_ait);
  CHECK_EQ(state.receipt.wire_version, 1u);
  CHECK_EQ(state.application_count, 1u);
  CHECK_EQ(state.applications[0].control_code, 4u);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &state.receipt));
}

void analysis_input_failure_clears_application_authority() {
  constexpr size_t limit = 8192;
  Input input(KIRINO_ANALYSIS_FINITE, limit);
  auto data = create();
  input.attach(data);
  input.route();
  input.table(1, 1);
  const auto accepted = read(data);
  const auto &old = view(accepted);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &old.baseline.receipt));

  input.feed(mmt_fixture::tlv(0xff, Bytes(limit, 0xff)), KIRINO_LIMIT);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &old.baseline.receipt));
  const auto lost = read(data, &old.next);
  CHECK_EQ(view(lost).gap, KIRINO_MMT_APPLICATION_PUBLICATION_LOST);
  CHECK_EQ(view(lost).status, KIRINO_LIMIT);
  const auto now = read(data);
  CHECK(!view(now).baseline.has_route);
  CHECK(!view(now).baseline.has_ait);
  CHECK_EQ(view(now).status, KIRINO_LIMIT);
  CHECK_EQ(string(old.baseline.applications[0].entry.value.http_url), http_url);
}

void concurrent_reader_observes_owned_pages_during_feed() {
  Input input;
  auto data = create();
  input.attach(data);
  input.route();
  input.table(1, 1);
  std::promise<void> started;
  const auto ready = started.get_future();
  auto reader = std::async(std::launch::async, [&] {
    started.set_value();
    for (size_t i = 0; i < 256; ++i) {
      const auto page = read(data);
      const auto &state = view(page).baseline;
      CHECK(state.has_ait && state.application_count == 1);
      CHECK_EQ(string(state.applications[0].entry.value.http_url), http_url);
      (void)kirino_mmt_application_data_is_current(data.get(), &state.receipt);
    }
  });
  ready.wait();
  for (uint8_t i = 2; i <= 32; ++i)
    input.table(i, i & 31);
  reader.get();
  CHECK_EQ(view(read(data)).baseline.receipt.wire_version, 0u);
}

template <class Ready> auto await_resource_update(Ready ready) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto result = ready();
  while (!result && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    result = ready();
  }
  CHECK(result);
  return result;
}

Resource lookup(Data &data, const KirinoMMTApplicationResourceScope &scope, std::string_view path,
                KirinoMMTApplicationResourceStatus *status = nullptr) {
  KirinoMMTApplicationResourceResult out{};
  CHECK_EQ(kirino_mmt_application_data_resource(data.get(), &scope,
                                                reinterpret_cast<const uint8_t *>(path.data()),
                                                path.size(), &out),
           KIRINO_OK);
  CHECK_EQ(out.resource != nullptr, out.status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  if (status)
    *status = out.status;
  return {out.resource, kirino_mmt_application_resource_release};
}

Page await_directory(Data &data, size_t count = 1) {
  return await_resource_update([&]() -> Page {
    auto page = read(data);
    if (view(page).baseline.directory_count != count)
      page.reset();
    return page;
  });
}

void attach_type1(Input &input, Data &data) {
  input.attach(data);
  input.feed(signal(2,
                    mpt(declaration(ait_packet, dt_packet), 9, service_package,
                        {{data_packet, data_tag}, {other_asset_packet, other_asset_tag}}),
                    mpt_packet));
  input.table(1, 1, true);
}

void type1_resources_are_owned_and_retire_with_the_route() {
  Input input;
  auto data = create();
  attach_type1(input, data);
  input.feed(signal(1, ddmt(), dt_packet));
  CHECK_EQ(view(read(data)).baseline.directory_count, 0u);

  Bytes wire;
  append_resources(wire, data_packet, data_tag, dt_packet, 2, html);
  append_resources(wire, other_asset_packet, other_asset_tag, dt_packet, 3, "other asset", 4);
  input.feed(std::move(wire));
  const auto directory = await_directory(data);
  const auto &state = view(directory).baseline;
  CHECK_EQ(state.directory_count, 1u);
  CHECK_EQ(string(state.directories[0].base_directory), base_directory);
  const auto scope = state.directories[0].scope;
  const auto page = await_resource_update([&] { return lookup(data, scope, "ui/INDEX.HTML"); });
  const auto style = await_resource_update([&] { return lookup(data, scope, "ui/theme.css"); });
  const auto &html_view = *kirino_mmt_application_resource_view(page.get());
  CHECK_EQ(string(html_view.body), html);
  CHECK_EQ(string(html_view.content_type), "text/html");
  const auto &css_view = *kirino_mmt_application_resource_view(style.get());
  CHECK_EQ(string(css_view.body), css);
  CHECK_EQ(string(css_view.content_type), "text/css");
  CHECK(kirino_mmt_application_data_is_resource_current(data.get(), &html_view.receipt));
  KirinoMMTApplicationResourceStatus status{};
  CHECK(!lookup(data, scope, "ui/missing.css", &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_ABSENT);

  input.route({}, 10);
  input.table(2, 2);
  CHECK(!lookup(data, scope, broadcast_path, &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  CHECK(!kirino_mmt_application_data_is_resource_current(data.get(), &html_view.receipt));
  CHECK_EQ(string(html_view.body), html);
  CHECK_EQ(view(read(data)).baseline.applications[0].entry.kind, KIRINO_MMT_APPLICATION_ENTRY_HTTP);
}

void directory_sections_must_be_complete_in_one_session() {
  Input input;
  auto data = create();
  attach_type1(input, data);
  input.feed(signal(1, ddmt(), dt_packet));
  input.feed(signal(2, damt(data_tag, 3, 1000), dt_packet));
  const auto old = await_directory(data);
  const auto scope = view(old).baseline.directories[0].scope;
  auto corrupt = ddmt(4, 2, 0, 1);
  corrupt.back() ^= 1;
  input.feed(signal(3, corrupt, dt_packet));
  CHECK_EQ(view(read(data)).baseline.directories[0].scope.directory_incarnation,
           scope.directory_incarnation);

  input.feed(signal(4, ddmt(4, 2, 0, 1), dt_packet));
  input.feed(signal(5, damt(data_tag, 3, 1000, 3, 1), dt_packet));
  input.feed(signal(6, ddmt(4, 2, 1, 1, "help/", 2), dt_packet));
  CHECK_EQ(view(read(data)).baseline.directory_count, 0u);
  KirinoMMTApplicationResourceStatus status{};
  CHECK(!lookup(data, scope, broadcast_path, &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  input.feed(signal(7, damt(data_tag, 3, 1000, 4, 2), dt_packet));
  const auto current = await_directory(data, 2);
  const auto &state = view(current).baseline;
  CHECK_EQ(string(state.directories[0].base_directory), base_directory);
  CHECK_EQ(string(state.directories[1].base_directory), "help/");
  CHECK(state.directories[0].scope.directory_incarnation > scope.directory_incarnation);
  CHECK(!lookup(data, state.directories[0].scope, broadcast_path, &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
}

void resource_fragments_cannot_cross_directory_replacement() {
  Input input;
  auto data = create();
  attach_type1(input, data);
  const auto index = resource_index(html);
  input.feed(signal(1, ddmt(), dt_packet));
  input.feed(signal(2, damt(data_tag, 3, index.size() + html.size() + css.size()), dt_packet));
  const auto old = await_directory(data);
  const auto split = html.size() / 2;
  input.feed(data_unit(data_packet, 1, 3, 1, bytes(html.substr(0, split)), 1));
  input.feed(signal(3, ddmt(4), dt_packet));
  const auto new_directory = await_directory(data);
  const auto scope = view(new_directory).baseline.directories[0].scope;
  CHECK(scope.directory_incarnation >
        view(old).baseline.directories[0].scope.directory_incarnation);
  input.feed(data_unit(data_packet, 2, 3, 1, bytes(html.substr(split)), 3));
  input.feed(data_unit(data_packet, 3, 3, 0, index));
  input.feed(data_unit(data_packet, 4, 3, 2, bytes(css)));
  const auto style = await_resource_update([&] { return lookup(data, scope, "ui/theme.css"); });
  CHECK_EQ(string(kirino_mmt_application_resource_view(style.get())->body), css);
  KirinoMMTApplicationResourceStatus status{};
  CHECK(!lookup(data, scope, broadcast_path, &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  input.feed(data_unit(data_packet, 5, 3, 1, bytes(html)));
  const auto page = await_resource_update([&] { return lookup(data, scope, broadcast_path); });
  CHECK_EQ(string(kirino_mmt_application_resource_view(page.get())->body), html);
}

void retained_body_pressure_recovers_without_losing_ait() {
  Input input;
  auto data = create({0, 0, 4000});
  attach_type1(input, data);
  input.feed(signal(1, ddmt(), dt_packet));
  const std::string first(3000, 'a'), replacement(3000, 'b');
  Bytes first_wire;
  append_resources(first_wire, data_packet, data_tag, dt_packet, 2, first);
  input.feed(std::move(first_wire));
  const auto old = await_directory(data);
  const auto &state = view(old).baseline;
  const auto old_scope = state.directories[0].scope;
  auto owned = await_resource_update([&] { return lookup(data, old_scope, broadcast_path); });
  const auto old_receipt = kirino_mmt_application_resource_view(owned.get())->receipt;

  Bytes next_wire;
  append_resources(next_wire, data_packet, data_tag, dt_packet, 3, replacement, 4, 4, 4);
  input.feed(std::move(next_wire));
  const auto current = await_directory(data);
  const auto scope = view(current).baseline.directories[0].scope;
  await_resource_update([&] {
    KirinoMMTApplicationResourceStatus status{};
    CHECK(!lookup(data, scope, broadcast_path, &status));
    return status == KIRINO_MMT_APPLICATION_RESOURCE_LIMITED;
  });
  CHECK(!kirino_mmt_application_data_is_resource_current(data.get(), &old_receipt));
  CHECK_EQ(string(kirino_mmt_application_resource_view(owned.get())->body), first);
  CHECK(kirino_mmt_application_data_is_current(data.get(), &state.receipt));
  owned.reset();
  input.feed(data_unit(data_packet, 7, 4, 1, bytes(replacement)));
  const auto latest = await_resource_update([&] { return lookup(data, scope, broadcast_path); });
  const auto &latest_view = *kirino_mmt_application_resource_view(latest.get());
  CHECK_EQ(string(latest_view.body), replacement);
  CHECK(kirino_mmt_application_data_is_resource_current(data.get(), &latest_view.receipt));

  input.feed(signal(2,
                    mpt(declaration(ait_packet + 2, other_dt_packet), 9, other_package,
                        {{data_packet, other_package_tag}}),
                    other_mpt_packet));
  CHECK(!kirino_mmt_application_data_is_resource_current(data.get(), &latest_view.receipt));
  CHECK(kirino_mmt_application_data_is_current(data.get(), &state.receipt));
  CHECK_EQ(string(latest_view.body), replacement);
}
} // namespace

int main() {
  try {
    application_descriptor_visibility_and_status();
    wire_version_wrap_recovers_after_publication_loss();
    same_feed_orders_control_and_owns_exact_facts();
    small_history_reports_gap_then_atomic_baseline();
    dt_and_resolution_changes_keep_ait_authority();
    withdrawn_route_drops_old_message_and_fragment();
    attachment_scopes_request_and_epoch();
    application_publication_keeps_baseline_readable();
    limited_change_pages_resume_in_order();
    held_pages_cap_retention_without_stopping_analysis();
    analysis_input_failure_clears_application_authority();
    concurrent_reader_observes_owned_pages_during_feed();
    type1_resources_are_owned_and_retire_with_the_route();
    directory_sections_must_be_complete_in_one_session();
    resource_fragments_cannot_cross_directory_replacement();
    retained_body_pressure_recovers_without_losing_ait();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
