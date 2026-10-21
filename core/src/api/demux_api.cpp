// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
using kirino::api::boundary;
#include "timing/clock_map.hpp"

extern "C" KirinoClockStamp kirino_packet_clock_stamp(const KirinoPacket *p) {
  return p ? kirino::timing::evidence_stamp(p->clock) : KirinoClockStamp{};
}

extern "C" KirinoStatus kirino_demux_clock_snapshot(KirinoDemux *d, KirinoClockSnapshot **out) {
  return kirino_analysis_clock_snapshot(d ? d->analysis.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_demux_clock_publication(KirinoDemux *d,
                                                       KirinoClockPublication **out) {
  return kirino_analysis_clock_publication(d ? d->analysis.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_demux_open(const KirinoSource *source,
                                          const KirinoDemuxConfig *config, KirinoDemux **output) {
  return kirino_demux_open_with_input_info(source, config, output, nullptr);
}

extern "C" KirinoStatus kirino_demux_open_with_input_info(const KirinoSource *source,
                                                          const KirinoDemuxConfig *config,
                                                          KirinoDemux **output,
                                                          KirinoInputInfo *info) {
  if (info)
    *info = {};
  if (output)
    *output = nullptr;
  if (!source || !output || !source->info || !source->read || !source->cancel || !source->retain ||
      !source->release)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto demux = std::make_unique<KirinoDemux>(*source, config);
    auto status = demux->initialize();
    if (info)
      kirino_demux_input_info(demux.get(), info);
    if (status == KIRINO_OK)
      *output = demux.release();
    return status;
  });
}

extern "C" KirinoStatus kirino_demux_next(KirinoDemux *demux, KirinoPacket **output) {
  if (output)
    *output = nullptr;
  if (!demux || !output)
    return KIRINO_INVALID_DATA;
  return boundary([&] { return demux->next(output); });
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
  if (demux)
    demux->io.cancel();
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
  if (info->outer != KIRINO_OUTER_TS188 && info->outer != KIRINO_OUTER_TS192 &&
      info->outer != KIRINO_OUTER_TS204)
    return KIRINO_DEMUX_TRANSPORT_UNSUPPORTED;
  return info->inner == KIRINO_INNER_TS ? KIRINO_DEMUX_INPUT_SUPPORTED
                                        : KIRINO_DEMUX_INNER_UNSUPPORTED;
}

extern "C" KirinoStatus kirino_demux_query_analysis(const KirinoDemux *demux,
                                                    KirinoAcquisitionSummary *out) {
  return kirino_analysis_query(demux ? demux->analysis.get() : nullptr, out);
}

extern "C" KirinoStatus kirino_demux_analysis_snapshot(KirinoDemux *demux, uint32_t flags,
                                                       KirinoSISnapshot **out) {
  return kirino_analysis_snapshot(demux ? demux->analysis.get() : nullptr, flags, out);
}

extern "C" KirinoStatus kirino_demux_set_broadcast(KirinoDemux *demux, KirinoBroadcast *collector,
                                                   const KirinoBroadcastRequest *request) {
  return kirino_analysis_set_broadcast(demux ? demux->analysis.get() : nullptr, collector, request);
}
