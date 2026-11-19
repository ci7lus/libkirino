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
} // namespace

int main() {
  try {
    layout_update_retraction_and_route();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
