// SPDX-License-Identifier: MPL-2.0
#include "kirino/mmt_application_presentation.h"
#include "mmt_application_input.hpp"
#include "mmt_clock_fixture.hpp"
#include <iostream>

namespace {
using namespace mmt_application_test;
using ApplicationSnapshot = std::unique_ptr<KirinoMMTApplicationSnapshot,
                                            decltype(&kirino_mmt_application_snapshot_release)>;

ApplicationSnapshot snapshot(Data &data) {
  KirinoMMTApplicationSnapshot *out = nullptr;
  CHECK_EQ(kirino_mmt_application_data_snapshot(data.get(), &out), KIRINO_OK);
  return {out, kirino_mmt_application_snapshot_release};
}

Resource lookup_snapshot(ApplicationSnapshot &snapshot,
                         const KirinoMMTApplicationResourceScope &scope, std::string_view path) {
  KirinoMMTApplicationResourceResult out{};
  CHECK_EQ(kirino_mmt_application_snapshot_resource(snapshot.get(), &scope,
                                                    reinterpret_cast<const uint8_t *>(path.data()),
                                                    path.size(), &out),
           KIRINO_OK);
  return {out.resource, kirino_mmt_application_resource_release};
}

void historical_directory_owns_exact_files() {
  Input input;
  auto data = create();
  attach_type1(input, data);
  auto initial = snapshot(data);
  Bytes first = signal(1, ddmt(), dt_packet);
  append_resources(first, data_packet, data_tag, dt_packet, 2, html);
  input.feed(std::move(first));
  const auto a = await_directory(data);
  const auto a_scope = view(a).baseline.directories[0].scope;
  auto a_snapshot = snapshot(data);
  const auto a_body =
      await_resource_update([&] { return lookup_snapshot(a_snapshot, a_scope, broadcast_path); });
  const auto style =
      await_resource_update([&] { return lookup_snapshot(a_snapshot, a_scope, "ui/theme.css"); });
  const std::string replacement = "future page";
  Bytes next;
  append_resources(next, data_packet, data_tag, dt_packet, 3, replacement, 4, 4, 4);
  input.feed(std::move(next));
  Page b{nullptr, kirino_mmt_application_page_release};
  b = await_resource_update([&]() -> Page {
    auto p = await_directory(data);
    if (view(p).baseline.directories[0].scope.directory_incarnation ==
        a_scope.directory_incarnation)
      p.reset();
    return p;
  });
  auto b_snapshot = snapshot(data);
  const auto b_scope = view(b).baseline.directories[0].scope;
  const auto b_body =
      await_resource_update([&] { return lookup_snapshot(b_snapshot, b_scope, broadcast_path); });
  const auto old_again = lookup_snapshot(b_snapshot, a_scope, broadcast_path);
  CHECK(old_again);
  CHECK_EQ(string(kirino_mmt_application_resource_view(old_again.get())->body), html);
  CHECK_EQ(string(kirino_mmt_application_resource_view(b_body.get())->body), replacement);
  CHECK_EQ(string(kirino_mmt_application_resource_view(style.get())->body), css);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(input.analysis.get(), nullptr, {}), KIRINO_OK);
  data.reset();
  const auto detached = lookup_snapshot(a_snapshot, a_scope, broadcast_path);
  CHECK_EQ(string(kirino_mmt_application_resource_view(detached.get())->body), html);
}

