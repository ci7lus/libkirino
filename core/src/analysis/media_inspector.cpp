// SPDX-License-Identifier: MPL-2.0
#include "analysis_internal.hpp"
#include "demux/catalog_metadata.hpp"
#include "demux/demux_internal.hpp"
#include <algorithm>
#include <climits>
using namespace kirino::analysis;

namespace {
struct Inspector {
  std::unique_ptr<KirinoDemux> demux;
  KirinoAnalysisRunState observed{};
  std::array<KirinoDemux::StreamShape, 256> shapes{};
  size_t shape_count = 0;
  uint64_t si_revision = 0, audio_header_revision = 0;
  bool prepared = false;

  KirinoStatus step(KirinoInput *input, KirinoAnalysis *analysis,
                    const KirinoAnalysisRequest &request) {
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
  if (!r)
    return KIRINO_INVALID_DATA;
  if (!(r->information & media_information))
    return kirino_analysis_run_create(s, r, out);
  return kirino::api::boundary([&] {
    auto inspector = std::make_unique<Inspector>();
    MediaInspector capability{
        inspector.get(),
        [](void *p, KirinoInput *i, KirinoAnalysis *a, const KirinoAnalysisRequest *r) {
          return static_cast<Inspector *>(p)->step(i, a, *r);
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
          return kirino::api::boundary([&] {
            *out = i.demux->media_catalog();
            return KIRINO_OK;
          });
        },
        [](void *p) { delete static_cast<Inspector *>(p); }};
    auto status = create_run(s, r, capability, out);
    if (status == KIRINO_OK)
      inspector.release();
    return status;
  });
}
