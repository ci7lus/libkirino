// SPDX-License-Identifier: MPL-2.0
#include "demux_internal.hpp"
#include "si/si_internal.hpp"
#include <algorithm>
#include <climits>

KirinoStatus KirinoDemux::begin_byte_preroll(uint64_t extra_bytes, bool already_positioned,
                                             uint64_t &read_limit) {
  // MMT needs to acquire the TLV context and a random access point again.
  const auto recovery = mmt ? std::max(config.max_recovery_bytes, config.max_prepare_bytes)
                            : config.max_recovery_bytes;
  if (extra_bytes > UINT64_MAX - recovery)
    return KIRINO_INVALID_DATA;
  read_limit = recovery + extra_bytes;
  byte_seek_preroll = true;
  byte_seek_allowance = extra_bytes;
  if (already_positioned && !mmt) {
    timing.sought = true;
    io.begin_byte_seek(read_limit, config.max_recovery_milliseconds);
  }
  return KIRINO_OK;
}

KirinoStatus KirinoDemux::seek_byte(uint64_t requested, KirinoByteSeekResult *out,
                                    std::optional<uint64_t> ts_preroll) {
  if (mmt)
    return out ? mmt->seek_byte(requested, *out) : KIRINO_INVALID_DATA;
  const auto info = io.info();
  if (io.interrupted())
    return io.status();
  if (!info.finite || !info.seekable || !info.length_known || !info.length ||
      !io.full_resource_coordinates() || config.inspection == KIRINO_INSPECTION_HEADERS_ONLY)
    return KIRINO_UNSUPPORTED;
  if (requested >= info.length || requested > uint64_t(INT64_MAX) ||
      info.length > uint64_t(INT64_MAX))
    return KIRINO_INVALID_DATA;
  const auto maximum = kirino::demux::byte_seek_preroll(config.max_recovery_bytes);
  const auto preroll = std::min(ts_preroll.value_or(maximum), maximum);
  const auto begin = requested - std::min(requested, preroll);
  io.begin_byte_seek(config.max_recovery_bytes + byte_seek_allowance,
                     config.max_recovery_milliseconds);

  struct BudgetEnd {
    KirinoDemux &demux;

    ~BudgetEnd() {
      if (!demux.byte_seek_preroll)
        demux.io.end_byte_seek();
    }
  } budget{*this};

  const auto count = io.seek_count();
  // direct bypasses AVIO's buffered seek so a Range failure cannot hide behind
  // a successful move inside the old buffer. This is a public AVIO setting.
  const auto direct = avio->direct;
  avio->direct = 1;
  io.programs()->preparing_programs = true;
  const auto rc = av_seek_frame(format, -1, int64_t(begin), AVSEEK_FLAG_BYTE);
  avio->direct = direct;
  if (io.last_seek_status() != KIRINO_OK)
    return io.last_seek_status();
  if (rc < 0)
    return error(rc);
  const auto moved = avio_tell(avio);
  if (io.seek_count() == count || moved < 0 || uint64_t(moved) != io.logical_position() ||
      uint64_t(moved) != io.physical_cursor())
    return KIRINO_IO_ERROR;
  timing.sought = true;
  avformat_flush(format);
  io.seek_completed();
  invalidate_seek();
  KirinoPacket *first = nullptr;
  const auto status = read_packet(&first);
  if (status != KIRINO_OK)
    return status;
  pending.reset(first);
  auto *catalog = media_catalog();
  kirino_media_catalog_release(catalog);
  io.programs()->preparing_programs = false;
  io.programs()->initial_programs.clear();
  *out = {requested, uint64_t(moved), first->view.pts.valid ? first->view.pts : first->view.dts};
  return KIRINO_OK;
}
