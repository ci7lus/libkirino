// SPDX-License-Identifier: MPL-2.0
#include "kirino/mmt_application_presentation.h"
#include "mmt_application_input.hpp"
#include "mmt_clock_fixture.hpp"
#include <iostream>

namespace {
using namespace mmt_application_test;
using ApplicationSnapshot = std::unique_ptr<KirinoMMTApplicationSnapshot,
                                            decltype(&kirino_mmt_application_snapshot_release)>;

ApplicationSnapshot snapshot(Data &data,
                             std::source_location caller = std::source_location::current()) {
  KirinoMMTApplicationSnapshot *out = nullptr;
  const auto status = kirino_mmt_application_data_snapshot(data.get(), &out);
  if (status != KIRINO_OK)
    throw std::runtime_error(std::string(caller.file_name()) + ":" + std::to_string(caller.line()) +
                             ": snapshot status " + std::to_string(status));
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
  auto data = create({2, 32 * 1024, 4096});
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

void publication_loss_recovers_only_the_accepted_wire_ait() {
  Input input;
  auto data = create({2, 32 * 1024, 4096});
  input.attach(data);
  input.route({}, 9);
  input.table(1, 1);
  CHECK(view(read(data)).baseline.has_ait);
  const auto receipt = view(read(data)).baseline.receipt;
  std::vector<ApplicationSnapshot> held;
  for (;;) {
    KirinoMMTApplicationSnapshot *out = nullptr;
    const auto status = kirino_mmt_application_data_snapshot(data.get(), &out);
    if (status == KIRINO_LIMIT)
      break;
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(out, kirino_mmt_application_snapshot_release);
  }
  std::vector<Page> pages;
  for (;;) {
    KirinoMMTApplicationPage *out = nullptr;
    const auto status = kirino_mmt_application_data_read(data.get(), nullptr, &out);
    if (status == KIRINO_LIMIT)
      break;
    CHECK_EQ(status, KIRINO_OK);
    pages.emplace_back(out, kirino_mmt_application_page_release);
  }
  input.feed(
      signal(2, mmt_package_fixture::pa(mmt_fixture::layout_configuration_table()), mpt_packet));
  pages.clear();
  held.clear();
  const auto lost = read(data);
  CHECK_EQ(view(lost).status, KIRINO_LIMIT);
  CHECK(!view(lost).baseline.has_ait);
  CHECK(!kirino_mmt_application_data_is_current(data.get(), &receipt));
  input.table(3, 1, false, 4); // Same version with conflicting permissions/control.
  CHECK(!view(read(data)).baseline.has_ait);
  input.table(4, 1);
  const auto restored = read(data);
  CHECK(view(restored).baseline.has_ait);
  CHECK_EQ(view(restored).baseline.applications[0].control_code, 1);
  CHECK(view(restored).baseline.receipt.ait_incarnation > receipt.ait_incarnation);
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

void received_ait_keeps_its_activation_when_ntp_history_moves_ahead() {
  namespace f = mmt_clock_fixture;
  const auto anchor = f::anchor_seconds;
  f::Harness h;
  h.feed(f::headers((anchor << 32) | 0x80000000));
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(h.raw.get(), 0, &si), KIRINO_OK);
  const auto service = kirino_si_snapshot_view(si)->services[0].id;
  kirino_si_snapshot_release(si);
  auto data = create();
  CHECK_EQ(kirino_analysis_set_mmt_application_data(h.raw.get(), data.get(), service), KIRINO_OK);
  auto mpt = f::audio_mpt((anchor << 32) | 0x80000000, 60000, 9);
  const auto declaration = event_declaration();
  mpt[16] = uint8_t(declaration.size() >> 8);
  mpt[17] = uint8_t(declaration.size());
  mpt.insert(mpt.begin() + 18, declaration.begin(), declaration.end());
  mmt_package_fixture::lengths(mpt);
  h.feed(f::signal(mpt, mpt_packet, 90));
  h.feed(f::ntp(anchor << 32));
  h.feed(f::signal(ait(application_descriptors(false), 1), ait_packet, 1));
  h.feed(f::ntp((anchor << 32) | 0x10000000));
  h.feed(f::media());
  const auto sample = h.next();
  const auto proof = h.bind(*sample);
  CHECK(proof);
  const auto project = [&] {
    auto app = snapshot(data);
    KirinoClockPublication *clock = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(h.raw.get(), &clock), KIRINO_OK);
    KirinoMMTApplicationProjection *out = nullptr;
    CHECK_EQ(kirino_mmt_application_project(app.get(), clock, service,
                                            kirino::timing::evidence_stamp(proof), &out),
             KIRINO_OK);
    const auto result = *kirino_mmt_application_projection_view(out);
    const auto version = result.application.receipt.wire_version;
    kirino_mmt_application_projection_release(out);
    kirino_clock_publication_release(clock);
    return std::pair(result.state, version);
  };
  CHECK_EQ(project().first, KIRINO_PROJECTION_KNOWN);
  // Keep displaying this owned MPU while reception runs ahead by more than
  // the 64-anchor window. The original AIT/UTC bound was already qualified.
  for (unsigned i = 0; i != 80; ++i)
    h.feed(f::ntp((anchor << 32) + 0xa0000000 + uint64_t(i) * 0x02000000));
  const auto result = project();
  CHECK_EQ(result.first, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(result.second, 1);
}

namespace {
struct ApplicationProjectionInput : mmt_clock_fixture::Harness {
  using Projection = std::unique_ptr<KirinoMMTApplicationProjection,
                                     decltype(&kirino_mmt_application_projection_release)>;
  Data data = create();
  KirinoServiceID service{};
  uint32_t media_sequence = 0;

  ApplicationProjectionInput() {
    namespace f = mmt_clock_fixture;
    feed(f::headers((f::anchor_seconds << 32) | 0x80000000));
    KirinoSISnapshot *si = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(raw.get(), 0, &si), KIRINO_OK);
    service = kirino_si_snapshot_view(si)->services[0].id;
    kirino_si_snapshot_release(si);
    CHECK_EQ(kirino_analysis_set_mmt_application_data(raw.get(), data.get(), service), KIRINO_OK);
    ntp(0);
    mpt(1);
    ntp(0x08000000);
  }

  void ntp(uint32_t fraction, uint8_t control = 0x25) {
    feed(mmt_clock_fixture::ntp((mmt_clock_fixture::anchor_seconds << 32) | fraction, control));
  }

  void mpt(uint32_t mpu, uint8_t resolution = 0, uint8_t version = 9) {
    namespace f = mmt_clock_fixture;
    auto message =
        f::audio_mpt(((f::anchor_seconds + mpu - 1) << 32) | 0x80000000, 60000, version, mpu);
    auto declaration = event_declaration();
    declaration[4] = (declaration[4] & 0x0f) | (resolution << 4);
    message[16] = uint8_t(declaration.size() >> 8);
    message[17] = uint8_t(declaration.size());
    message.insert(message.begin() + 18, declaration.begin(), declaration.end());
    mmt_package_fixture::lengths(message);
    feed(f::signal(message, mpt_packet, 90 + mpu));
  }

  void ait(uint32_t sequence, uint8_t control = 1, uint8_t version = 1) {
    feed(mmt_clock_fixture::signal(
        mmt_application_fixture::ait(application_descriptors(false), version, control), ait_packet,
        sequence));
  }

  std::shared_ptr<const KirinoClockEvidence> media(uint32_t mpu = 1) {
    feed(mmt_clock_fixture::media(++media_sequence, true, mpu));
    return bind(*next());
  }

  Projection project(const std::shared_ptr<const KirinoClockEvidence> &proof,
                     ApplicationSnapshot &app) {
    KirinoClockPublication *clock = nullptr;
    CHECK_EQ(kirino_analysis_clock_publication(raw.get(), &clock), KIRINO_OK);
    KirinoMMTApplicationProjection *out = nullptr;
    CHECK_EQ(kirino_mmt_application_project(app.get(), clock, service,
                                            kirino::timing::evidence_stamp(proof), &out),
             KIRINO_OK);
    kirino_clock_publication_release(clock);
    return {out, kirino_mmt_application_projection_release};
  }
};

void interrupted_ait_reconfirmation_is_exact_and_does_not_rewrite_old_snapshots() {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000, 0xe5); // unqualified leap=3 breaks this unfinished window.
  h.ntp(0x20000000);
  const auto first = h.media();
  CHECK(first);
  auto before = snapshot(h.data);
  auto pending = h.project(first, before);
  CHECK(!kirino_mmt_application_projection_view(pending.get())->application.has_ait);
  const auto incarnation = view(read(h.data)).baseline.receipt.ait_incarnation;
  h.ait(2, 4); // same version, different control is not a confirmation.
  h.ntp(0x28000000);
  auto conflicted = snapshot(h.data);
  auto ignored = h.project(first, conflicted);
  CHECK(!kirino_mmt_application_projection_view(ignored.get())->application.has_ait);
  h.ait(3);
  h.mpt(2);
  const auto later = h.media(2);
  CHECK(later);
  auto unclosed = snapshot(h.data);
  h.ntp(0x30000000);
  auto confirmed = snapshot(h.data);
  auto too_early = h.project(first, confirmed);
  CHECK(!kirino_mmt_application_projection_view(too_early.get())->application.has_ait);
  auto available = h.project(later, confirmed);
  const auto &v = *kirino_mmt_application_projection_view(available.get());
  CHECK(v.application.has_ait);
  CHECK_EQ(v.application.receipt.ait_incarnation, incarnation);
  CHECK_EQ(v.application.applications[0].control_code, 1);
  auto old_snapshot = h.project(later, unclosed);
  CHECK(!kirino_mmt_application_projection_view(old_snapshot.get())->application.has_ait);
}

void a_clock_gap_only_invalidates_unfinished_application_windows(bool closed_before_gap) {
  ApplicationProjectionInput h;
  h.ait(1);
  if (closed_before_gap)
    h.ntp(0x10000000);
  const auto budget = h.raw->budget();
  const auto usage = budget->usage();
  {
    kirino::analysis::Reservation pressure(budget, {0, budget->max_parsed - usage.parsed, 0, 0});
    h.feed(mmt_clock_fixture::pf(3, 0x1234));
  }
  h.ntp(0x20000000);
  CHECK(h.clock()->mmt_history->gap_serial > 0);
  h.mpt(2);
  const auto proof = h.media(2);
  CHECK(proof);
  auto app = snapshot(h.data);
  auto projection = h.project(proof, app);
  CHECK_EQ(kirino_mmt_application_projection_view(projection.get())->application.has_ait,
           closed_before_gap);
  h.ait(2);
  h.ntp(0x30000000);
  h.mpt(3);
  const auto later = h.media(3);
  CHECK(later);
  auto recovered = snapshot(h.data);
  auto available = h.project(later, recovered);
  CHECK(kirino_mmt_application_projection_view(available.get())->application.has_ait);
}

void repeated_mpt_recovers_only_its_route_at_the_new_receipt() {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  h.mpt(2, 1, 10);
  h.ntp(0x20000000, 0xe5);
  h.ntp(0x30000000);
  const auto first = h.media(2);
  CHECK(first);
  h.mpt(3, 1, 10);
  h.ntp(0x38000000);
  auto app = snapshot(h.data);
  auto early = h.project(first, app);
  CHECK_EQ(
      kirino_mmt_application_projection_view(early.get())->application.route.document_resolution,
      0);
  const auto later = h.media(3);
  CHECK(later);
  auto current = snapshot(h.data);
  auto available = h.project(later, current);
  const auto &v = *kirino_mmt_application_projection_view(available.get());
  CHECK(v.application.has_ait);
  CHECK_EQ(v.application.route.document_resolution, 1);
}

void first_projection_after_clock_lookahead_still_finds_received_ait() {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  const auto proof = h.media();
  CHECK(proof);
  for (unsigned i = 0; i < 100; ++i)
    h.feed(mmt_clock_fixture::ntp((mmt_clock_fixture::anchor_seconds << 32) + 0xa0000000 +
                                  uint64_t(i) * 0x02000000));
  auto app = snapshot(h.data);
  auto projected = h.project(proof, app);
  CHECK(kirino_mmt_application_projection_view(projected.get())->application.has_ait);
  // An even newer clock still uses that same immutable receipt evidence.
  for (unsigned i = 0; i < 80; ++i)
    h.feed(mmt_clock_fixture::ntp(((mmt_clock_fixture::anchor_seconds + 2) << 32) +
                                  uint64_t(i) * 0x02000000));
  auto again = h.project(proof, app);
  CHECK(kirino_mmt_application_projection_view(again.get())->application.has_ait);
}

void ait_repeat_does_not_authorize_an_unqualified_layout_or_reference() {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  h.feed(mmt_clock_fixture::signal(
      mmt_package_fixture::pa(mmt_fixture::layout_configuration_table()), mpt_packet, 200));
  h.feed(mmt_clock_fixture::signal(npt_reference(0, 3, mmt_clock_fixture::anchor_seconds << 32),
                                   reference_packet, 1));
  h.ntp(0x20000000, 0xe5);
  h.ntp(0x30000000);
  h.ait(2);
  h.ntp(0x38000000);
  const auto proof = h.media();
  CHECK(proof);
  auto app = snapshot(h.data);
  auto projection = h.project(proof, app);
  const auto &v = *kirino_mmt_application_projection_view(projection.get());
  CHECK(v.application.has_ait); // The earlier qualified AIT is still available.
  CHECK(!v.application.layout);
  KirinoMMTApplicationEventTimingView timing{};
  CHECK_EQ(kirino_mmt_application_npt_time(projection.get(), 41, uint64_t(10) << 32, &timing),
           KIRINO_OK);
  CHECK_EQ(timing.state, KIRINO_PROJECTION_UNKNOWN);
}

void a_different_clock_domain_cannot_reuse_application_activation() {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  const auto proof = h.media();
  CHECK(proof);
  h.feed(mmt_clock_fixture::ntp((mmt_clock_fixture::anchor_seconds << 32) | 0x20000000, 0x25, 2));
  auto app = snapshot(h.data);
  auto projection = h.project(proof, app);
  const auto &v = *kirino_mmt_application_projection_view(projection.get());
  CHECK(v.state != KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(v.reason, KIRINO_PROJECTION_CONFLICT);
}

void an_unqualified_replacement_reference_cannot_reuse_the_old_mapping(
    bool future_successor = false) {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  h.feed(mmt_clock_fixture::signal(npt_reference(0, 3, mmt_clock_fixture::anchor_seconds << 32),
                                   reference_packet, 1));
  h.ntp(0x18000000);
  h.feed(mmt_clock_fixture::signal(
      npt_reference(1, 3, (mmt_clock_fixture::anchor_seconds + 100) << 32), reference_packet, 2));
  h.ntp(0x20000000, 0xe5);
  h.ntp(0x30000000);
  const auto proof = h.media();
  CHECK(proof);
  if (future_successor) {
    h.feed(mmt_clock_fixture::signal(
        npt_reference(2, 3, (mmt_clock_fixture::anchor_seconds + 200) << 32), reference_packet, 3));
    h.ntp(0x38000000);
  }
  auto app = snapshot(h.data);
  auto projection = h.project(proof, app);
  KirinoMMTApplicationEventTimingView timing{};
  CHECK_EQ(kirino_mmt_application_npt_time(projection.get(), 41, uint64_t(10) << 32, &timing),
           KIRINO_OK);
  CHECK_EQ(timing.state, KIRINO_PROJECTION_UNKNOWN);
  h.feed(mmt_clock_fixture::signal(
      npt_reference(3, 3, (mmt_clock_fixture::anchor_seconds + 2) << 32), reference_packet, 4));
  h.ntp(0x40000000);
  h.mpt(2);
  const auto later = h.media(2);
  CHECK(later);
  auto recovered = snapshot(h.data);
  auto available = h.project(later, recovered);
  CHECK_EQ(kirino_mmt_application_npt_time(available.get(), 41, uint64_t(10) << 32, &timing),
           KIRINO_OK);
  CHECK_EQ(timing.state, KIRINO_PROJECTION_KNOWN);
  CHECK_EQ(timing.target_utc_upper.value, INT64_C(750483904000000));
}

void an_unqualified_successor_ait_cannot_keep_old_permissions_available(
    bool future_successor = false) {
  ApplicationProjectionInput h;
  h.ait(1);
  h.ntp(0x10000000);
  h.ait(2, 4, 2);
  h.ntp(0x20000000, 0xe5);
  h.ntp(0x30000000);
  const auto proof = h.media();
  CHECK(proof);
  if (future_successor) {
    h.ait(3, 1, 3);
    h.ntp(0x38000000);
  }
  auto app = snapshot(h.data);
  auto projection = h.project(proof, app);
  const auto &v = *kirino_mmt_application_projection_view(projection.get());
  CHECK(!v.application.has_ait);
  CHECK_EQ(v.reason, KIRINO_PROJECTION_NO_UTC);
}
} // namespace

int main() {
  try {
    received_ait_keeps_its_activation_when_ntp_history_moves_ahead();
    first_projection_after_clock_lookahead_still_finds_received_ait();
    interrupted_ait_reconfirmation_is_exact_and_does_not_rewrite_old_snapshots();
    a_clock_gap_only_invalidates_unfinished_application_windows(false);
    a_clock_gap_only_invalidates_unfinished_application_windows(true);
    repeated_mpt_recovers_only_its_route_at_the_new_receipt();
    ait_repeat_does_not_authorize_an_unqualified_layout_or_reference();
    a_different_clock_domain_cannot_reuse_application_activation();
    an_unqualified_successor_ait_cannot_keep_old_permissions_available();
    an_unqualified_successor_ait_cannot_keep_old_permissions_available(true);
    an_unqualified_replacement_reference_cannot_reuse_the_old_mapping();
    an_unqualified_replacement_reference_cannot_reuse_the_old_mapping(true);
    publication_loss_recovers_only_the_accepted_wire_ait();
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
