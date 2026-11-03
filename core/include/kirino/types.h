/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_TYPES_H
#define KIRINO_TYPES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  KIRINO_OK,
  KIRINO_AGAIN,
  KIRINO_END,
  KIRINO_CANCELLED,
  KIRINO_UNSUPPORTED,
  KIRINO_INVALID_DATA,
  KIRINO_IO_ERROR,
  KIRINO_LIMIT,
  KIRINO_NO_MEMORY,
  KIRINO_SOURCE_CHANGED
} KirinoStatus;

typedef struct {
  int64_t value;
  int32_t timescale;
  uint64_t epoch;
  bool valid;
} KirinoTime;

typedef struct {
  uint64_t value;
} KirinoSourceID;

typedef struct {
  KirinoSourceID source;
  uint64_t value;
} KirinoServiceID;

typedef enum {
  KIRINO_SERVICE_AUTOMATIC = 0,
  KIRINO_SERVICE_TS,
  KIRINO_SERVICE_CANONICAL
} KirinoServiceSelectorKind;

typedef struct {
  uint32_t kind; /* KirinoServiceSelectorKind; invalid tags are rejected. */

  union {
    uint16_t ts_service_id;
    KirinoServiceID canonical;
  } value;
} KirinoServiceSelector;

typedef struct {
  KirinoSourceID source;
  uint64_t value;
} KirinoTrackID;

typedef struct {
  KirinoSourceID source;
  uint64_t acquisition_epoch;
} KirinoObservationID;

typedef struct {
  KirinoObservationID observation;
  int64_t physical_offset; /* Negative or source zero means unknown. */
} KirinoSourcePosition;

typedef enum {
  KIRINO_CAPTION_PLANE_UNKNOWN,
  KIRINO_CAPTION_PLANE_CAPTION,
  KIRINO_CAPTION_PLANE_SUPERIMPOSE
} KirinoCaptionPlane;

typedef enum {
  KIRINO_CAPTION_PROFILE_UNKNOWN,
  KIRINO_CAPTION_PROFILE_A,
  KIRINO_CAPTION_PROFILE_C
} KirinoCaptionProfile;

typedef enum {
  KIRINO_CAPTION_FORMAT_UNKNOWN,
  KIRINO_CAPTION_FORMAT_B24,
  KIRINO_CAPTION_FORMAT_B62
} KirinoCaptionFormat;

typedef enum {
  KIRINO_PAYLOAD_UNKNOWN,
  KIRINO_PAYLOAD_MPEG_ES,
  KIRINO_PAYLOAD_ANNEX_B,
  KIRINO_PAYLOAD_AAC_ADTS,
  KIRINO_PAYLOAD_AAC_LATM_LOAS,
  KIRINO_PAYLOAD_B24_PES,
  KIRINO_PAYLOAD_B62_NATIVE
} KirinoPayloadFormat;

typedef enum {
  KIRINO_CODEC_UNKNOWN,
  KIRINO_CODEC_MPEG2VIDEO,
  KIRINO_CODEC_H264,
  KIRINO_CODEC_AAC,
  KIRINO_CODEC_ARIB_CAPTION,
  KIRINO_CODEC_HEVC,
  KIRINO_CODEC_AAC_LATM,
  KIRINO_CODEC_B62
} KirinoCodec;

typedef enum {
  KIRINO_CHROMA_UNKNOWN,
  KIRINO_CHROMA_LEFT,
  KIRINO_CHROMA_CENTER,
  KIRINO_CHROMA_TOP_LEFT,
  KIRINO_CHROMA_TOP,
  KIRINO_CHROMA_BOTTOM_LEFT,
  KIRINO_CHROMA_BOTTOM
} KirinoChromaLocation;

typedef enum {
  KIRINO_CHANNEL_UNKNOWN,
  KIRINO_CHANNEL_FRONT_LEFT,
  KIRINO_CHANNEL_FRONT_RIGHT,
  KIRINO_CHANNEL_FRONT_CENTER,
  KIRINO_CHANNEL_LFE,
  KIRINO_CHANNEL_BACK_LEFT,
  KIRINO_CHANNEL_BACK_RIGHT,
  KIRINO_CHANNEL_SIDE_LEFT,
  KIRINO_CHANNEL_SIDE_RIGHT,
  KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER,
  KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER,
  KIRINO_CHANNEL_BACK_CENTER,
  KIRINO_CHANNEL_TOP_CENTER,
  KIRINO_CHANNEL_TOP_FRONT_LEFT,
  KIRINO_CHANNEL_TOP_FRONT_CENTER,
  KIRINO_CHANNEL_TOP_FRONT_RIGHT,
  KIRINO_CHANNEL_TOP_BACK_LEFT,
  KIRINO_CHANNEL_TOP_BACK_CENTER,
  KIRINO_CHANNEL_TOP_BACK_RIGHT,
  KIRINO_CHANNEL_LFE2,
  KIRINO_CHANNEL_TOP_SIDE_LEFT,
  KIRINO_CHANNEL_TOP_SIDE_RIGHT,
  KIRINO_CHANNEL_BOTTOM_FRONT_CENTER,
  KIRINO_CHANNEL_BOTTOM_FRONT_LEFT,
  KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT
} KirinoAudioChannel;

