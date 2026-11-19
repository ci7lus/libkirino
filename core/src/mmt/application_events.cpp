// SPDX-License-Identifier: MPL-2.0
#include "application_events.hpp"
#include "api/status_boundary.hpp"
#include "mmt/context.hpp"
#include "mmt/provider_context.hpp"

namespace kirino::mmt {
namespace {
size_t region_count(const aribtlv::LayoutConfiguration &source) {
  size_t count = 0;
  for (const auto &device : source.devices)
    count += device.regions.size();
  return count;
}
} // namespace

size_t ApplicationLayout::retained_bytes(const aribtlv::LayoutConfiguration &source) {
  return sizeof(ApplicationLayout) + 2 * sizeof(void *) +
         source.devices.size() * sizeof(KirinoMMTApplicationLayoutDeviceView) +
         region_count(source) * sizeof(KirinoMMTApplicationLayoutRegionView);
}

ApplicationLayout::ApplicationLayout(std::shared_ptr<storage::RetainedBudget> budget,
                                     const aribtlv::LayoutConfiguration &source,
                                     KirinoObservationID observation, KirinoServiceID service,
                                     uint64_t generation, uint64_t incarnation)
    : lease(std::move(budget), retained_bytes(source)),
      devices(std::make_unique<KirinoMMTApplicationLayoutDeviceView[]>(source.devices.size())),
      regions(std::make_unique<KirinoMMTApplicationLayoutRegionView[]>(region_count(source))) {
  view = {observation,
          service,
          context_view(from_provider(source.context)),
          source.source_packet_id,
          source.version,
          generation,
          incarnation,
          source.input_end_offset,
          devices.get(),
          source.devices.size(),
          source.background_color_rgb.has_value(),
          source.background_color_rgb.value_or(0)};
  size_t index = 0, region = 0;
  for (const auto &device : source.devices) {
    devices[index++] = {device.layout_number, device.device_id, regions.get() + region,
                        device.regions.size()};
    for (const auto &r : device.regions)
      regions[region++] = {r.region_number,    r.left_top_pos_x,   r.left_top_pos_y,
                           r.right_down_pos_x, r.right_down_pos_y, r.layer_order};
  }
}
} // namespace kirino::mmt
