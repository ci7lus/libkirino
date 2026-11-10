// SPDX-License-Identifier: MPL-2.0
#include "analysis_internal.hpp"
#include "demux/catalog_metadata.hpp"
#include "demux/demux_internal.hpp"
#include <algorithm>
#include <climits>
#include <memory>
using namespace kirino::analysis;

namespace {
struct Inspector {
  std::unique_ptr<KirinoDemux> demux;
  KirinoAnalysisRunState observed{};
  std::array<KirinoDemux::StreamShape, 256> shapes{};
  size_t shape_count = 0;
  uint64_t si_revision = 0, audio_header_revision = 0;
  bool prepared = false;
  std::array<uint64_t, 256> seen_tracks{};
  bool probed_duration = false;

  KirinoStatus step_mmt(KirinoInput *input, KirinoAnalysis *analysis,
                        const KirinoAnalysisRequest &request, kirino::InputReader &reader) {
    if (!demux) {
      auto source = kirino_input_source(input);
      KirinoDemuxConfig c{};
      c.input = input;
      c.observer = analysis;
      c.selection = request.selection;
      c.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
      c.max_prepare_bytes = c.max_recovery_bytes = request.max_input_bytes;
      c.max_prepare_milliseconds = c.max_recovery_milliseconds = UINT32_MAX;
      demux = std::make_unique<KirinoDemux>(source, &c);
      demux->share_analysis_budget = true;
      demux->catalog_budget = analysis->budget();
      observed.media_backend_started = true;
      const auto status = demux->initialize();
      prepared = status == KIRINO_OK;
      if (prepared)
        refresh_mmt();
      return status;
    }
    KirinoPacket *packet = nullptr;
    const auto status = demux->mmt->next(&packet);
    if (status == KIRINO_OK) {
      const auto id = kirino_packet_view(packet)->track.value;
      kirino_packet_release(packet);
      auto slot = std::find(seen_tracks.begin(), seen_tracks.end(), id);
      if (slot == seen_tracks.end())
        slot = std::find(seen_tracks.begin(), seen_tracks.end(), 0);
      if (slot == seen_tracks.end()) {
        refresh_mmt();
        slot = std::find(seen_tracks.begin(), seen_tracks.end(), 0);
      }
      if (slot == seen_tracks.end())
        throw Limit{};
      *slot = id;
      refresh_mmt();
      if ((request.information & KIRINO_INFO_DURATION) && !probed_duration &&
          observed.codec_headers.state == KIRINO_ACQUISITION_AVAILABLE)
        return probe_mmt_duration(reader);
    } else if (status == KIRINO_END && (request.information & KIRINO_INFO_DURATION) &&
               !probed_duration) {
      const auto probed = probe_mmt_duration(reader);
      if (probed != KIRINO_OK)
        return probed;
    }
    return status;
  }

  KirinoStatus probe_mmt_duration(kirino::InputReader &reader) {
    probed_duration = true;
    const KirinoSource original{
        &reader,
        [](void *p) { return static_cast<kirino::InputReader *>(p)->info(); },
        [](void *p, uint8_t *bytes, size_t count) {
          return static_cast<kirino::InputReader *>(p)->read(bytes, count);
        },
        [](void *p, int64_t offset, KirinoSeekWhence whence) {
          return static_cast<kirino::InputReader *>(p)->seek(offset, whence);
        },
        [](void *p) { static_cast<kirino::InputReader *>(p)->cancel(); },
        [](void *) {},
        [](void *) {}};
    KirinoRecordingProbeConfig probe{};
    probe.source_consistency_checked = true;
    const auto info = original.info(original.context);
    KirinoSeekResult resume{KIRINO_OK, 0};
    if (info.seekable)
      resume = original.seek(original.context, 0, KIRINO_SEEK_CUR);
    if (resume.status != KIRINO_OK)
      return resume.status;
    if (info.seekable) {
      const auto head = original.seek(original.context, 0, KIRINO_SEEK_SET);
      if (head.status != KIRINO_OK)
        return head.status;
    }
    const auto result = kirino_demux_probe_time_info(demux.get(), &original, &probe);
    if (info.seekable) {
      const auto restored = original.seek(original.context, resume.actual_offset, KIRINO_SEEK_SET);
      if (restored.status != KIRINO_OK)
        return restored.status;
    }
    KirinoRecordingTimeInfo time{};
    kirino_demux_time_info(demux.get(), &time);
    if (time.revision != observed.recording_time.revision)
      ++observed.media_revision;
    observed.recording_time = time;
    observed.duration = {time.confidence != KIRINO_DURATION_UNKNOWN ? KIRINO_ACQUISITION_AVAILABLE
                         : !info.finite || !info.seekable           ? KIRINO_ACQUISITION_UNSUPPORTED
                                                                    : KIRINO_ACQUISITION_PARTIAL,
                         0};
    if (reader.interrupted())
      return reader.status();
    return result == KIRINO_SOURCE_CHANGED || result == KIRINO_CANCELLED ? result : KIRINO_OK;
  }

