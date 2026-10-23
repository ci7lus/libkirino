// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "si/si_work.hpp"
#include <iostream>
#include <kirino/broadcast_events.h>
using namespace broadcast_test;
using namespace kirino::analysis;

static void roster_copy_bytes_include_descriptors_and_declared_text() {
  using namespace kirino::broadcast;
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  Carousel carousel(budget);
  ComponentContext context;
  context.pid = 0x150;
  context.data_event_id = 0xf;
  const std::array body{std::byte{'x'}};
  std::vector<std::byte> descriptors{std::byte{1}, std::byte{10}};
  for (char c : std::string_view("text/plain"))
    descriptors.push_back(std::byte(c));
  descriptors.insert(descriptors.end(), {std::byte{2}, std::byte{5}});
  for (char c : std::string_view("index"))
    descriptors.push_back(std::byte(c));
  const std::array private_descriptors{std::byte{0x7f}, std::byte{2}, std::byte{0x10},
                                       std::byte{0x20}};
  const auto before = work_counts;
  CHECK_EQ(
      carousel.ingest(carousel_test::dii(body, 1, 1, descriptors, {}, private_descriptors), context)
          .status,
      CarouselStatus::accepted);
  CHECK_EQ(work_counts.module_metadata_copy_bytes - before.module_metadata_copy_bytes,
           2 * sizeof(ModuleInfo) + 2 * descriptors.size() + private_descriptors.size() + 10 + 5);
  CHECK_EQ(work_counts.module_metadata_copies - before.module_metadata_copies, 2);
}

static void broadcast_work_is_content_scoped() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input input;
  input.add(0, pat());
  input.add(0x100, data_pmt());
  input.add(0x11, sdt());
  input.add(0x24, bit());
  feed(a.get(), input);
  process(b.get());
  uint64_t offset = input.bytes.size();
  uint8_t cc = 0;
  auto send = [&](const std::vector<std::byte> &wire) {
    Input packet;
    packet.cc[0x150] = cc;
    Bytes bytes;
    for (auto byte : wire)
      bytes.push_back(std::to_integer<uint8_t>(byte));
    packet.add(0x150, bytes);
    cc = packet.cc[0x150];
    feed(a.get(), packet, offset);
    offset += packet.bytes.size();
    process(b.get());
  };
  std::array<std::byte, 3> body{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
  auto dii = carousel_test::dii(body, 16);
  auto ddb = carousel_test::ddb(0, body, 1, 0);
  work_counts = {};
  send(dii);
  send(ddb);
  CHECK_GT(work_counts.module_metadata_copies, 0);
  CHECK_GT(work_counts.assembly_copy_bytes, 0);
  auto before = work_counts;
  for (int i = 0; i < 10000; ++i) {
    send(dii);
    send(ddb);
  }
  CHECK_EQ(work_counts.module_metadata_copies, before.module_metadata_copies);
  CHECK_EQ(work_counts.module_metadata_copy_bytes, before.module_metadata_copy_bytes);
  CHECK_EQ(work_counts.resource_metadata_copies, before.resource_metadata_copies);
  CHECK_EQ(work_counts.resource_metadata_copy_bytes, before.resource_metadata_copy_bytes);
  CHECK_EQ(work_counts.body_copy_bytes, before.body_copy_bytes);
  KirinoBroadcastDelta *baseline = nullptr;
  CHECK_EQ(kirino_broadcast_changes(b.get(), nullptr, &baseline), KIRINO_OK);
  auto cursor = kirino_broadcast_delta_view(baseline)->next_cursor;
  kirino_broadcast_delta_release(baseline);
  before = work_counts;
  for (int i = 0; i < 10000; ++i) {
    (void)query(b.get());
    KirinoBroadcastDelta *delta = nullptr;
    CHECK_EQ(kirino_broadcast_changes(b.get(), &cursor, &delta), KIRINO_OK);
    CHECK_EQ(kirino_broadcast_delta_view(delta)->module_count, 0);
    kirino_broadcast_delta_release(delta);
  }
  CHECK_EQ(work_counts.change_visits, before.change_visits);
  CHECK_EQ(work_counts.module_visits, before.module_visits);
  CHECK_EQ(work_counts.resource_metadata_copies, before.resource_metadata_copies);
  CHECK_EQ(work_counts.module_metadata_copy_bytes, before.module_metadata_copy_bytes);
  CHECK_EQ(work_counts.resource_metadata_copy_bytes, before.resource_metadata_copy_bytes);
  KirinoModuleSelector selector{100, 7, 0x40};
  KirinoModuleKey old{}, next{};
  CHECK_EQ(kirino_broadcast_module_key(b.get(), &selector, &old), KIRINO_OK);
  std::array<carousel_test::ModuleFixture, 2> roster{{{7, body, 1, {}, {}}, {8, body, 1, {}, {}}}};
  before = work_counts;
  send(carousel_test::dii_multi(roster, 16, {}, 0x20000001, 0x80000006));
  CHECK_EQ(kirino_broadcast_module_key(b.get(), &selector, &next), KIRINO_OK);
  CHECK_EQ(old.module_revision, next.module_revision);
  CHECK_EQ(work_counts.module_visits, before.module_visits);
  std::cout << "10000 unchanged and duplicate updates preserve metadata and bodies\n";
}

