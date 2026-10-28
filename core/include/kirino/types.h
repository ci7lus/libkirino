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
  KIRINO_CODEC_UNKNOWN,
  KIRINO_CODEC_MPEG2VIDEO,
  KIRINO_CODEC_H264,
  KIRINO_CODEC_AAC,
  KIRINO_CODEC_ARIB_CAPTION
} KirinoCodec;

typedef enum {
  KIRINO_MEDIA_UNKNOWN,
  KIRINO_MEDIA_VIDEO,
  KIRINO_MEDIA_AUDIO,
  KIRINO_MEDIA_CAPTION
} KirinoMediaKind;

typedef struct {
  uint16_t service_id;
  int32_t track_id; /* transport PID */
  KirinoCodec codec;
  KirinoMediaKind kind;
  int32_t time_base_num, time_base_den;
  const uint8_t *codec_config;
  size_t codec_config_size;
} KirinoTrackView;

typedef struct {
  uint16_t service_id;
  bool selected;
} KirinoServiceView;

typedef struct {
  const KirinoServiceView *services;
  size_t service_count;
  const KirinoTrackView *tracks;
  size_t track_count;
  uint16_t selected_service_id;
  uint64_t epoch;
} KirinoCatalogView;

typedef struct {
  uint16_t service_id;
  int32_t track_id;
  KirinoCodec codec;
  KirinoTime pts, dts, duration;
  uint64_t epoch;
  bool corrupt;
  const uint8_t *payload;
  size_t payload_size;
  int64_t physical_offset; /* -1 when unavailable */
  bool random_access;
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
