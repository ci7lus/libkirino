// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <kirino/broadcast.h>

namespace kirino::broadcast {
inline KirinoBroadcastLimits normalize_limits(KirinoBroadcastLimits l) {
#define DEFAULT(name, value)                                                                       \
  if (!l.name)                                                                                     \
  l.name = value
  DEFAULT(max_retained_bytes, 64 * 1024 * 1024);
  DEFAULT(max_handles, 128);
  DEFAULT(max_ingress_sections, 2048);
  DEFAULT(max_ingress_bytes, 4 * 1024 * 1024);
  DEFAULT(max_process_sections, 32);
  DEFAULT(max_services, 16);
  DEFAULT(max_components, 64);
  DEFAULT(max_modules, 256);
  DEFAULT(max_blocks_per_module, 4096);
  DEFAULT(max_wire_module_bytes, 4 * 1024 * 1024);
  DEFAULT(max_expanded_module_bytes, 4 * 1024 * 1024);
  DEFAULT(max_metadata_bytes, 8 * 1024 * 1024);
  DEFAULT(max_resources, 4096);
  DEFAULT(max_module_resources, 1024);
  DEFAULT(max_multipart_depth, 8);
  DEFAULT(max_raw_sections, 512);
  DEFAULT(max_raw_bytes, 2 * 1024 * 1024);
  DEFAULT(max_raw_page_sections, 64);
  DEFAULT(max_raw_page_bytes, 256 * 1024);
  DEFAULT(max_events, 2048);
  DEFAULT(max_event_bytes, 2 * 1024 * 1024);
  DEFAULT(max_dedupe_records, 2048);
  DEFAULT(max_dedupe_bytes, 2 * 1024 * 1024);
  DEFAULT(max_changes, 256);
  DEFAULT(max_reservations, 8);
  DEFAULT(max_waiters, 8);
  DEFAULT(max_copied_bytes, 16 * 1024 * 1024);
  DEFAULT(max_subscribers, 8);
  DEFAULT(max_subscriber_events, 256);
  DEFAULT(max_subscriber_bytes, 256 * 1024);
#undef DEFAULT
  if (l.max_changes > 65536 || l.max_services > 16 || l.max_components > 64 ||
      l.max_ingress_sections > 65536 || l.max_modules > 65536 || l.max_blocks_per_module > 65536 ||
      l.max_raw_page_sections > 65536 || l.max_services > SIZE_MAX / 1024 ||
      l.max_components > SIZE_MAX / (sizeof(KirinoBroadcastComponentView) + 256))
    throw kirino::api::Error{KIRINO_LIMIT};
  return l;
}
} // namespace kirino::broadcast
