// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "kirino/mmt_application_data.h"
#include "mmt_application_fixture.hpp"
#include <future>
#include <iostream>
#include <memory>
#include <string_view>

namespace {
using namespace mmt_application_fixture;
using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Snapshot = std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>;
using Data =
    std::unique_ptr<KirinoMMTApplicationData, decltype(&kirino_mmt_application_data_release)>;
using Page =
    std::unique_ptr<KirinoMMTApplicationPage, decltype(&kirino_mmt_application_page_release)>;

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
  CHECK(c.applications[0].has_present_application_priority);
  CHECK(c.applications[0].present_application_priority);
  CHECK_EQ(c.applications[0].profile_count, 1u);
  CHECK_EQ(c.applications[0].profiles[0].id, 0x10u);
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
} // namespace

int main() {
  try {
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
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
