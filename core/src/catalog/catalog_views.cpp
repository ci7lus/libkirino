// SPDX-License-Identifier: MPL-2.0
#include "catalog_internal.hpp"

extern "C" const KirinoMediaCatalogView *kirino_media_catalog_view(const KirinoMediaCatalog *p) {
  return p ? &p->view : nullptr;
}

extern "C" void kirino_media_catalog_retain(KirinoMediaCatalog *p) {
  if (p)
    p->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_media_catalog_release(KirinoMediaCatalog *p) {
  if (p && p->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete p;
}

namespace {
bool same_track(KirinoTrackID a, KirinoTrackID b) {
  return a.source.value == b.source.value && a.value == b.value;
}
} // namespace

extern "C" KirinoTrackMatch kirino_catalog_resolve_track(const KirinoMediaTrackView *reference,
                                                         KirinoSourceID reference_source,
                                                         KirinoSourceID source,
                                                         const KirinoMediaTrackView *tracks,
                                                         size_t count) {
  if (!reference || !reference->id.value || !reference_source.value || !source.value ||
      (!tracks && count))
    return {{}, KIRINO_TRACK_MISSING_IDENTITY};
  if (reference_source.value == source.value) {
    for (size_t n = 0; n < count; ++n)
      if (tracks[n].kind == reference->kind && same_track(tracks[n].id, reference->id))
        return {tracks[n].id, KIRINO_TRACK_MATCHED};
    return {{}, KIRINO_TRACK_MISSING};
  }
  if (reference->transport.kind != KIRINO_TRANSPORT_TS)
    return {{}, KIRINO_TRACK_MISSING_IDENTITY};
  const auto &ts = reference->transport.value.ts;
  bool service = false;
  size_t matches = 0;
  KirinoTrackID found{};
  for (size_t n = 0; n < count; ++n) {
    const auto &track = tracks[n];
    if (!track.id.value || track.id.source.value != source.value)
      continue;
    if (track.kind != reference->kind || track.transport.kind != KIRINO_TRANSPORT_TS)
      continue;
    const auto &candidate = track.transport.value.ts;
    if (candidate.transport_stream_id != ts.transport_stream_id ||
        candidate.service_id != ts.service_id ||
        (ts.has_original_network_id && (!candidate.has_original_network_id ||
                                        candidate.original_network_id != ts.original_network_id)))
      continue;
    service = true;
    if (reference->has_component_tag && track.has_component_tag &&
        track.component_tag == reference->component_tag) {
      ++matches;
      found = track.id;
    }
  }
  if (!service)
    return {{}, KIRINO_TRACK_SERVICE_CHANGED};
  if (!reference->has_component_tag)
    return {{}, KIRINO_TRACK_MISSING_IDENTITY};
  if (matches == 0)
    return {{}, KIRINO_TRACK_MISSING};
  if (matches != 1)
    return {{}, KIRINO_TRACK_AMBIGUOUS_IDENTITY};
  return {found, KIRINO_TRACK_MATCHED};
}

extern "C" KirinoTrackID kirino_catalog_select_caption(const KirinoMediaTrackView *tracks,
                                                       size_t count, KirinoCaptionPlane plane,
                                                       KirinoTrackID specified, bool language,
                                                       uint8_t tag) {
  if (!tracks && count)
    return {};
  KirinoTrackID first{}, tagged{};
  bool has_tags = false;
  for (size_t n = 0; n < count; ++n) {
    const auto &track = tracks[n];
    if (track.kind != KIRINO_MEDIA_CAPTION || track.caption_plane != plane)
      continue;
    if (specified.value) {
      if (same_track(track.id, specified))
        return track.id;
      continue;
    }
    if (!first.value)
      first = track.id;
    if (track.has_caption_subtitle_tag) {
      has_tags = true;
      if (!tagged.value && track.caption_subtitle_tag == tag)
        tagged = track.id;
    }
  }
  if (specified.value)
    return {};
  return language && has_tags ? tagged : first;
}