typedef enum {
  KIRINO_MEDIA_UNKNOWN,
  KIRINO_MEDIA_VIDEO,
  KIRINO_MEDIA_AUDIO,
  KIRINO_MEDIA_CAPTION
} KirinoMediaKind;

typedef struct {
  const uint8_t *data;
  size_t size;
} KirinoBytesView;

typedef enum {
  KIRINO_TRANSPORT_UNKNOWN,
  KIRINO_TRANSPORT_TS,
  KIRINO_TRANSPORT_MMT
} KirinoTransport;

typedef struct {
  uint16_t original_network_id, transport_stream_id, service_id, pmt_pid, pid;
  bool has_original_network_id;
  uint8_t stream_type;
} KirinoTSTrackView;

typedef struct {
  uint8_t ip_version, source[16], destination[16];
  uint16_t source_port, destination_port;
} KirinoMMTNetworkFlow;

typedef enum { KIRINO_MMT_CONTEXT_HCFB, KIRINO_MMT_CONTEXT_ORDINARY_UDP } KirinoMMTContextKind;

typedef struct {
  KirinoMMTContextKind kind;

  union {
    uint16_t hcfb_cid;
    KirinoMMTNetworkFlow ordinary_udp;
  } value;
} KirinoMMTContextView;

typedef struct {
  KirinoMMTContextView context;
  KirinoBytesView package_id, asset_id;
  uint16_t packet_id;
} KirinoMMTTrackView;

typedef struct {
  KirinoTransport kind;

  union {
    KirinoTSTrackView ts;
    KirinoMMTTrackView mmt;
  } value;
} KirinoTrackTransportView;

typedef struct {
  KirinoTransport kind;

  union {
    struct {
      uint16_t transport_stream_id, service_id;
    } ts;

    struct {
      KirinoMMTContextView context;
      KirinoBytesView package_id;
    } mmt;
  } value;
} KirinoServiceTransportView;

typedef struct {
  KirinoTrackID id;
  KirinoServiceID service;
  KirinoObservationID observation;
  uint64_t configuration_revision; /* Zero means no acquired run binding. */
  KirinoTrackTransportView transport;
  KirinoCodec codec;
  KirinoMediaKind kind;
  KirinoPayloadFormat framing;
  KirinoCaptionFormat caption_format;
  KirinoCaptionProfile caption_profile;
  KirinoCaptionPlane caption_plane;
  int32_t time_base_num, time_base_den;
  const uint8_t *codec_config;
  size_t codec_config_size;
} KirinoTrackView;

typedef struct {
  KirinoServiceID id;
  bool selected;
  KirinoServiceTransportView transport;
} KirinoServiceView;

typedef struct {
  const KirinoServiceView *services;
  size_t service_count;
  const KirinoTrackView *tracks;
  size_t track_count;
  KirinoServiceID selected_service;
  KirinoObservationID observation;
  uint64_t epoch;
} KirinoCatalogView;

typedef struct {
  KirinoServiceID service;
  KirinoTrackID track;
  KirinoObservationID observation;
  uint64_t configuration_revision;
  KirinoCodec codec;
  KirinoTime pts, dts, duration;
  uint64_t epoch;
  bool corrupt;
  const uint8_t *payload;
  size_t payload_size;
  int64_t physical_offset; /* -1 when unavailable */
  bool random_access;
  uint64_t decode_order;
  bool discontinuity;
  bool has_input_range;
  uint64_t input_begin, input_end;
} KirinoPacketView;
typedef struct KirinoPacket KirinoPacket;
typedef struct KirinoCatalog KirinoCatalog;
const KirinoPacketView *kirino_packet_view(const KirinoPacket *);
void kirino_packet_retain(KirinoPacket *);
void kirino_packet_release(KirinoPacket *);
const KirinoCatalogView *kirino_catalog_view(const KirinoCatalog *);
void kirino_catalog_retain(KirinoCatalog *);
void kirino_catalog_release(KirinoCatalog *);
#ifdef __cplusplus
}
#endif
#endif
