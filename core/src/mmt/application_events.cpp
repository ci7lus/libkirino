// SPDX-License-Identifier: MPL-2.0
#include "application_events.hpp"
#include "api/status_boundary.hpp"
#include "mmt/context.hpp"
#include "mmt/provider_context.hpp"
#include <cstring>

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

ApplicationNotification::ApplicationNotification(std::shared_ptr<storage::RetainedBudget> budget,
                                                 const aribtlv::StreamEvent &source,
                                                 KirinoMMTApplicationSignalReceipt receipt)
    : lease(std::move(budget), retained_bytes(source.private_data.size())),
      kind(source.npt_reference_message ? KIRINO_MMT_APPLICATION_NPT_REFERENCE
                                        : KIRINO_MMT_APPLICATION_EVENT) {
  if (source.npt_reference_message) {
    reference = {receipt,
                 source.utc_reference.value(),
                 source.npt_reference.value(),
                 source.npt_scale,
                 source.npt_leap_indicator,
                 source.npt_scale == 3 && source.npt_leap_indicator != 3 ? KIRINO_OK
                                                                         : KIRINO_UNSUPPORTED};
  } else {
    bytes = std::make_unique<uint8_t[]>(source.private_data.size());
    if (!source.private_data.empty())
      std::memcpy(bytes.get(), source.private_data.data(), source.private_data.size());
    event = {receipt,
             source.data_event_id,
             source.message_id,
             source.message_version,
             source.time_mode,
             source.message_type,
             source.message_group_id,
             source.raw_message_id,
             source.time_value,
             source.time_mode == 0 || source.time_mode == 2 ? KIRINO_OK : KIRINO_UNSUPPORTED,
             {bytes.get(), source.private_data.size()}};
  }
}

ApplicationNotification::ApplicationNotification(
    std::shared_ptr<storage::RetainedBudget> budget,
    const aribtlv::ViewerParticipationNotification &source,
    KirinoMMTApplicationSignalReceipt receipt)
    : lease(std::move(budget), retained_bytes()), kind(KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION),
      viewer{receipt, source.data_event_id, source.message_group_id} {}
} // namespace kirino::mmt
