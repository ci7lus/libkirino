// SPDX-License-Identifier: MPL-2.0
#include "broadcast/carousel.hpp"
#include "broadcast/collector.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "si/si_work.hpp"
#include <iostream>
using namespace carousel_test;

static int fail(const char *message) {
  std::cerr << message << '\n';
  return 1;
}

static ComponentContext component_context() {
  ComponentContext c;
  c.pid = 0x150;
  c.component_id = 0x40;
  c.data_event_id = 0x0f;
  c.observation = {{1}, 2};
  c.service = {3};
  c.request_revision = 4;
  return c;
}

static void completion_counts_module_metadata_deep_copy() {
  using namespace kirino::analysis;
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  Carousel carousel(budget);
  const std::array body{std::byte{'x'}};
  std::vector<std::byte> descriptors{std::byte{1}, std::byte{10}};
  for (char c : std::string_view("text/plain"))
    descriptors.push_back(std::byte(c));
  descriptors.insert(descriptors.end(), {std::byte{2}, std::byte{5}});
  for (char c : std::string_view("index"))
    descriptors.push_back(std::byte(c));
  const auto context = component_context();
  CHECK_EQ(carousel.ingest(dii(body, 1, 1, descriptors), context).status, CarouselStatus::accepted);
  const auto before = work_counts;
  CHECK_EQ(carousel.ingest(ddb(0, body, 1, 0), context).status, CarouselStatus::complete);
  CHECK_EQ(carousel.completed(7)->info.declared_type.value(), "text/plain");
  CHECK_EQ(carousel.completed(7)->info.declared_name.value(), "index");
  CHECK_EQ(work_counts.module_metadata_copy_bytes - before.module_metadata_copy_bytes,
           sizeof(ModuleInfo) + descriptors.size() + 10 + 5);
  CHECK_EQ(work_counts.module_metadata_copies - before.module_metadata_copies, 1);
}

static void roster_and_progress_baseline() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto context = component_context();
  Carousel carousel(budget);
  std::array<ModuleFixture, 0> empty{};
  CHECK_EQ(carousel.ingest(dii_multi(empty, 64), context).status, CarouselStatus::accepted);
  CHECK(carousel.module_list().has_dii);
  CHECK(carousel.module_list().modules.empty());
  auto revision = carousel.module_list().content_revision;
  CHECK_EQ(carousel.ingest(dii_multi(empty, 64), context).status, CarouselStatus::accepted);
  CHECK_EQ(carousel.module_list().content_revision, revision);
  std::vector<std::byte> bytes(257, std::byte{7});
  CHECK_EQ(carousel.ingest(dii(bytes, 1), context).status, CarouselStatus::accepted);
  for (int i = 256; i >= 0; --i) {
    auto result = carousel.ingest(ddb(i, std::span(bytes).subspan(i, 1), 1, 255), context);
    CHECK_EQ(result.status, i == 0 ? CarouselStatus::complete : CarouselStatus::incomplete);
  }
  CHECK(carousel.completed(7));
  CHECK(carousel.completed(7)->wire == bytes);
  CHECK_EQ(carousel.completed(7)->key.data_event, 2);
  CHECK_EQ(carousel.received_bytes(), 257);
  CHECK_EQ(carousel.received_blocks(), 257);
  auto progress = carousel.progress(7);
  CHECK(progress.value.complete);
  CHECK_EQ(progress.value.missing_block_count, 0);
  const auto old = carousel.completed(7);
  auto content = carousel.content_revision(), receipt = carousel.progress_revision();
  CHECK_EQ(carousel.ingest(ddb(0, std::span(bytes).first(1), 1, 255), context).status,
           CarouselStatus::duplicate);
  auto duplicate_progress = carousel.progress(7);
  CHECK_EQ(duplicate_progress.value.last_status, progress.value.last_status);
  CHECK_EQ(duplicate_progress.value.last_reason, progress.value.last_reason);
  CHECK_EQ(carousel.content_revision(), content);
  CHECK_EQ(carousel.progress_revision(), receipt);
  auto bad = std::array{std::byte{8}};
  CHECK_EQ(carousel.ingest(ddb(0, bad, 1, 255), context).status, CarouselStatus::conflict);
  CHECK(!carousel.completed(7));
  CHECK(carousel.progress(7).value.conflicted);
  CHECK(old->wire == bytes);
  carousel.gap();
  CHECK(!carousel.module_list().has_dii);
  CHECK_EQ(carousel.module_list().dii_state, BMLDIIState::reset_after_gap);
  CHECK_EQ(carousel.ingest(ddb(0, bad, 1, 255), context).status, CarouselStatus::stale);
  carousel.reset();
  CHECK_EQ(carousel.module_list().dii_state, BMLDIIState::never_observed);
  CHECK_EQ(carousel.ingest(dii(bytes, 1, 1, {}, 0), context).status, CarouselStatus::incomplete);
  CHECK_EQ(carousel.ingest(ddb(0, bad), context).status, CarouselStatus::incomplete);
  CHECK(!carousel.completed(7));
  CHECK_EQ(carousel.ingest(dii(bytes, 1), context).status, CarouselStatus::accepted);
  auto missing = carousel.progress(7, 2);
  CHECK_EQ(missing.value.missing_block_count, 257);
  CHECK_EQ(missing.value.missing_block_indices.size(), 2);
  CHECK(!missing.value.missing_block_indices_complete);
  CHECK_EQ(missing.value.missing_block_indices[0], 0);
  CHECK_EQ(missing.value.missing_block_indices[1], 1);
  auto wrong = context;
  wrong.data_event_id = 3;
  CHECK_EQ(carousel.ingest(dii(bytes, 1), wrong).status, CarouselStatus::conflict);
  CHECK_EQ(carousel.module_list().modules.size(), 1);
}

