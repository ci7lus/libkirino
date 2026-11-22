// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
#include <algorithm>
using kirino::api::boundary;

extern "C" KirinoStatus kirino_demux_prepare_resume(KirinoDemux *demux, KirinoInput *input,
                                                    const KirinoResumeRequest *request,
                                                    KirinoResumeProof **out,
                                                    KirinoResumeReport *report) {
  if (out)
    *out = nullptr;
  if (report) {
    *report = {};
    report->reason = KIRINO_RESUME_SCOPE;
  }
  if (!demux || !input || !request || !out || !report)
    return KIRINO_INVALID_DATA;
  if (!demux->mmt) {
    report->reason = KIRINO_RESUME_PROFILE;
    return KIRINO_UNSUPPORTED;
  }
  return boundary([&] { return demux->mmt->prepare_resume(*input, *request, out, *report); });
}

extern "C" KirinoStatus kirino_demux_transport_capabilities(const KirinoDemux *demux,
                                                            KirinoTransportCapabilities *out) {
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  if (demux->mmt) {
    *out = demux->mmt->transport_capabilities();
    return KIRINO_OK;
  }
  return kirino_analysis_transport_capabilities(demux->analysis.get(), out);
}

#include "timing/clock_map.hpp"

extern "C" KirinoClockStamp kirino_packet_clock_stamp(const KirinoPacket *p) {
  return p ? kirino::timing::evidence_stamp(p->clock) : KirinoClockStamp{};
}

extern "C" KirinoStatus kirino_demux_clock_snapshot(KirinoDemux *d, KirinoClockSnapshot **out) {
  if (d && d->mmt)
    return d->mmt->clock_snapshot(out);
  return kirino_analysis_clock_snapshot(d ? d->analysis.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_demux_clock_publication(KirinoDemux *d,
                                                       KirinoClockPublication **out) {
  if (d && d->mmt)
    return d->mmt->clock_publication(out);
  return kirino_analysis_clock_publication(d ? d->analysis.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_demux_open(const KirinoSource *source,
                                          const KirinoDemuxConfig *config, KirinoDemux **output) {
  return kirino_demux_open_with_info(source, config, output, nullptr);
}

namespace {
KirinoStatus open_demux(const KirinoSource *source, KirinoInput *input,
                        const KirinoDemuxConfig *config, KirinoDemux **output,
                        KirinoDemuxOpenInfo *info,
                        std::optional<kirino::demux::TsHevcProbeTarget> probe_target) {
  if (info)
    *info = {};
  if (output)
    *output = nullptr;
  if (!output || (!input && (!source || !source->info || !source->read || !source->cancel ||
                             !source->retain || !source->release)))
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto demux = input ? std::make_unique<KirinoDemux>(*input, config)
                       : std::make_unique<KirinoDemux>(*source, config);
    auto status = demux->initialize(probe_target);
    if (info) {
      kirino_demux_input_info(demux.get(), &info->input);
      info->selection = demux->selection_info();
    }
    if (status == KIRINO_OK)
      *output = demux.release();
    return status;
  });
}
} // namespace

extern "C" KirinoStatus kirino_demux_open_with_info(const KirinoSource *source,
                                                    const KirinoDemuxConfig *config,
                                                    KirinoDemux **output,
                                                    KirinoDemuxOpenInfo *info) {
  return open_demux(source, nullptr, config, output, info, std::nullopt);
}

extern "C" KirinoStatus kirino_demux_open_input(KirinoInput *input, const KirinoDemuxConfig *config,
                                                KirinoDemux **output, KirinoDemuxOpenInfo *info) {
  return open_demux(nullptr, input, config, output, info, std::nullopt);
}

KirinoStatus kirino::demux::open_ts_window(KirinoInput &input, const KirinoDemuxConfig &config,
                                           TsHevcProbeTarget probe_target, KirinoDemux **output) {
  return open_demux(nullptr, &input, &config, output, nullptr, probe_target);
}

extern "C" KirinoStatus kirino_demux_next(KirinoDemux *demux, KirinoPacket **output) {
  if (output)
    *output = nullptr;
  if (!demux || !output)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    const auto status = demux->next(output);
    if (status == KIRINO_OK && *output && demux->bitrates) {
      const auto &packet = **output;
      if (packet.run && !packet.run->retired &&
          (packet.run->view.track.kind == KIRINO_MEDIA_AUDIO ||
           packet.run->view.track.kind == KIRINO_MEDIA_VIDEO))
        demux->bitrates->observe(packet.view);
    }
    return status;
  });
}

