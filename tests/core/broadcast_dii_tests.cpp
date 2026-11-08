// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include <iostream>
using namespace broadcast_test;
using Delta = std::unique_ptr<KirinoBroadcastDelta, decltype(&kirino_broadcast_delta_release)>;

struct DIIInput {
  Analysis a = analysis();
  Broadcast b;
  uint64_t offset = 0;
  uint8_t cc = 0;

  explicit DIIInput(const KirinoBroadcastLimits *limits = nullptr) : b(collector(limits)) {
    attach(a.get(), b.get(), KIRINO_BROADCAST_RESOURCES);
    Input headers;
    headers.add(0, pat());
    headers.add(0x100, data_pmt());
    headers.add(0x11, sdt());
    feed(a.get(), headers);
    offset = headers.bytes.size();
    process(b.get());
  }

  void pmt(const Bytes &wire, uint8_t continuity = 1) {
    Input input;
    input.cc[0x100] = continuity;
    input.add(0x100, wire);
    feed(a.get(), input, offset);
    offset += input.bytes.size();
    process(b.get());
  }

  void section(const std::vector<std::byte> &wire) {
    queue(wire);
    process(b.get());
  }

  void queue(const std::vector<std::byte> &wire) {
    Input input;
    input.cc[0x150] = cc;
    Bytes bytes;
    for (auto byte : wire)
      bytes.push_back(std::to_integer<uint8_t>(byte));
    input.add(0x150, bytes);
    cc = input.cc[0x150];
    feed(a.get(), input, offset);
    offset += input.bytes.size();
  }

  Delta read(const KirinoBroadcastCursor *cursor = nullptr) {
    KirinoBroadcastDelta *delta = nullptr;
    CHECK_EQ(kirino_broadcast_changes(b.get(), cursor, &delta), KIRINO_OK);
    return {delta, kirino_broadcast_delta_release};
  }
};