static void module_identity_survives_recreation() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto context = component_context();
  auto payload = std::array{std::byte{1}};
  Carousel first(budget), second(budget);
  CHECK_EQ(first.ingest(dii(payload, 1), context).status, CarouselStatus::accepted);
  CHECK_EQ(first.ingest(ddb(0, payload, 1, 0), context).status, CarouselStatus::complete);
  CHECK_EQ(second.ingest(dii(payload, 1), context).status, CarouselStatus::accepted);
  CHECK_EQ(second.ingest(ddb(0, payload, 1, 0), context).status, CarouselStatus::complete);
  CHECK_GT(second.completed(7)->key.generation, first.completed(7)->key.generation);
}

static void atomic_roster_and_version_wrap() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  CarouselLimits limits;
  limits.max_modules = 1;
  Carousel carousel(budget, limits);
  auto context = component_context();
  auto bytes = std::array{std::byte{9}};
  CHECK_EQ(carousel.ingest(dii(bytes, 1, 255), context).status, CarouselStatus::accepted);
  CHECK_EQ(carousel.ingest(ddb(0, bytes, 255, 0), context).status, CarouselStatus::complete);
  auto old = carousel.completed(7);
  std::array<ModuleFixture, 2> too_many{{{7, bytes, 255, {}, {}}, {8, bytes, 1, {}, {}}}};
  CHECK_EQ(carousel.ingest(dii_multi(too_many, 1), context).status,
           CarouselStatus::capacity_exceeded);
  CHECK(carousel.completed(7) == old);
  CHECK_EQ(carousel.module_list().modules.size(), 1);
  CHECK_EQ(carousel.module_list().dii_state, BMLDIIState::rejected);
  CHECK_EQ(carousel.ingest(dii(bytes, 1, 0, {}, {}, {}, 0x20000001, 0x80000006), context).status,
           CarouselStatus::accepted);
  CHECK(!carousel.completed(7));
  CHECK_EQ(carousel.ingest(ddb(0, bytes, 0, 0), context).status, CarouselStatus::complete);
  auto current = carousel.completed(7);
  CHECK_GT(current->key.generation, old->key.generation);
  CHECK_EQ(current->key.version, 0);
  CHECK_GT(current->key.transaction, old->key.transaction);
  CHECK_EQ(old->key.version, 255);
}