extern "C" KirinoStatus kirino_demux_selection_info(const KirinoDemux *demux,
                                                    KirinoServiceSelectionInfo *out) {
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  *out = demux->selection_info();
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_demux_seek(KirinoDemux *demux, KirinoTime requested,
                                          KirinoTime *actual) {
  if (actual)
    *actual = {0, 0, 0, false};
  if (!demux || !actual)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return demux->seek(requested, actual); });
}

extern "C" KirinoStatus kirino_demux_catalog(KirinoDemux *demux, KirinoCatalog **output) {
  if (output)
    *output = nullptr;
  if (!demux || !output)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    *output = demux->catalog().release();
    return KIRINO_OK;
  });
}

extern "C" void kirino_demux_cancel(KirinoDemux *demux) {
  if (demux) {
    if (demux->mmt)
      demux->mmt->cancel();
    else
      demux->io.cancel();
  }
}

extern "C" bool kirino_demux_catalog_changed(const KirinoDemux *demux,
                                             const KirinoCatalog *catalog) {
  return !demux || !catalog || demux->catalog_changed(*catalog);
}

extern "C" void kirino_demux_destroy(KirinoDemux *demux) { delete demux; }

extern "C" const KirinoPacketView *kirino_packet_view(const KirinoPacket *p) {
  return p ? &p->view : nullptr;
}

