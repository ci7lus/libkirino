// SPDX-License-Identifier: MPL-2.0
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <kirino/caption.h>
#include <kirino/demux.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
struct File {
  int fd = -1;
  uint64_t length = 0, offset = 0, limit = 0;
  bool limited = false;
  std::atomic<bool> cancelled{false};

  ~File() {
    if (fd >= 0)
      close(fd);
  }
};

KirinoSourceInfo info(void *p) { return {true, false, true, static_cast<File *>(p)->length}; }

KirinoReadResult read(void *p, uint8_t *bytes, size_t capacity) {
  auto &f = *static_cast<File *>(p);
  if (f.cancelled)
    return {KIRINO_CANCELLED, 0, f.offset};
  if (f.offset >= f.length)
    return {KIRINO_END, 0, f.offset};
  if (f.offset >= f.limit) {
    f.limited = true;
    return {KIRINO_END, 0, f.offset};
  }
  auto count = std::min<uint64_t>(capacity, std::min(f.length, f.limit) - f.offset);
  auto n = pread(f.fd, bytes, size_t(count), off_t(f.offset));
  if (n < 0)
    return {KIRINO_IO_ERROR, 0, f.offset};
  auto offset = f.offset;
  f.offset += uint64_t(n);
  return {n ? KIRINO_OK : KIRINO_END, size_t(n), offset};
}

void cancel(void *p) { static_cast<File *>(p)->cancelled = true; }

void reference(void *) {}

uint64_t number(const std::string &s) {
  uint64_t n = 0;
  const auto parsed = std::from_chars(s.data(), s.data() + s.size(), n);
  if (parsed.ec != std::errc{} || parsed.ptr != s.data() + s.size() || !n)
    throw std::runtime_error("invalid number");
  return n;
}

bool pixels(const KirinoCaptionImageView &v) {
  for (size_t i = 0; i < v.region_count; ++i) {
    const auto &r = v.regions[i];
    for (int y = 0; y < r.height; ++y)
      for (int x = 0; x < r.width; ++x)
        if (r.x + x >= 0 && r.y + y >= 0 && r.x + x < v.width && r.y + y < v.height &&
            r.rgba[y * r.stride + x * 4 + 3])
          return true;
  }
  return false;
}
} // namespace