void resource_snapshot_budget_and_detach() {
  Input input;
  auto data = create({2, 16 * 1024, 4096});
  attach_type1(input, data);
  auto initial = snapshot(data);
  const std::string first(3000, 'a'), replacement(3000, 'b');
  Bytes wire = signal(1, ddmt(), dt_packet);
  append_resources(wire, data_packet, data_tag, dt_packet, 2, first);
  input.feed(std::move(wire));
  const auto a = await_directory(data);
  const auto a_scope = view(a).baseline.directories[0].scope;
  auto old = snapshot(data);
  await_resource_update([&] { return lookup_snapshot(old, a_scope, broadcast_path); }).reset();
  wire.clear();
  append_resources(wire, data_packet, data_tag, dt_packet, 3, replacement, 4, 4, 4);
  input.feed(std::move(wire));
  auto b = await_resource_update([&]() -> Page {
    auto p = await_directory(data);
    if (view(p).baseline.directories[0].scope.directory_incarnation ==
        a_scope.directory_incarnation)
      p.reset();
    return p;
  });
  const auto b_scope = view(b).baseline.directories[0].scope;
  await_resource_update([&] {
    KirinoMMTApplicationResourceStatus status{};
    CHECK(!lookup(data, b_scope, broadcast_path, &status));
    return status == KIRINO_MMT_APPLICATION_RESOURCE_LIMITED;
  });
  old.reset();
  initial.reset();
  input.feed(data_unit(data_packet, 7, 4, 1, bytes(replacement)));
  const auto body = await_resource_update([&] { return lookup(data, b_scope, broadcast_path); });
  CHECK_EQ(string(kirino_mmt_application_resource_view(body.get())->body), replacement);
  std::vector<ApplicationSnapshot> held;
  for (size_t i = 0; i < 64; ++i) {
    KirinoMMTApplicationSnapshot *out = nullptr;
    const auto status = kirino_mmt_application_data_snapshot(data.get(), &out);
    if (status == KIRINO_LIMIT) {
      CHECK(!out);
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(out, kirino_mmt_application_snapshot_release);
  }
  CHECK(!held.empty());
  CHECK(held.size() < 64);
  held.clear();
  CHECK(snapshot(data));
}

void projection_uses_presented_mpu_and_conservative_time(
    uint64_t anchor = mmt_clock_fixture::anchor_seconds, uint8_t reference_scale = 3,
    uint8_t reference_leap = 0, bool history_overflow = false) {
  namespace f = mmt_clock_fixture;
  f::Harness h;
  auto app_mpt = [&](uint8_t version, uint32_t mpu = 1) {
    auto m =
        f::audio_mpt(((anchor + mpu - 1) << 32) | 0x80000000, 60000, version, mpu, 0x110, 3, 1);
    const auto program = event_declaration();
    m[16] = uint8_t(program.size() >> 8);
    m[17] = uint8_t(program.size());
    m.insert(m.begin() + 18, program.begin(), program.end());
    mmt_package_fixture::lengths(m);
    return m;
  };
  h.feed(f::headers((anchor << 32) | 0x80000000));
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(h.raw.get(), 0, &si), KIRINO_OK);
  const auto service = kirino_si_snapshot_view(si)->services[0].id;
  kirino_si_snapshot_release(si);
  auto data = create();
  CHECK_EQ(kirino_analysis_set_mmt_application_data(h.raw.get(), data.get(), service), KIRINO_OK);
  h.feed(f::signal(app_mpt(9), mpt_packet, 90));
  h.feed(f::ntp(anchor << 32));
  h.feed(f::signal(ait(application_descriptors(false), 1), ait_packet, 1));
  h.feed(f::signal(mmt_package_fixture::pa(mmt_fixture::layout_configuration_table()), mpt_packet,
                   91));
  h.feed(f::signal(event_message(0, 2, (uint64_t(10) << 32) | 0x40000000), event_packet, 1));
  h.feed(f::signal(event_message(1, 2, (uint64_t(10) << 32) | 0xc0000000), event_packet, 2));
  h.feed(f::signal(npt_reference(0, 3, anchor << 32), reference_packet, 1));
  if (reference_scale != 3 || reference_leap)
    h.feed(f::signal(npt_reference(1, reference_scale, anchor << 32, reference_leap),
                     reference_packet, 2));
  h.feed(f::ntp((anchor << 32) | 0x10000000));
  if (history_overflow) {
    for (unsigned i = 0; i < 65; ++i) {
      const uint8_t version = uint8_t((i + 2) & 31);
      const auto fraction = version & 1 ? 0xc0000000u : 0x40000000u;
      h.feed(f::signal(event_message(version, 2, (uint64_t(10) << 32) | fraction), event_packet,
                       100 + i));
    }
    h.feed(f::ntp((anchor << 32) | 0x20000000));
  }
  h.feed(f::media());
  auto sample = h.next();
  auto proof = h.bind(*sample);
  CHECK(proof);
  h.feed(f::signal(ait(application_descriptors(false), 2, 4), ait_packet, 2));
  auto future_layout = mmt_fixture::layout_configuration_table();
  future_layout[1] = 8;
  future_layout.back() = 0xff;
  h.feed(f::signal(mmt_package_fixture::pa(future_layout), mpt_packet, 92));
  h.feed(f::ntp((anchor << 32) | 0xf0000000));
  auto app = snapshot(data);
  KirinoClockPublication *raw_clock = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(h.raw.get(), &raw_clock), KIRINO_OK);
  std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> clock(
      raw_clock, kirino_clock_publication_release);
  KirinoMMTApplicationProjection *out = nullptr;
  auto stamp = kirino::timing::evidence_stamp(proof);
  CHECK_EQ(kirino_mmt_application_project(app.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  const auto *view = kirino_mmt_application_projection_view(out);
  CHECK_EQ(view->state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(view->application.receipt.wire_version, 1);
  CHECK_EQ(view->application.applications[0].control_code, 1);
  CHECK_EQ(view->layout_state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(view->device->layout_number, 2);
  CHECK_EQ(view->region->region_number, 1);
  CHECK_EQ(view->application.layout->background_color_rgb, 0x123456u);
  size_t events = 0;
  for (const auto &entry : std::span(view->changes, view->change_count)) {
    if (!entry.change.event)
      continue;
    ++events;
    KirinoMMTApplicationEventTimingView timing{};
    CHECK_EQ(
        kirino_mmt_application_event_timing(out, &entry.change.event->receipt, true, 40, &timing),
        KIRINO_OK);
    CHECK_EQ(timing.state, KIRINO_PROJECTION_UNKNOWN);
    CHECK_EQ(
        kirino_mmt_application_event_timing(out, &entry.change.event->receipt, true, 41, &timing),
        KIRINO_OK);
    if (reference_scale != 3)
      CHECK_EQ(timing.support_status, KIRINO_UNSUPPORTED);
    else if (reference_leap)
      CHECK_EQ(timing.state, KIRINO_PROJECTION_UNKNOWN);
    else {
      CHECK_EQ(timing.state, KIRINO_PROJECTION_KNOWN);
      CHECK_EQ(timing.due, (entry.change.event->message_version & 1) == 0);
    }
  }
  KirinoMMTApplicationEventTimingView queued{};
  CHECK_EQ(kirino_mmt_application_npt_time(out, 41, (uint64_t(10) << 32) | 0x40000000, &queued),
           KIRINO_OK);
  if (reference_scale != 3)
    CHECK_EQ(queued.support_status, KIRINO_UNSUPPORTED);
  else if (reference_leap)
    CHECK_EQ(queued.state, KIRINO_PROJECTION_UNKNOWN);
  else {
    CHECK_EQ(queued.state, KIRINO_PROJECTION_KNOWN);
    CHECK(queued.due);
  }
  CHECK_EQ(events, history_overflow ? 62u : 2u);
  kirino_mmt_application_projection_release(out);
  h.feed(f::signal(app_mpt(10, 2), mpt_packet, 93));
  h.feed(f::signal(ait(application_descriptors(false), 3), ait_packet, 3));
  h.feed(f::media(2, true, 2));
  auto later = h.next();
  auto later_proof = h.bind(*later);
  CHECK(later_proof);
  KirinoClockPublication *later_clock = nullptr;
  CHECK_EQ(kirino_analysis_clock_publication(h.raw.get(), &later_clock), KIRINO_OK);
  CHECK_EQ(kirino_mmt_application_project(app.get(), later_clock, service,
                                          kirino::timing::evidence_stamp(later_proof), &out),
           KIRINO_OK);
  CHECK_EQ(kirino_mmt_application_projection_view(out)->state, KIRINO_PROJECTION_UNKNOWN);
  CHECK_EQ(kirino_mmt_application_projection_view(out)->reason, KIRINO_PROJECTION_OUTSIDE_COVERAGE);
  kirino_mmt_application_projection_release(out);
  kirino_clock_publication_release(later_clock);
  stamp.native_epoch += 1;
  CHECK_EQ(kirino_mmt_application_project(app.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_mmt_application_projection_view(out)->state, KIRINO_PROJECTION_STALE);
  kirino_mmt_application_projection_release(out);
  stamp = kirino::timing::evidence_stamp(proof);
  auto missing = std::make_shared<kirino::timing::MMTClockHistory>();
  missing->points = clock->mmt_history->points;
  if (!history_overflow) {
    missing->ntp.push_back(clock->mmt_history->ntp[1]);
    clock->mmt_history = missing;
    CHECK_EQ(kirino_mmt_application_project(app.get(), clock.get(), service, stamp, &out),
             KIRINO_OK);
    CHECK_EQ(kirino_mmt_application_projection_view(out)->state, KIRINO_PROJECTION_KNOWN);
    kirino_mmt_application_projection_release(out);
    missing->ntp.clear();
  }
  clock->mmt_history = missing;
  CHECK_EQ(kirino_mmt_application_project(app.get(), clock.get(), service, stamp, &out), KIRINO_OK);
  CHECK_EQ(kirino_mmt_application_projection_view(out)->state, KIRINO_PROJECTION_UNKNOWN);
  CHECK_EQ(kirino_mmt_application_projection_view(out)->reason, KIRINO_PROJECTION_NO_UTC);
  kirino_mmt_application_projection_release(out);
}
} // namespace

int main() {
  try {
    historical_directory_owns_exact_files();
    resource_snapshot_budget_and_detach();
    projection_uses_presented_mpu_and_conservative_time();
    projection_uses_presented_mpu_and_conservative_time(0); // NTP era boundary in 2036.
    projection_uses_presented_mpu_and_conservative_time(mmt_clock_fixture::anchor_seconds, 1);
    projection_uses_presented_mpu_and_conservative_time(mmt_clock_fixture::anchor_seconds, 3, 1);
    projection_uses_presented_mpu_and_conservative_time(mmt_clock_fixture::anchor_seconds, 3, 0,
                                                        true);
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