extern "C" void kirino_packet_retain(KirinoPacket *p) {
  if (p)
    p->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_packet_release(KirinoPacket *p) {
  if (p && p->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete p;
}

extern "C" const KirinoCatalogView *kirino_catalog_view(const KirinoCatalog *p) {
  return p ? &p->view : nullptr;
}

extern "C" void kirino_catalog_retain(KirinoCatalog *p) {
  if (p)
    p->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_catalog_release(KirinoCatalog *p) {
  if (p && p->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete p;
}

extern "C" void kirino_demux_input_info(const KirinoDemux *demux, KirinoInputInfo *out) {
  if (out)
    kirino_input_info(demux ? demux->input.get() : nullptr, out);
}

extern "C" KirinoDemuxInputSupport kirino_demux_input_support(const KirinoInputInfo *info) {
  if (!info || info->state == KIRINO_INPUT_UNOBSERVED || info->state == KIRINO_INPUT_INSUFFICIENT)
    return KIRINO_DEMUX_INPUT_UNOBSERVED;
  if (info->state != KIRINO_INPUT_IDENTIFIED)
    return KIRINO_DEMUX_INPUT_UNRECOGNIZED;
  if (info->outer == KIRINO_OUTER_TLV)
    return info->inner == KIRINO_INNER_MMT ? KIRINO_DEMUX_INPUT_SUPPORTED
                                           : KIRINO_DEMUX_INNER_UNSUPPORTED;
  if (info->outer != KIRINO_OUTER_TS188 && info->outer != KIRINO_OUTER_TS192 &&
      info->outer != KIRINO_OUTER_TS204)
    return KIRINO_DEMUX_TRANSPORT_UNSUPPORTED;
  return info->inner == KIRINO_INNER_TS ? KIRINO_DEMUX_INPUT_SUPPORTED
                                        : KIRINO_DEMUX_INNER_UNSUPPORTED;
}

extern "C" KirinoStatus kirino_demux_query_analysis(const KirinoDemux *demux,
                                                    KirinoAcquisitionSummary *out) {
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  const auto status =
      kirino_analysis_query(demux->mmt ? demux->mmt->analysis() : demux->analysis.get(), out);
  if (status == KIRINO_OK)
    out->selection = demux->selection_info();
  return status;
}

extern "C" KirinoStatus kirino_demux_analysis_snapshot(KirinoDemux *demux, uint32_t flags,
                                                       KirinoSISnapshot **out) {
  return kirino_analysis_snapshot(
      demux ? (demux->mmt ? demux->mmt->analysis() : demux->analysis.get()) : nullptr, flags, out);
}

extern "C" KirinoStatus kirino_demux_set_broadcast(KirinoDemux *demux, KirinoBroadcast *collector,
                                                   const KirinoBroadcastRequest *request) {
  if (demux && demux->mmt)
    return KIRINO_UNSUPPORTED;
  return kirino_analysis_set_broadcast(demux ? demux->analysis.get() : nullptr, collector, request);
}

extern "C" const KirinoDemuxRunView *kirino_packet_run(const KirinoPacket *p) {
  return p && p->run ? &p->run->view : nullptr;
}

extern "C" KirinoStatus kirino_demux_seal_run(KirinoDemux *demux, uint64_t id) {
  if (!demux || !id)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return boundary([&] { return demux->mmt->seal_run(id); });
  return boundary([&] { return demux->seal_run(id); });
}

extern "C" KirinoStatus kirino_demux_poll_run_end(KirinoDemux *demux, KirinoDemuxRunEnd *out) {
  if (out)
    *out = {};
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return boundary([&] { return demux->mmt->poll_run_end(*out); });
  if (demux->run_ends.empty())
    return KIRINO_AGAIN;
  return boundary([&] {
    const auto event = demux->run_ends.front();
    demux->release_closed_run(event.run_id);
    *out = event;
    demux->run_ends.pop_front();
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_demux_run_buffer_info(KirinoDemux *demux, uint64_t id,
                                                     KirinoDemuxRunBufferInfo *out) {
  if (out)
    *out = {};
  if (!demux || !out || !id)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return boundary([&] { return demux->mmt->run_buffer_info(id, *out); });
  return boundary([&] { return demux->run_buffer_info(id, out); });
}

extern "C" KirinoStatus kirino_demux_set_run_buffer_limit(KirinoDemux *demux, uint64_t id,
                                                          uint64_t max_bytes) {
  if (!demux || !id)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return boundary([&] { return demux->mmt->set_run_buffer_limit(id, max_bytes); });
  return boundary([&] { return demux->set_run_buffer_limit(id, max_bytes); });
}

extern "C" size_t kirino_demux_run_count(KirinoDemux *demux) {
  return !demux ? 0 : demux->mmt ? demux->mmt->run_count() : demux->run_count();
}

extern "C" KirinoStatus kirino_demux_run_at(KirinoDemux *demux, size_t index,
                                            KirinoDemuxRunView *out) {
  if (out)
    *out = {};
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return demux->mmt->run_at(index, *out);
  return demux->run_at(index, out);
}

extern "C" KirinoStatus kirino_demux_retirement_late_bytes(KirinoDemux *demux, uint64_t *out) {
  if (out)
    *out = 0;
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  // MMT publishes whole access units; nothing arrives late after a run closes.
  if (demux->mmt)
    return KIRINO_OK;
  int64_t buffered = 0, late = 0;
  auto result = avformat_stream_retirement_status(demux->format, -1, &buffered, &late);
  if (result < 0)
    return demux->error(result);
  const auto total = uint64_t(std::max<int64_t>(late, 0));
  *out = total >= demux->late_counter_origin ? total - demux->late_counter_origin : total;
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_demux_mmt_timeline_origin(const KirinoDemux *d, int64_t *out) {
  if (out)
    *out = 0;
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  if (!d->mmt)
    return KIRINO_UNSUPPORTED;
  const auto origin = d->mmt->timeline_origin();
  if (!origin)
    return KIRINO_AGAIN;
  *out = *origin;
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_demux_seek_byte(KirinoDemux *d, uint64_t offset,
                                               KirinoByteSeekResult *out) {
  if (out)
    *out = {};
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return d->seek_byte(offset, out); });
}

extern "C" size_t kirino_demux_track_bitrates(const KirinoDemux *demux, KirinoTrackBitrate *out,
                                              size_t capacity) {
  if (!demux || !demux->bitrates || (!out && capacity))
    return 0;
  return demux->bitrates->copy(out, capacity);
}
