// SPDX-License-Identifier: MPL-2.0
#include "mmt_application_input.hpp"
#include <iostream>

namespace {
using namespace mmt_application_test;

Bytes layout(uint8_t version, std::optional<uint32_t> rgb) {
  Bytes body{1, 2, 0, 2, 0, 0, 0, 100, 100, 0, 1, 10, 20, 90, 80, 3};
  if (rgb)
    descriptor(body, 0x8002, {uint8_t(*rgb >> 16), uint8_t(*rgb >> 8), uint8_t(*rgb)});
  Bytes table{0x81, version};
  append_u16(table, body.size());
  append(table, body);
  return mmt_package_fixture::pa(table);
}

void layout_update_retraction_and_route() {
  Input input;
  auto data = create();
  input.attach(data);
  input.route();
  const auto baseline = read(data);
  auto cursor = view(baseline).next;
  input.feed(signal(80, layout(255, 0), mpt_packet, 2));
  input.feed(signal(81, layout(255, 0), other_mpt_packet));
  CHECK_EQ(kirino_mmt_application_page_view(read(data).get())->baseline.layout, nullptr);
  input.feed(signal(82, layout(255, 0), mpt_packet));
  const auto held = read(data, &cursor);
  CHECK_EQ(view(held).change_count, 1u);
  CHECK_EQ(view(held).changes[0].kind, KIRINO_MMT_APPLICATION_LAYOUT);
  const auto &old = *view(held).changes[0].state.layout;
  CHECK(old.has_background_color);
  CHECK_EQ(old.background_color_rgb, 0u);
  CHECK_EQ(old.device_count, 1u);
  CHECK_EQ(old.devices[0].region_count, 2u);
  CHECK_EQ(old.devices[0].regions[1].left_top_pos_y, 20);
  cursor = view(held).next;
  input.feed(signal(83, layout(255, 0), mpt_packet));
  read(data, &cursor, KIRINO_AGAIN);
  input.feed(signal(84, layout(0, {}), mpt_packet));
  const auto next = read(data, &cursor);
  CHECK(!view(next).changes[0].state.layout->has_background_color);
  CHECK(view(next).changes[0].state.layout->incarnation != old.incarnation);
  CHECK(old.has_background_color);
  input.feed(signal(85, mpt({}, 9), mpt_packet));
  CHECK(!view(read(data)).baseline.layout);
  CHECK_EQ(old.devices[0].regions[1].layer_order, 3);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(input.analysis.get(), nullptr, {}), KIRINO_OK);
  input.attach(data);
  input.route();
  input.feed(signal(86, layout(0, {}), mpt_packet));
  CHECK(view(read(data)).baseline.layout);
}

void event_receipts_reference_only_and_deduplication() {
  Input input;
  auto data = create();
  input.attach(data);
  input.feed(signal(90, mpt(event_declaration(), 9), mpt_packet));
  auto cursor = view(read(data)).next;
  input.feed(signal(1, event_message(31), other_dt_packet));
  input.feed(signal(2, event_message(31, 0, 0, 3, false), event_packet));
  auto broken = event_message(31);
  broken.back() ^= 1;
  input.feed(signal(3, broken, event_packet));
  read(data, &cursor, KIRINO_AGAIN);
  auto event_wire = signal(4, event_message(31, 0, 0, 1024), event_packet);
  const auto event_end = input.offset + event_wire.size();
  input.feed(std::move(event_wire));
  const auto event = read(data, &cursor);
  CHECK_EQ(view(event).change_count, 1u);
  const auto &e = *view(event).changes[0].event;
  CHECK_EQ(e.receipt.tag, 40);
  CHECK_EQ(e.receipt.completion_offset, event_end);
  CHECK_EQ(e.private_data.size, 1024u);
  CHECK_EQ(e.message_id, 7);
  CHECK_EQ(e.message_version, 31);
  CHECK_EQ(e.support_status, KIRINO_OK);
  cursor = view(event).next;
  input.feed(signal(5, event_message(31), event_packet));
  read(data, &cursor, KIRINO_AGAIN);
  input.feed(signal(6, npt_reference(0), reference_packet));
  const auto reference = read(data, &cursor);
  CHECK_EQ(view(reference).change_count, 1u);
  const auto &r = *view(reference).changes[0].npt_reference;
  CHECK_EQ(r.receipt.tag, 41);
  CHECK_EQ(r.utc, uint64_t(200) << 32);
  CHECK_EQ(r.npt, uint64_t(10) << 32);
  CHECK_EQ(r.scale, 3);
  cursor = view(reference).next;
  input.feed(signal(7, emt(0, 0xf00, {}), viewer_packet));
  const auto viewer = read(data, &cursor);
  CHECK_EQ(view(viewer).changes[0].kind, KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION);
  CHECK(view(viewer).changes[0].viewer);
  CHECK(!view(viewer).changes[0].event);
  cursor = view(viewer).next;
  input.feed(signal(8, event_message(0, 1), event_packet));
  const auto unsupported = read(data, &cursor);
  CHECK_EQ(view(unsupported).changes[0].event->support_status, KIRINO_UNSUPPORTED);
  cursor = view(unsupported).next;
  input.feed(signal(9, npt_reference(1, 1), reference_packet));
  const auto unsupported_reference = read(data, &cursor);
  CHECK_EQ(view(unsupported_reference).changes[0].npt_reference->support_status,
           KIRINO_UNSUPPORTED);
  cursor = view(unsupported_reference).next;
  input.feed(signal(10, event_message(1, 0, 0, 1025), event_packet));
  read(data, &cursor, KIRINO_AGAIN);
  CHECK_EQ(e.private_data.data[0], 0xa5);
  auto resolution = event_declaration();
  resolution[4] = 0x2f;
  input.feed(signal(13, mpt(resolution, 10), mpt_packet));
  cursor = view(read(data)).next;
  input.feed(signal(14, event_message(0), event_packet));
  read(data, &cursor, KIRINO_AGAIN);
  input.feed(signal(15, mpt(declaration(), 11), mpt_packet));
  cursor = view(read(data)).next;
  input.feed(signal(12, event_message(2), event_packet));
  read(data, &cursor, KIRINO_AGAIN);
}

void event_versions_wrap_and_overflow() {
  Input input;
  auto data = create();
  input.attach(data);
  input.feed(signal(90, mpt(event_declaration(), 9), mpt_packet));
  const auto cursor = view(read(data)).next;
  for (unsigned i = 0; i != 65; ++i)
    input.feed(signal(100 + i, event_message(i & 31), event_packet));
  const auto gap = read(data, &cursor);
  CHECK_EQ(view(gap).kind, KIRINO_MMT_APPLICATION_GAP);
  CHECK_EQ(view(gap).gap, KIRINO_MMT_APPLICATION_HISTORY_LOST);
  const auto baseline = read(data);
  CHECK_EQ(view(baseline).next.sequence, cursor.sequence + 65);
  auto next = view(baseline).next;
  input.feed(signal(200, event_message(0), viewer_packet));
  const auto other = read(data, &next);
  CHECK_EQ(view(other).change_count, 1u);
  CHECK_EQ(view(other).changes[0].event->receipt.tag, 42);
}
} // namespace

int main() {
  try {
    layout_update_retraction_and_route();
    event_receipts_reference_only_and_deduplication();
    event_versions_wrap_and_overflow();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