static void transaction_only_roster_keeps_module_identity() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  Carousel carousel(budget);
  auto context = component_context();
  auto payload = std::array{std::byte{1}, std::byte{2}};
  std::array<ModuleFixture, 2> modules{{{7, payload, 1, {}, {}}, {8, payload, 1, {}, {}}}};
  CHECK_EQ(carousel.ingest(dii_multi(modules, 1, {}, 0x20000001, 0x80000005), context).status,
           CarouselStatus::accepted);
  auto first = std::span(payload).first(1), second = std::span(payload).subspan(1);
  CHECK_EQ(carousel.ingest(ddb(0, first, 1, 1), context).status, CarouselStatus::incomplete);
  CHECK_EQ(carousel.ingest(ddb(1, second, 1, 1), context).status, CarouselStatus::complete);
  CHECK_EQ(carousel.ingest(ddb(0, first, 1, 1, 8), context).status, CarouselStatus::incomplete);
  const auto completed_key = *carousel.module_key(7);
  const auto pending_key = *carousel.module_key(8);
  const auto retained = carousel.completed(7);
  CHECK_EQ(carousel.ingest(dii_multi(modules, 1, {}, 0x20000001, 0x80000009), context).status,
           CarouselStatus::accepted);
  CHECK_EQ(carousel.module_list().transaction_id, 0x80000009u);
  CHECK_EQ(carousel.module_key(7)->transaction, 0x80000009u);
  CHECK_EQ(carousel.module_key(8)->transaction, 0x80000009u);
  CHECK(*carousel.module_key(7) == completed_key);
  CHECK(*carousel.module_key(8) == pending_key);
  CHECK(carousel.completed(7) == retained);
  CHECK_EQ(carousel.ingest(ddb(1, second, 1, 1, 8), context).status, CarouselStatus::complete);
  CHECK_EQ(carousel.completed(8)->key.transaction, 0x80000009u);
}

static void retained_capacity_retry(bool changed_roster = true) {
  constexpr size_t cap = 128 * 1024;
  auto budget = std::make_shared<BroadcastBudget>(cap, 128);
  Carousel carousel(budget);
  auto context = component_context();
  std::vector<std::byte> payload(2000, std::byte{3});
  std::array<ModuleFixture, 2> roster{{{7, payload, 1, {}, {}}, {8, {}, 1, {}, 1}}};
  CHECK_EQ(carousel.ingest(dii_multi(roster, 1000), context).status, CarouselStatus::accepted);
  auto before_block = budget->retained_bytes();
  CHECK_EQ(carousel.ingest(ddb(0, std::span(payload).first(1000), 1, 1), context).status,
           CarouselStatus::incomplete);
  auto block_cost = budget->retained_bytes() - before_block;
  auto final = ddb(1, std::span(payload).subspan(1000), 1, 1);
  auto parse_work = sizeof(ParseResult) + 512 + final.size() * 24;
  auto blocker = budget->reserve(cap - budget->retained_bytes() - parse_work - block_cost - 512);
  CHECK_EQ(carousel.ingest(final, context).status, CarouselStatus::capacity_exceeded);
  CHECK_EQ(carousel.received_blocks(), 2);
  CHECK(!carousel.completed(7));
  blocker.reset();
  if (changed_roster)
    CHECK_EQ(carousel.ingest(dii(payload, 1000), context).status, CarouselStatus::accepted);
  CHECK_EQ(carousel.ingest(final, context).status, CarouselStatus::complete);
  CHECK(carousel.completed(7)->wire == payload);
}