int main(int argc, char **argv) {
  try {
    std::string input, report;
    uint64_t sid = 0, limit = 0;
    for (int i = 1; i < argc; i += 2) {
      if (i + 1 == argc)
        throw std::runtime_error("missing value");
      const std::string key = argv[i], value = argv[i + 1];
      if (key == "--input" && input.empty())
        input = value;
      else if (key == "--report" && report.empty())
        report = value;
      else if (key == "--service-id" && !sid)
        sid = number(value);
      else if (key == "--max-bytes" && !limit)
        limit = number(value);
      else
        throw std::runtime_error("invalid arguments");
    }
    if (input.empty() || report.empty() || !limit || !sid || sid > 65535)
      throw std::runtime_error("missing arguments");
    File file;
    file.limit = limit;
    file.fd = open(input.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st{};
    if (file.fd < 0 || fstat(file.fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
      throw std::runtime_error("input open failed");
    file.length = uint64_t(st.st_size);
    std::unique_ptr<FILE, decltype(&fclose)> output(fopen(report.c_str(), "wx"), fclose);
    if (!output)
      throw std::runtime_error("report creation failed");
    KirinoSource source{&file, info, read, nullptr, cancel, reference, reference};
    KirinoDemuxConfig dc{};
    if (sid)
      dc.selection = {KIRINO_SERVICE_TS, {.ts_service_id = uint16_t(sid)}};
    dc.max_prepare_bytes = limit;
    dc.inspection = KIRINO_INSPECTION_PLAYBACK;
    KirinoDemux *raw = nullptr;
    auto status = kirino_demux_open(&source, &dc, &raw);
    std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
    std::unique_ptr<KirinoCaption, decltype(&kirino_caption_destroy)> caption(
        nullptr, kirino_caption_destroy);
    std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer(
        nullptr, kirino_caption_renderer_destroy);
    KirinoCaptionConfig active{};
    uint64_t audio = 0, video = 0, packets = 0, documents = 0, serial = 0, rejected = 0;
    bool management = false, raster = false, eof = false;
    int64_t first_pts = 0;
    int32_t first_scale = 0;
    while (status == KIRINO_OK) {
      KirinoPacket *packet_raw = nullptr;
      status = kirino_demux_next(demux.get(), &packet_raw);
      std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(packet_raw,
                                                                             kirino_packet_release);
      if (status != KIRINO_OK) {
        eof = status == KIRINO_END;
        break;
      }
      const auto &p = *kirino_packet_view(packet.get());
      if (p.codec == KIRINO_CODEC_AAC)
        ++audio;
      if (p.codec == KIRINO_CODEC_H264 || p.codec == KIRINO_CODEC_MPEG2VIDEO)
        ++video;
      if (p.codec != KIRINO_CODEC_ARIB_CAPTION)
        continue;
      KirinoMediaCatalog *catalog_raw = nullptr;
      if (kirino_demux_media_catalog(demux.get(), &catalog_raw) != KIRINO_OK) {
        ++rejected;
        continue;
      }
      std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> catalog(
          catalog_raw, kirino_media_catalog_release);
      const auto &c = *kirino_media_catalog_view(catalog.get());
      for (size_t i = 0; i < c.track_count; ++i) {
        const auto &track = c.tracks[i];
        if (track.transport.kind != KIRINO_TRANSPORT_TS ||
            track.transport.value.ts.service_id != sid || track.id.value != p.track.value ||
            track.id.source.value != p.track.source.value ||
            track.caption_profile != KIRINO_CAPTION_PROFILE_C ||
            track.caption_plane != KIRINO_CAPTION_PLANE_CAPTION)
          continue;
        if (!caption || active.epoch != p.epoch || active.component.value != track.id.value ||
            active.observation.acquisition_epoch != c.observation.acquisition_epoch) {
          active = {};
          active.format = KIRINO_CAPTION_FORMAT_B24;
          active.profile = track.caption_profile;
          active.plane = track.caption_plane;
          active.source = c.source;
          active.observation = c.observation;
          active.component = track.id;
          active.epoch = p.epoch;
          active.has_caption_timing = track.has_caption_timing;
          active.caption_timing = track.caption_timing;
          KirinoCaption *next = nullptr;
          if (kirino_caption_create(&active, &next) != KIRINO_OK) {
            ++rejected;
            break;
          }
          caption.reset(next);
          serial = 0;
        }
        ++packets;
        if (kirino_caption_feed_at(caption.get(), packet.get(), nullptr) != KIRINO_OK) {
          ++rejected;
          break;
        }
        if (!p.pts.valid)
          break;
        KirinoCaptionSnapshot *snapshot_raw = nullptr;
        if (kirino_caption_select(caption.get(), nullptr, p.pts, &snapshot_raw) != KIRINO_OK) {
          ++rejected;
          break;
        }
        std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> snapshot(
            snapshot_raw, kirino_caption_snapshot_release);
        const auto &v = *kirino_caption_snapshot_view(snapshot.get());
        management |= v.management_observed;
        if (v.state == KIRINO_CAPTION_AVAILABLE && v.document_serial != serial) {
          serial = v.document_serial;
          ++documents;
          if (!first_scale) {
            first_pts = v.start.value;
            first_scale = v.start.timescale;
          }
          if (!renderer) {
            KirinoCaptionRenderer *r = nullptr;
            if (kirino_caption_renderer_create(nullptr, &r) == KIRINO_OK)
              renderer.reset(r);
          }
          if (renderer && !raster) {
            KirinoCaptionRenderRequest request{};
            request.width = 640;
            request.height = 360;
            KirinoCaptionImage *image_raw = nullptr;
            if (kirino_caption_snapshot_render(renderer.get(), snapshot.get(), &request,
                                               &image_raw) == KIRINO_OK) {
              std::unique_ptr<KirinoCaptionImage, decltype(&kirino_caption_image_release)> image(
                  image_raw, kirino_caption_image_release);
              raster |= pixels(*kirino_caption_image_view(image.get()));
            } else
              ++rejected;
          }
        }
        if (kirino_caption_advance(caption.get(), p.pts) != KIRINO_OK)
          ++rejected;
        break;
      }
    }
    const bool complete = eof && !file.limited && documents && raster && !rejected;
    fprintf(output.get(),
            "{\"status\":\"%s\",\"service_id\":%llu,\"caption_profile\":%u,\"source_bytes\":%llu,"
            "\"byte_limit_reached\":%s,\"eof\":%s,\"management_observed\":%s,\"caption_packets\":%"
            "llu,\"caption_documents\":%llu,\"raster_has_pixels\":%s,\"rejected\":%llu,\"video_"
            "packets\":%llu,\"audio_packets\":%llu,\"first_caption_pts\":%lld,\"first_caption_"
            "timescale\":%d,\"terminal_status\":%u}\n",
            complete ? "completed" : "incomplete", (unsigned long long)sid,
            unsigned(active.profile), (unsigned long long)file.offset,
            file.limited ? "true" : "false", eof ? "true" : "false", management ? "true" : "false",
            (unsigned long long)packets, (unsigned long long)documents, raster ? "true" : "false",
            (unsigned long long)rejected, (unsigned long long)video, (unsigned long long)audio,
            (long long)first_pts, first_scale, unsigned(status));
    if (fflush(output.get()) || ferror(output.get()))
      return 2;
    return complete ? 0 : 3;
  } catch (const std::exception &) {
    fputs("One Seg probe failed\n", stderr);
    return 2;
  }
}