  void refresh_mmt() {
    KirinoMediaCatalog *raw = nullptr;
    if (kirino_demux_media_catalog(demux.get(), &raw) != KIRINO_OK)
      return;
    std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> owned(
        raw, kirino_media_catalog_release);
    const auto &view = *kirino_media_catalog_view(raw);
    for (auto &id : seen_tracks)
      if (id && std::none_of(view.tracks, view.tracks + view.track_count,
                             [&](const auto &t) { return t.id.value == id; }))
        id = 0;
    bool video = false, audio = false, video_seen = false, audio_seen = false, sized = true;
    size_t tracks = 0;
    for (size_t i = 0; i < view.track_count; ++i) {
      const auto &t = view.tracks[i];
      if (t.service.value != view.selected_service.value)
        continue;
      ++tracks;
      const bool seen =
          std::find(seen_tracks.begin(), seen_tracks.end(), t.id.value) != seen_tracks.end();
      if (t.kind == KIRINO_MEDIA_VIDEO) {
        video = true;
        video_seen |= seen;
        sized &= !seen || t.video.width > 0;
      } else if (t.kind == KIRINO_MEDIA_AUDIO) {
        audio = true;
        audio_seen |= seen;
      }
    }
    const KirinoAcquisitionItem track_item{
        tracks ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_ABSENT, 0};
    const KirinoAcquisitionItem header_item{
        !video && !audio                                            ? KIRINO_ACQUISITION_ABSENT
        : (!video || video_seen) && (!audio || audio_seen) && sized ? KIRINO_ACQUISITION_AVAILABLE
                                                                    : KIRINO_ACQUISITION_PARTIAL,
        0};
    if (track_item.state != observed.tracks.state ||
        header_item.state != observed.codec_headers.state)
      ++observed.media_revision;
    observed.tracks = track_item;
    observed.codec_headers = header_item;
  }

  KirinoStatus step(KirinoInput *input, KirinoAnalysis *analysis,
                    const KirinoAnalysisRequest &request, kirino::InputReader &reader) {
    if (analysis->mmt())
      return step_mmt(input, analysis, request, reader);
    KirinoStatus status;
    if (!demux) {
      auto source = kirino_input_source(input);
      KirinoDemuxConfig c{};
      c.input = input;
      c.observer = analysis;
      c.selection = request.selection;
      c.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
      c.max_prepare_bytes = std::max<uint64_t>(request.max_input_bytes, 32769);
      c.max_recovery_bytes = request.max_input_bytes;
      // The run's outer InputReader owns the absolute deadline. These inner
      // operation scopes cannot introduce another earlier timeout/cancel cause.
      c.max_prepare_milliseconds = c.max_recovery_milliseconds = UINT32_MAX;
      demux = std::make_unique<KirinoDemux>(source, &c);
      demux->timing_inspection = (request.information & KIRINO_INFO_DURATION) != 0;
      demux->share_analysis_budget = true;
      demux->catalog_budget = analysis->budget();
      demux->header_initial_packets = 1;
      observed.media_backend_started = true;
      status = demux->initialize();
      prepared = status == KIRINO_OK;
      if (!prepared)
        return status;
    } else
      status = demux->inspect_header_packet();
    demux->catalog_position = demux->io.physical_position(avio_tell(demux->avio));
    refresh();
    return demux->timing.media_ended ? KIRINO_END : status;
  }

