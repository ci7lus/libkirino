// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "demux/demux_internal.hpp"
using kirino::api::boundary;

extern "C" KirinoStatus kirino_demux_open(const KirinoSource *source,
                                          const KirinoDemuxConfig *config, KirinoDemux **output) {
  if (output)
    *output = nullptr;
  if (!source || !output || !source->info || !source->read || !source->cancel || !source->retain ||
      !source->release)
    return KIRINO_INVALID_DATA;
  return boundary([&] {
    auto demux = std::make_unique<KirinoDemux>(*source, config);
    auto status = demux->initialize();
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
