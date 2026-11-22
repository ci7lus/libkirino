/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_CATALOG_H
#define KIRINO_CATALOG_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoMediaCatalog KirinoMediaCatalog;

typedef enum {
  KIRINO_EVIDENCE_UNKNOWN,
  KIRINO_EVIDENCE_DECLARED,
  KIRINO_EVIDENCE_HEADER,
  KIRINO_EVIDENCE_BACKEND,
  KIRINO_EVIDENCE_DECODED
} KirinoMetadataEvidence;

typedef struct {
  int32_t numerator, denominator;
  KirinoMetadataEvidence evidence;
} KirinoFrameRateMetadata;

typedef struct {
  KirinoMetadataEvidence evidence;
  const char *profile_name, *level_name; /* Borrowed static strings, or NULL. */
  int32_t profile_id, level_id;
  uint8_t level_major, level_minor;
  bool has_profile, has_level;
} KirinoCodecMetadata;

typedef enum {
  KIRINO_CAPABILITY_UNKNOWN,
  KIRINO_CAPABILITY_PENDING,
  KIRINO_CAPABILITY_AVAILABLE,
  KIRINO_CAPABILITY_UNSUPPORTED
} KirinoCapabilityState;

enum {
  KIRINO_CAPABILITY_REASON_UNKNOWN_CODEC = 1u,
  KIRINO_CAPABILITY_REASON_BACKEND = 2u,
  KIRINO_CAPABILITY_REASON_HEADER = 4u,
  KIRINO_CAPABILITY_REASON_OUTPUT = 8u,
  KIRINO_CAPABILITY_REASON_FORMAT = 16u,
  KIRINO_CAPABILITY_REASON_BOOTSTRAP = 32u
};

typedef struct {
  KirinoCapabilityState state;
  uint32_t reasons;
} KirinoCapability;

typedef struct {
  KirinoCapability identify, analyze, decode, display, save;
} KirinoTransportCapabilities;

typedef enum {
  KIRINO_AUDIO_LAYOUT_UNKNOWN,
  KIRINO_AUDIO_MONO,
  KIRINO_AUDIO_STEREO,
  KIRINO_AUDIO_DUAL_MONO,
  KIRINO_AUDIO_SURROUND_5_1,
  KIRINO_AUDIO_LAYOUT_OTHER
} KirinoAudioPresentationLayout;

typedef struct {
  char code[3];
  bool secondary;
  uint8_t audio_type; /* ISO 639 descriptor value; 0 when undeclared. */
} KirinoLanguageView;

typedef struct {
  KirinoAudioPresentationLayout layout, declared_layout;
  uint32_t channels, sample_rate;
  uint64_t channel_mask;
  KirinoMetadataEvidence evidence;
  bool has_main_component, main_component;
} KirinoAudioMetadata;

typedef struct {
  int32_t width, height, sar_num, sar_den;
  KirinoFrameRateMetadata nominal_frame_rate;
  uint16_t color_primaries, transfer_characteristics, matrix_coefficients;
  uint8_t color_range; /* 0 unknown, 1 limited, 2 full. */
  KirinoMetadataEvidence dimensions_evidence, sar_evidence, color_evidence;
} KirinoVideoMetadata;

typedef struct {
  KirinoTrackID id;
  uint64_t observed_offset;
  KirinoServiceID service;
  KirinoMediaKind kind;
  KirinoCodec codec;
  KirinoCodecMetadata codec_metadata;
  bool has_component_tag;
  uint16_t component_tag;
  KirinoCaptionPlane caption_plane;
  KirinoCaptionProfile caption_profile;
  KirinoCaptionFormat caption_format;
  bool has_data_component_id, has_caption_timing;
  uint16_t data_component_id;
  uint8_t caption_timing; /* PMT Timing, not the statement's TMD. */
  bool has_caption_subtitle_tag;
  uint8_t caption_subtitle_tag; /* ARIB STD-B60 subtitle_tag of a B62 asset. */
  const KirinoLanguageView *languages;
  size_t language_count;
  KirinoAudioMetadata audio;
  KirinoVideoMetadata video;
  KirinoCapability demux, decode, output, selection;
  KirinoTrackTransportView transport;
} KirinoMediaTrackView;

typedef struct {
  KirinoServiceID id;
  bool selected;
  KirinoServiceTransportView transport;
} KirinoMediaServiceView;

typedef struct {
  KirinoSourceID source;
  KirinoObservationID observation;
  uint64_t revision;
  uint64_t observed_offset;
  KirinoServiceID selected_service;
  const KirinoMediaServiceView *services;
  size_t service_count;
  const KirinoMediaTrackView *tracks;
  size_t track_count;
} KirinoMediaCatalogView;

typedef enum {
  KIRINO_TRACK_MATCHED,
  KIRINO_TRACK_MISSING,
  KIRINO_TRACK_MISSING_IDENTITY,
  KIRINO_TRACK_AMBIGUOUS_IDENTITY,
  KIRINO_TRACK_SERVICE_CHANGED
} KirinoTrackMatchReason;

typedef struct {
  KirinoTrackID track; /* Zero unless matched. */
  KirinoTrackMatchReason reason;
} KirinoTrackMatch;

/* Pure selection over an ordered, selected-service inventory. No ownership is
 * transferred. A null inventory is valid only when count is zero.
 * Source scope is passed separately from the opaque track ID; synthetic IDs
 * may carry a zero source. Same-source selection uses the complete ID.
 * Across sources only TS
 * service identity and a unique component tag re-identify a track; an absent
 * reference ONID permits any ONID. The reference need not remain in inventory. */
KirinoTrackMatch kirino_catalog_resolve_track(const KirinoMediaTrackView *reference,
                                              KirinoSourceID reference_source,
                                              KirinoSourceID current_source,
                                              const KirinoMediaTrackView *tracks, size_t count);
/* A zero specified ID requests the first component in inventory order.
 * When any component in the plane declares a B62 subtitle tag, an explicit
 * language selects that asset; B24 language selection remains inside its store.
 * Returns zero when no component matches. */
KirinoTrackID kirino_catalog_select_caption(const KirinoMediaTrackView *tracks, size_t count,
                                            KirinoCaptionPlane plane, KirinoTrackID specified,
                                            bool has_language_tag, uint8_t language_tag);
/* Owned immutable views, independent of producer and future revisions.
 * IDs are opaque, nonzero and scoped to their source; zero is invalid. */
const KirinoMediaCatalogView *kirino_media_catalog_view(const KirinoMediaCatalog *);
void kirino_media_catalog_retain(KirinoMediaCatalog *);
void kirino_media_catalog_release(KirinoMediaCatalog *);
#ifdef __cplusplus
}
#endif
#endif