  void refresh() {
    auto &d = *demux;
    bool changed =
        shape_count != d.format->nb_streams || audio_header_revision != d.audio_header_revision;
    audio_header_revision = d.audio_header_revision;
    if (d.format->nb_streams > shapes.size())
      throw Limit{};
    for (unsigned i = 0; i < d.format->nb_streams; ++i) {
      auto shape = kirino::catalog::stream_shape(*d.format->streams[i]);
      changed |= shapes[i] != shape;
      shapes[i] = shape;
    }
    shape_count = d.format->nb_streams;
    auto programs = d.io.programs();
    auto current = programs ? programs->media_content_revision : 0;
    changed |= si_revision != current;
    si_revision = current;
    auto time = d.recording_time_info();
    changed |= time.revision != observed.recording_time.revision;
    observed.recording_time = time;
    if (changed) {
      if (observed.media_revision == UINT64_MAX)
        throw Limit{};
      ++observed.media_revision;
    }
    AVProgram *selected = nullptr;
    for (unsigned i = 0; i < d.format->nb_programs; ++i)
      if (d.format->programs[i]->program_num == d.selected_service)
        selected = d.format->programs[i];
    if (!selected)
      return;
    observed.tracks = {
        selected->nb_stream_indexes ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_ABSENT, 0};
    bool av = false, complete = true, unsupported = false;
    for (unsigned i = 0; i < selected->nb_stream_indexes; ++i) {
      auto *s = d.format->streams[selected->stream_index[i]];
      auto &p = *s->codecpar;
      if (p.codec_type != AVMEDIA_TYPE_AUDIO && p.codec_type != AVMEDIA_TYPE_VIDEO)
        continue;
      av = true;
      if (p.codec_id == AV_CODEC_ID_AAC || p.codec_id == AV_CODEC_ID_AAC_LATM)
        complete &= p.sample_rate > 0;
      else if (p.codec_id == AV_CODEC_ID_H264 || p.codec_id == AV_CODEC_ID_HEVC ||
               p.codec_id == AV_CODEC_ID_MPEG2VIDEO)
        complete &= p.width > 0 && p.height > 0;
      else
        unsupported = true;
    }
    observed.codec_headers = {unsupported ? KIRINO_ACQUISITION_UNSUPPORTED
                              : !av       ? KIRINO_ACQUISITION_ABSENT
                              : complete  ? KIRINO_ACQUISITION_AVAILABLE
                                          : KIRINO_ACQUISITION_PARTIAL,
                              0};
    observed.duration = {time.confidence != KIRINO_DURATION_UNKNOWN ? KIRINO_ACQUISITION_AVAILABLE
                         : !d.io.info().finite || !av               ? KIRINO_ACQUISITION_UNSUPPORTED
                                                                    : KIRINO_ACQUISITION_PARTIAL,
                         0};
  }
};
} // namespace

extern "C" KirinoStatus kirino_media_analysis_run_create(const KirinoSource *s,
                                                         const KirinoAnalysisRequest *r,
                                                         KirinoAnalysisRun **out) {
  if (out)
    *out = nullptr;
  if (!s || !r)
    return KIRINO_INVALID_DATA;
  if (!(r->information & media_information))
    return kirino_analysis_run_create(s, r, out);
  return kirino::api::boundary([&] {
    auto inspector = std::make_unique<Inspector>();
    MediaInspector capability{inspector.get(),
                              [](void *p, KirinoInput *i, KirinoAnalysis *a,
                                 const KirinoAnalysisRequest *r, kirino::InputReader *reader) {
                                return static_cast<Inspector *>(p)->step(i, a, *r, *reader);
                              },
                              [](const void *p, KirinoAnalysisRunState *s) {
                                const auto &v = static_cast<const Inspector *>(p)->observed;
                                s->tracks = v.tracks;
                                s->codec_headers = v.codec_headers;
                                s->duration = v.duration;
                                s->recording_time = v.recording_time;
                                s->media_revision = v.media_revision;
                                s->media_backend_started = v.media_backend_started;
                              },
                              [](void *p, KirinoMediaCatalog **out) {
                                auto &i = *static_cast<Inspector *>(p);
                                *out = nullptr;
                                if (!i.prepared)
                                  return KIRINO_OK;
                                if (i.demux->mmt)
                                  return kirino_demux_media_catalog(i.demux.get(), out);
                                return kirino::api::boundary([&] {
                                  *out = i.demux->media_catalog();
                                  return KIRINO_OK;
                                });
                              },
                              [](const void *p, KirinoTransportCapabilities *out) {
                                const auto &i = *static_cast<const Inspector *>(p);
                                if (!i.prepared || !i.demux->mmt)
                                  return;
                                const auto value = i.demux->mmt->transport_capabilities();
                                out->decode = value.decode;
                                out->display = value.display;
                              },
                              [](void *p) { delete static_cast<Inspector *>(p); }};
    auto status = create_run(s, r, capability, out);
    if (status == KIRINO_OK)
      inspector.release();
    return status;
  });
}