static void empty_dii_is_not_unobserved() {
  DIIInput input;
  auto before = input.read();
  const auto *view = kirino_broadcast_delta_view(before.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK(!view->diis[0].has_dii);
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_UNOBSERVED);
  auto cursor = view->next_cursor;
  input.section(carousel_test::dii_multi({}, 16));
  auto after = input.read(&cursor);
  view = kirino_broadcast_delta_view(after.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK(view->diis[0].has_dii);
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(view->diis[0].module_count, 0);
  CHECK(!kirino_broadcast_delta_view(before.get())->diis[0].has_dii);
}

static void pending_roster_sizes_flags_and_semantic_updates() {
  DIIInput input;
  std::array<std::byte, 3> body{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
  std::array<carousel_test::ModuleFixture, 2> members{{{7, body, 1, {}, 3}, {8, body, 9, {}, 0}}};
  input.section(carousel_test::dii_multi(members, 16));
  auto held = input.read();
  const auto &first = kirino_broadcast_delta_view(held.get())->diis[0];
  CHECK_EQ(first.acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(first.module_count, 2);
  CHECK_EQ(first.modules[0].declared_size, 3);
  CHECK_EQ(first.modules[1].declared_size, 0);
  CHECK_EQ(first.modules[1].key.wire_version, 9);
  CHECK(!first.has_return_to_entry_flag);
  auto cursor = kirino_broadcast_delta_view(held.get())->next_cursor;
  const auto content = first.content_revision;
  std::array false_flag{std::byte{0xf0}, std::byte{1}, std::byte{0}};
  input.section(carousel_test::dii_multi(members, 16, false_flag));
  auto changed = input.read(&cursor);
  const auto *view = kirino_broadcast_delta_view(changed.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK_EQ(view->diis[0].module_count, 2);
  CHECK(view->diis[0].has_return_to_entry_flag);
  CHECK(!view->diis[0].return_to_entry_flag);
  CHECK(view->diis[0].content_revision != content);
  CHECK(!first.has_return_to_entry_flag);
  cursor = view->next_cursor;
  false_flag[2] = std::byte{0x80};
  members[0].declared_size = 4;
  input.section(carousel_test::dii_multi(members, 16, false_flag));
  changed = input.read(&cursor);
  view = kirino_broadcast_delta_view(changed.get());
  CHECK(view->diis[0].return_to_entry_flag);
  CHECK_EQ(view->diis[0].modules[0].declared_size, 4);
  cursor = view->next_cursor;
  input.section(carousel_test::dii_multi(members, 16, false_flag));
  auto duplicate = input.read(&cursor);
  CHECK_EQ(kirino_broadcast_delta_view(duplicate.get())->dii_count, 0);
}

static void ddb_does_not_change_accepted_dii() {
  DIIInput input;
  std::array<std::byte, 3> body{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
  input.section(carousel_test::dii(body, 16));
  auto held = input.read();
  auto cursor = kirino_broadcast_delta_view(held.get())->next_cursor;
  const auto *old_members = kirino_broadcast_delta_view(held.get())->diis[0].modules;
  input.section(carousel_test::ddb(0, body, 1, 0));
  auto changed = input.read(&cursor);
  CHECK_EQ(kirino_broadcast_delta_view(changed.get())->dii_count, 0);
  auto complete = input.read();
  CHECK(kirino_broadcast_delta_view(complete.get())->diis[0].modules == old_members);
  body[0] = std::byte{'x'};
  input.section(carousel_test::ddb(0, body, 1, 0));
  auto conflicted = input.read();
  CHECK_EQ(kirino_broadcast_delta_view(conflicted.get())->diis[0].acquisition.state,
           KIRINO_ACQUISITION_AVAILABLE);
  CHECK(kirino_broadcast_delta_view(conflicted.get())->diis[0].modules == old_members);
}

static void rejected_dii_and_component_removal() {
  DIIInput input;
  input.section(carousel_test::dii_multi({}, 16));
  auto held = input.read();
  auto cursor = kirino_broadcast_delta_view(held.get())->next_cursor;
  auto invalid = carousel_test::dii_multi({}, 0);
  input.section(invalid);
  auto rejected = input.read(&cursor);
  const auto *view = kirino_broadcast_delta_view(rejected.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK(view->diis[0].acquisition.reasons & KIRINO_ACQUISITION_REASON_INVALID);
  CHECK(view->diis[0].has_dii);
  cursor = view->next_cursor;
  input.section(carousel_test::dii_multi({}, 16));
  auto recovered = input.read(&cursor);
  view = kirino_broadcast_delta_view(recovered.get());
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  const auto old_revision = view->diis[0].content_revision;
  cursor = view->next_cursor;
  input.pmt(section(2, 100, 1, 0, 0, {0xe1, 1, 0xf0, 0}));
  auto removed = input.read(&cursor);
  view = kirino_broadcast_delta_view(removed.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK(view->diis[0].deleted);
  cursor = view->next_cursor;
  input.pmt(data_pmt(2), 2);
  input.section(carousel_test::dii_multi({}, 16));
  auto fresh = input.read(&cursor);
  view = kirino_broadcast_delta_view(fresh.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK(!view->diis[0].deleted);
  CHECK(view->diis[0].content_revision > old_revision);
}

static void owned_roster_survives_producer_and_budget_retries() {
  DIIInput input;
  std::array<std::byte, 3> body{};
  input.section(carousel_test::dii(body, 16));
  auto held = input.read();
  auto cursor = kirino_broadcast_delta_view(held.get())->next_cursor;
  input.section(carousel_test::dii(body, 16, 2));
  auto budget = input.b->budget;
  auto pressure = budget->reserve(budget->max_bytes() - budget->retained_bytes());
  KirinoBroadcastDelta *out = reinterpret_cast<KirinoBroadcastDelta *>(1);
  CHECK_EQ(kirino_broadcast_changes(input.b.get(), &cursor, &out), KIRINO_LIMIT);
  CHECK(!out);
  CHECK_EQ(kirino_broadcast_delta_view(held.get())->diis[0].modules[0].key.wire_version, 1);
  pressure.reset();
  auto fresh = input.read(&cursor);
  CHECK_EQ(kirino_broadcast_delta_view(fresh.get())->diis[0].modules[0].key.wire_version, 2);
  input.a.reset();
  input.b.reset();
  CHECK_EQ(kirino_broadcast_delta_view(held.get())->diis[0].modules[0].declared_size, 3);
  held.reset();
  fresh.reset();
  CHECK_EQ(budget->retained_bytes(), 0);
}

static void failed_dii_staging_withdraws_currentness_and_recovers() {
  DIIInput input;
  input.section(carousel_test::dii_multi({}, 16));
  auto held = input.read();
  const auto *view = kirino_broadcast_delta_view(held.get());
  auto cursor = view->next_cursor;
  const auto revision = view->diis[0].content_revision;
  std::array flag{std::byte{0xf0}, std::byte{1}, std::byte{0x80}};
  auto wire = carousel_test::dii_multi({}, 16, flag);
  input.queue(wire);
  auto budget = input.b->budget;
  auto pressure = budget->reserve(budget->max_bytes() - budget->retained_bytes());
  process(input.b.get());
  pressure.reset();
  auto failed = input.read(&cursor);
  view = kirino_broadcast_delta_view(failed.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_STALE);
  CHECK(view->diis[0].acquisition.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  CHECK_EQ(view->diis[0].content_revision, revision);
  CHECK(view->diis[0].has_dii);
  cursor = view->next_cursor;
  input.section(wire);
  auto recovered = input.read(&cursor);
  view = kirino_broadcast_delta_view(recovered.get());
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK(view->diis[0].return_to_entry_flag);
}

static void deltas_touch_one_complete_component_and_gaps_require_full_read() {
  DIIInput input;
  auto first_pmt = data_pmt();
  Bytes payload(first_pmt.begin() + 8, first_pmt.end() - 4);
  auto second_pmt = data_pmt(0, 0, 0, 0x41, 0x151);
  payload.insert(payload.end(), second_pmt.begin() + 12, second_pmt.end() - 4);
  input.pmt(section(2, 100, 1, 0, 0, payload));
  std::array<std::byte, 3> body{};
  input.section(carousel_test::dii(body, 16));
  Input other;
  Bytes bytes;
  for (auto byte : carousel_test::dii(body, 16))
    bytes.push_back(std::to_integer<uint8_t>(byte));
  other.add(0x151, bytes);
  feed(input.a.get(), other, input.offset);
  input.offset += other.bytes.size();
  process(input.b.get());
  auto baseline = input.read();
  const auto *view = kirino_broadcast_delta_view(baseline.get());
  CHECK_EQ(view->dii_count, 2);
  const auto *untouched = view->diis[1].modules;
  auto cursor = view->next_cursor;
  input.section(carousel_test::dii(body, 16, 2));
  auto changed = input.read(&cursor);
  view = kirino_broadcast_delta_view(changed.get());
  CHECK_EQ(view->dii_count, 1);
  CHECK_EQ(view->diis[0].component_tag, 0x40);
  auto full = input.read();
  CHECK(kirino_broadcast_delta_view(full.get())->diis[1].modules == untouched);
  cursor = view->next_cursor;
  input.b->note_gap(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  process(input.b.get());
  auto gap = input.read(&cursor);
  CHECK(kirino_broadcast_delta_view(gap.get())->resync_required);
  CHECK_EQ(kirino_broadcast_delta_view(gap.get())->dii_count, 0);
  full = input.read();
  view = kirino_broadcast_delta_view(full.get());
  CHECK_EQ(view->dii_count, 2);
  CHECK(!view->diis[0].has_dii);
  CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_STALE);
}

static void valid_unknown_size_dii_clears_prior_faults() {
  const std::array faults{KIRINO_ACQUISITION_REASON_INCOMPLETE, KIRINO_ACQUISITION_REASON_INVALID,
                          KIRINO_ACQUISITION_REASON_LIMIT};
  std::array<std::byte, 3> body{};
  const auto wire = carousel_test::dii(body, 16, 1, {}, 0);
  bool all_recovered = true;
  bool all_changes_reported = true;
  for (const auto fault : faults) {
    DIIInput input;
    input.section(wire);
    auto held = input.read();
    const auto *view = kirino_broadcast_delta_view(held.get());
    CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_AVAILABLE);
    const auto revision = view->diis[0].content_revision;
    if (fault == KIRINO_ACQUISITION_REASON_INCOMPLETE) {
      input.b->note_gap(fault);
      process(input.b.get());
      Input headers;
      for (auto pid : {0, 0x100, 0x11})
        headers.cc[pid] = 1;
      headers.add(0, pat());
      headers.add(0x100, data_pmt());
      headers.add(0x11, sdt());
      feed(input.a.get(), headers, input.offset);
      input.offset += headers.bytes.size();
      process(input.b.get());
    } else if (fault == KIRINO_ACQUISITION_REASON_INVALID) {
      input.section(carousel_test::dii(body, 0, 1, {}, 0));
    } else {
      input.queue(wire);
      auto budget = input.b->budget;
      auto pressure = budget->reserve(budget->max_bytes() - budget->retained_bytes());
      process(input.b.get());
    }
    auto failed = input.read();
    view = kirino_broadcast_delta_view(failed.get());
    CHECK_EQ(view->dii_count, 1);
    CHECK_EQ(view->diis[0].acquisition.state, KIRINO_ACQUISITION_STALE);
    CHECK(view->diis[0].acquisition.reasons & fault);
    auto cursor = view->next_cursor;
    input.section(wire);
    auto changed = input.read(&cursor);
    const auto changed_count = kirino_broadcast_delta_view(changed.get())->dii_count;
    all_changes_reported &= changed_count == 1;
    auto recovered = input.read();
    view = kirino_broadcast_delta_view(recovered.get());
    CHECK_EQ(view->dii_count, 1);
    const auto &dii = view->diis[0];
    const bool available =
        dii.acquisition.state == KIRINO_ACQUISITION_AVAILABLE && dii.acquisition.reasons == 0;
    if (!available)
      std::cerr << "unknown-size DII recovery after reason " << fault
                << ": state=" << dii.acquisition.state << " reasons=" << dii.acquisition.reasons
                << " delta_count=" << changed_count
                << ", expected AVAILABLE=" << KIRINO_ACQUISITION_AVAILABLE << " reasons=0\n";
    all_recovered &= available;
    CHECK(dii.has_dii);
    CHECK_EQ(dii.module_count, 1);
    CHECK_EQ(dii.modules[0].declared_size, 0);
    if (fault != KIRINO_ACQUISITION_REASON_INCOMPLETE)
      CHECK_EQ(dii.content_revision, revision);
    auto full = input.read();
    CHECK(kirino_broadcast_delta_view(full.get())->diis[0].modules == dii.modules);
    CHECK_EQ(kirino_broadcast_delta_view(held.get())->diis[0].acquisition.state,
             KIRINO_ACQUISITION_AVAILABLE);
    cursor = view->next_cursor;
    input.section(wire);
    auto duplicate = input.read(&cursor);
    CHECK_EQ(kirino_broadcast_delta_view(duplicate.get())->dii_count, 0);
  }
  CHECK(all_recovered);
  CHECK(all_changes_reported);
}

static void transaction_only_update_keeps_members_with_their_dii() {
  DIIInput input;
  std::array<std::byte, 3> body{std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
  std::array<carousel_test::ModuleFixture, 1> members{{{7, body, 1, {}, 3}}};
  input.section(carousel_test::dii_multi(members, 16, {}, 0x20000001, 0x80000005));
  input.section(carousel_test::ddb(0, body));
  auto before = input.read();
  auto key = kirino_broadcast_delta_view(before.get())->diis[0].modules[0].key;
  input.section(carousel_test::dii_multi(members, 16, {}, 0x20000001, 0x80000009));
  auto after = input.read();
  const auto *view = kirino_broadcast_delta_view(after.get());
  CHECK_EQ(view->diis[0].transaction_id, 0x80000009u);
  CHECK_EQ(view->diis[0].modules[0].key.transaction_id, 0x80000009u);
  CHECK_EQ(view->diis[0].modules[0].key.module_revision, key.module_revision);
  CHECK_EQ(view->module_count, 1);
  CHECK_EQ(view->modules[0].state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
  CHECK_EQ(view->modules[0].key.transaction_id, 0x80000009u);
  KirinoModuleResult held{};
  CHECK_EQ(kirino_broadcast_acquire_module(input.b.get(), &key, &held), KIRINO_OK);
  CHECK_EQ(held.state, KIRINO_BROADCAST_ACCESS_AVAILABLE);
  kirino_module_bundle_release(held.bundle);
}

int main() {
  empty_dii_is_not_unobserved();
  pending_roster_sizes_flags_and_semantic_updates();
  ddb_does_not_change_accepted_dii();
  rejected_dii_and_component_removal();
  owned_roster_survives_producer_and_budget_retries();
  failed_dii_staging_withdraws_currentness_and_recovers();
  deltas_touch_one_complete_component_and_gaps_require_full_read();
  valid_unknown_size_dii_clears_prior_faults();
  transaction_only_update_keeps_members_with_their_dii();
  std::cout << "broadcast_dii: 9/9 passed\n";
}