static void progress_and_diagnostics_do_not_copy_metadata() {
  using namespace kirino::broadcast;
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  CarouselLimits limits;
  limits.max_inflight_blocks = 20000;
  limits.max_working_bytes = 64 * 1024 * 1024;
  Carousel carousel(budget, limits);
  ComponentContext context;
  context.pid = 0x150;
  context.component_id = 0x40;
  context.data_event_id = 0xf;
  std::vector<std::byte> payload(4096, std::byte{1});
  std::array<carousel_test::ModuleFixture, 3> modules{
      {{7, payload, 1, {}, {}}, {8, payload, 1, {}, {}}, {9, payload, 1, {}, {}}}};
  auto roster = carousel_test::dii_multi(modules, 1);
  CHECK_EQ(carousel.ingest(roster, context).status, CarouselStatus::accepted);
  auto before = work_counts;
  for (int i = 0; i < 10000; ++i) {
    auto wire = carousel_test::ddb(uint16_t(i % 4095), std::span(payload).first(1), 1, 255,
                                   uint16_t(7 + i / 4095));
    auto change = carousel.ingest(wire, context);
    CHECK_EQ(change.status, CarouselStatus::incomplete);
    CHECK(change.progress_changed);
    CHECK(!change.content_changed);
  }
  CHECK_EQ(work_counts.module_metadata_copies, before.module_metadata_copies);
  CHECK_EQ(work_counts.module_metadata_copy_bytes, before.module_metadata_copy_bytes);
  CHECK_EQ(work_counts.resource_metadata_copies, before.resource_metadata_copies);
  CHECK_EQ(work_counts.resource_metadata_copy_bytes, before.resource_metadata_copy_bytes);
  CHECK_EQ(work_counts.body_copy_bytes, before.body_copy_bytes);
  CHECK_EQ(work_counts.assembly_copy_bytes - before.assembly_copy_bytes, 10000);
  roster.back() ^= std::byte{1};
  before = work_counts;
  for (int i = 0; i < 10000; ++i)
    CHECK_EQ(carousel.ingest(roster, context).status, CarouselStatus::crc_mismatch);
  CHECK_EQ(work_counts.module_metadata_copies, before.module_metadata_copies);
  CHECK_EQ(work_counts.module_metadata_copy_bytes, before.module_metadata_copy_bytes);
  CHECK_EQ(work_counts.resource_metadata_copies, before.resource_metadata_copies);
  CHECK_EQ(work_counts.resource_metadata_copy_bytes, before.resource_metadata_copy_bytes);
  CHECK_EQ(work_counts.body_copy_bytes, before.body_copy_bytes);
}

static void fresh_epoch_does_not_wait_for_retired_storage() {
  KirinoBroadcastLimits limits{};
  limits.max_ingress_sections = 4;
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  auto a = analysis(&config);
  auto b = collector(&limits);
  attach(a.get(), b.get());
  Input old;
  old.add(0, pat());
  old.add(0x100, data_pmt());
  old.add(0x11, sdt());
  feed(a.get(), old);
  KirinoObservationID next{};
  CHECK_EQ(kirino_analysis_begin_epoch(a.get(), old.bytes.size(), &next), KIRINO_OK);
  Input fresh;
  fresh.add(0, pat());
  fresh.add(0x100, data_pmt(0, 0, 0, 0x41));
  fresh.add(0x11, sdt());
  feed(a.get(), fresh, old.bytes.size());
  process(b.get());
  auto value = snapshot(b.get());
  auto view = kirino_broadcast_snapshot_view(value.get());
  CHECK_EQ(view->stamp.observation.acquisition_epoch, next.acquisition_epoch);
  CHECK_EQ(view->service_count, 1);
  CHECK_EQ(view->services[0].component_count, 1);
  CHECK_EQ(view->services[0].components[0].component_tag, 0x41);
}

static void default_ingress_accepts_declared_burst() {
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, data_pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  process(b.get());
  std::vector<std::byte> payload(16384, std::byte{'a'});
  std::vector<carousel_test::ModuleFixture> modules;
  for (uint16_t i = 0; i < 128; ++i)
    modules.push_back({uint16_t(i + 7), payload, 1, {}, {}});
  Input input;
  auto append = [&](const std::vector<std::byte> &wire) {
    Bytes bytes;
    for (auto v : wire)
      bytes.push_back(std::to_integer<uint8_t>(v));
    input.add(0x150, bytes);
  };
  append(carousel_test::dii_multi(modules, 2048));
  for (uint16_t module = 7; module < 135; ++module)
    for (uint16_t block = 0; block < 8; ++block)
      append(carousel_test::ddb(block, std::span(payload).subspan(size_t(block) * 2048, 2048), 1, 7,
                                module));
  feed(a.get(), input, headers.bytes.size());
  CHECK_EQ(query(b.get()).ingress_gaps, 0);
  while (!b->ingress.empty())
    process(b.get());
  CHECK_EQ(b->carousel_modules, 128);
  CHECK_EQ(b->published_resource_count, 128);
}

int main() {
  roster_copy_bytes_include_descriptors_and_declared_text();
  broadcast_work_is_content_scoped();
  progress_and_diagnostics_do_not_copy_metadata();
  fresh_epoch_does_not_wait_for_retired_storage();
  default_ingress_accepts_declared_burst();
}
