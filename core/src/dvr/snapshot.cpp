// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "archive.hpp"
#include "transport_index.hpp"

std::unique_ptr<KirinoDVRSnapshot> KirinoDVR::snapshot(KirinoDVRWindowResult window) {
  const auto begin =
      store ? (window.state == KIRINO_DVR_ROLLING ? store->begin()
                                                  : std::max(store->begin(), window.begin_offset))
            : 0;
  const auto end =
      store ? (window.state == KIRINO_DVR_ROLLING ? store->end()
                                                  : std::min(store->end(), window.limit_offset))
            : 0;
  if (index && window.state == KIRINO_DVR_ACTIVE)
    window.playable_end = index->playable_end(begin, end);
  auto count = index ? index->range_count(begin, end) : 0;
  if (count > (SIZE_MAX - sizeof(KirinoDVRSnapshot)) / sizeof(KirinoDVRRange))
    throw kirino::api::Error{KIRINO_LIMIT};
  auto bytes = sizeof(KirinoDVRSnapshot) + count * sizeof(KirinoDVRRange);
  auto parent = budget->reserve(bytes);
  auto quota = snapshots->reserve(bytes);
  auto ranges = count ? std::make_unique<KirinoDVRRange[]>(count) : nullptr;
  if (index)
    index->copy_ranges(begin, end, {ranges.get(), count});
  auto snapshot = std::make_unique<KirinoDVRSnapshot>();
  snapshot->parent_lease = std::move(parent);
  snapshot->snapshot_lease = std::move(quota);
  snapshot->ranges = std::move(ranges);

  snapshot->view = {id,
                    kirino_source_identity_id(identity),
                    index ? index->revision() : 0,
                    begin,
                    end,
                    snapshot->ranges.get(),
                    count,
                    window.state == KIRINO_DVR_ROLLING ? reason : window.reason,
                    finished,
                    budget->storage() + (index ? index->resident_bytes() : 0),
                    budget->used(),
                    budget->peak(),
                    window,
                    bool(store)};
  return snapshot;
}