static void exact_scope_and_block_cap() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  Carousel carousel(budget);
  auto context = component_context();
  auto payload = std::array{std::byte{1}};
  CHECK_EQ(carousel.ingest(dii(payload, 1), context).status, CarouselStatus::accepted);
  auto previous = context;
  previous.observation.acquisition_epoch = 1;
  CHECK_EQ(carousel.ingest(ddb(0, payload, 1, 0), previous).status, CarouselStatus::stale);
  CHECK(!carousel.completed(7));
  CHECK_EQ(carousel.ingest(ddb(0, payload, 1, 0), context).status, CarouselStatus::complete);
  CarouselLimits limits;
  limits.max_blocks_per_module = 2;
  Carousel bounded(budget, limits);
  auto too_many = std::array{std::byte{1}, std::byte{2}, std::byte{3}};
  CHECK_EQ(bounded.ingest(dii(too_many, 1), context).status, CarouselStatus::capacity_exceeded);
  CHECK(!bounded.module_list().has_dii);
}

static void collector_routes_selected_carousel() {
  using namespace broadcast_test;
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
  auto before = query(b.get());
  CHECK_EQ(before.catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  auto payload = std::array{std::byte{1}, std::byte{2}};
  auto append = [](Input &input, const std::vector<std::byte> &wire) {
    Bytes bytes;
    for (auto value : wire)
      bytes.push_back(std::to_integer<uint8_t>(value));
    input.add(0x150, bytes);
  };
  Input data;
  append(data, dii(payload, 1));
  append(data, ddb(1, std::span(payload).subspan(1), 1, 1));
  append(data, ddb(0, std::span(payload).first(1), 1, 1));
  feed(a.get(), data, headers.bytes.size());
  process(b.get());
  auto after = query(b.get());
  CHECK_GT(after.progress_revision, before.progress_revision);
  CHECK_GT(after.stamp.content_revision, before.stamp.content_revision);
  KirinoBroadcastDiagnostics diagnostics{};
  CHECK_EQ(kirino_broadcast_diagnostics(b.get(), &diagnostics), KIRINO_OK);
  CHECK_EQ(diagnostics.carousel_sections, 3);
  Input repeated;
  repeated.cc[0x150] = 3;
  append(repeated, ddb(0, std::span(payload).first(1), 1, 1));
  kirino::analysis::work_counts = {};
  feed(a.get(), repeated, uint64_t(headers.bytes.size()) + data.bytes.size());
  process(b.get());
  auto unchanged = query(b.get());
  CHECK_EQ(unchanged.progress_revision, after.progress_revision);
  CHECK_EQ(unchanged.stamp.content_revision, after.stamp.content_revision);
  CHECK_EQ(kirino::analysis::work_counts.index_build, 0);
  CHECK_EQ(kirino::analysis::work_counts.collection_build, 0);
  CHECK_EQ(b->carousels.size(), 1);
  auto &state = *b->carousels.begin()->second.state;
  auto retained = state.completed(7);
  CHECK(retained);
  b->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  Input after_gap;
  after_gap.cc[0x150] = 4;
  append(after_gap, dii(payload, 1));
  append(after_gap, ddb(1, std::span(payload).subspan(1), 1, 1));
  append(after_gap, ddb(0, std::span(payload).first(1), 1, 1));
  auto offset = headers.bytes.size() + data.bytes.size() + repeated.bytes.size();
  feed(a.get(), after_gap, offset);
  process(b.get());
  CHECK(!state.completed(7));
  CHECK(retained->wire == std::vector<std::byte>(payload.begin(), payload.end()));
  auto first_gap = query(b.get());
  b->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  process(b.get());
  CHECK_EQ(query(b.get()).stamp.content_revision, first_gap.stamp.content_revision);
  Input revalidated;
  for (auto pid : {0, 0x100, 0x11, 0x24})
    revalidated.cc[pid] = 1;
  revalidated.add(0, pat());
  revalidated.add(0x100, data_pmt());
  revalidated.add(0x11, sdt());
  revalidated.add(0x24, bit());
  offset += after_gap.bytes.size();
  feed(a.get(), revalidated, offset);
  process(b.get());
  CHECK_EQ(query(b.get()).catalog.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(!state.completed(7));
  Input reacquired;
  reacquired.cc[0x150] = 7;
  append(reacquired, dii(payload, 1));
  append(reacquired, ddb(1, std::span(payload).subspan(1), 1, 1));
  append(reacquired, ddb(0, std::span(payload).first(1), 1, 1));
  offset += revalidated.bytes.size();
  feed(a.get(), reacquired, offset);
  process(b.get());
  CHECK(state.completed(7));
  CHECK_GT(state.completed(7)->key.generation, retained->key.generation);
  auto no_carousel = collector();
  attach(a.get(), no_carousel.get());
  feed(a.get(), repeated, uint64_t(offset) + reacquired.bytes.size());
  process(no_carousel.get());
  CHECK_EQ(kirino_broadcast_diagnostics(no_carousel.get(), &diagnostics), KIRINO_OK);
  CHECK_EQ(diagnostics.carousel_sections, 0);
}

int main() {
  try {
    completion_counts_module_metadata_deep_copy();
    module_identity_survives_recreation();
    collector_routes_selected_carousel();
    retained_capacity_retry();
    retained_capacity_retry(false);
    exact_scope_and_block_cap();
    roster_and_progress_baseline();
    atomic_roster_and_version_wrap();
    transaction_only_roster_keeps_module_identity();
    const std::string entity = "Content-Location: index.bml\r\nContent-Type: "
                               "text/html; charset=utf-8\r\n\r\nhello";
    std::vector<std::byte> module;
    for (char c : entity)
      module.push_back(std::byte(static_cast<unsigned char>(c)));
    TransportContext context{};
    context.pid = 0x123;
    context.data_event_id = 2;
    context.carousel_id = 9;
    context.component_id = 22;
    context.source_offset = 18800;
    ParsedCarouselMessage parsed;
    auto valid = dii(module, static_cast<std::uint16_t>(module.size()));
    const auto dii_status = parse_ts_dsmcc_section(valid, context, parsed);
    if (dii_status != CarouselStatus::accepted || parsed.kind != CarouselMessageKind::dii ||
        !parsed.dii || parsed.dii->data_event_id != 2 || parsed.dii->modules.size() != 1) {
      return fail("DII fields and dataEventId are parsed");
    }
    auto bad_crc = valid;
    bad_crc[8] ^= std::byte{1};
    if (parse_ts_dsmcc_section(bad_crc, context, parsed) != CarouselStatus::crc_mismatch)
      return fail("bad CRC rejected before message parsing");
    auto bad_length = valid;
    bad_length[2] ^= std::byte{1};
    if (parse_ts_dsmcc_section(bad_length, context, parsed) != CarouselStatus::malformed)
      return fail("inconsistent section length rejected");
    auto wrong_event = context;
    wrong_event.data_event_id = 3;
    if (parse_ts_dsmcc_section(valid, wrong_event, parsed) != CarouselStatus::conflict ||
        parsed.diagnostic_reason != CarouselDiagnosticReason::data_event_id_mismatch)
      return fail("transport data-event context conflict rejected");

    TransportContext offsetless_context = context;
    offsetless_context.source_offset.reset();
    const std::array<ModuleFixture, 0> no_modules{};
    const auto empty_dii = dii_multi(no_modules, 64);
    auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
    Carousel carousel(budget);
    ComponentContext component;
    component.pid = context.pid;
    component.data_event_id = context.data_event_id;
    component.carousel_id = context.carousel_id;
    auto accepted = carousel.ingest(dii(module, 32), component);
    if (accepted.status != CarouselStatus::accepted)
      return fail("DII accepted");
    auto count = (module.size() + 31) / 32;
    for (size_t i = 0; i < count; ++i) {
      auto block = std::span(module).subspan(i * 32, std::min<size_t>(32, module.size() - i * 32));
      auto status = carousel.ingest(ddb(i, block, 1, uint8_t(count - 1)), component).status;
      if (status != (i + 1 == count ? CarouselStatus::complete : CarouselStatus::incomplete))
        return fail("DDB exact completion");
    }
    if (!carousel.completed(7) || carousel.completed(7)->wire != module)
      return fail("completed wire bytes");
    std::cout << "broadcast carousel parser checks passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
