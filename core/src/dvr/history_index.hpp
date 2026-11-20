// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include <optional>
#include <span>
#include <utility>

namespace kirino::dvr {
// The access point a reader starts from and its retained restart range.
struct EntryPoint {
  KirinoDVRPosition position;
  uint64_t bootstrap_begin, end_offset;
  KirinoDVRClockBinding clock;
};

// Transport-specific history index. The byte ring, leases, window and reader
// lifetimes are shared; framing, bootstrap and positions differ per transport.
class HistoryIndex {
public:
  virtual ~HistoryIndex() = default;
  virtual KirinoDVRTransport transport() const noexcept = 0;
  virtual size_t resident_bytes() const = 0;
  virtual void trim(uint64_t retained_begin) noexcept = 0;
  virtual void protect_window(bool) = 0;
  virtual uint64_t revision() const = 0;
  virtual size_t visit_ranges(uint64_t begin, uint64_t end, void *context,
                              void (*emit)(void *, const KirinoDVRRange &)) const = 0;
  // The end offset of an indexed position, if it is still indexed.
  virtual std::optional<uint64_t> position_end(const KirinoDVRPosition &, uint64_t begin,
                                               uint64_t end) const = 0;
  // The latest playable access point at or before the position whose
  // bootstrap and access unit lie inside [begin, end).
  virtual std::optional<EntryPoint> entry(const KirinoDVRPosition &, uint64_t begin,
                                          uint64_t end) const = 0;
  // Whether media at or after the position was observed before end.
  virtual bool observed_from(const KirinoDVRPosition &, uint64_t end) const = 0;
  virtual uint64_t boundary_end(KirinoServiceID, uint64_t epoch, uint64_t end) const = 0;
  virtual std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>>
  selected_edge(const KirinoDVRPlaybackSelection &, uint64_t begin, uint64_t end) const = 0;
  virtual uint64_t playable_end(uint64_t begin, uint64_t end) const = 0;
  virtual std::optional<KirinoDVRPosition> resolve(const KirinoDVRSourcePosition &, bool normalized,
                                                   uint64_t begin, uint64_t end) const = 0;

  size_t range_count(uint64_t begin = 0, uint64_t end = UINT64_MAX) const {
    return visit_ranges(begin, end, nullptr, nullptr);
  }

  void copy_ranges(uint64_t begin, uint64_t end, std::span<KirinoDVRRange>) const;
};

// Exact rational comparison; both times must be valid with positive timescales.
inline int compare_time(KirinoTime a, KirinoTime b) noexcept {
  const auto left = __int128(a.value) * b.timescale, right = __int128(b.value) * a.timescale;
  return left < right ? -1 : left > right ? 1 : 0;
}

// The time of a position on its transport's clock.
inline KirinoTime position_time(const KirinoDVRPosition &p) noexcept {
  if (p.transport == KIRINO_DVR_TRANSPORT_TLV)
    return {p.tlv.pts, p.timescale, p.timeline_epoch, true};
  return {p.ts.pts90k, 90000, p.timeline_epoch, true};
}
} // namespace kirino::dvr
