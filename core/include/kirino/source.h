/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_SOURCE_H
#define KIRINO_SOURCE_H
#include "kirino/types.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Current byte capabilities. seekable does not imply a known duration or a
 * known seek time range. The worker queries info again for size/seek. */
typedef struct {
  bool finite, seekable, length_known;
  uint64_t length;
} KirinoSourceInfo;

typedef enum { KIRINO_SEEK_SET, KIRINO_SEEK_CUR, KIRINO_SEEK_END } KirinoSeekWhence;

typedef struct {
  KirinoStatus status;
  size_t count;
  uint64_t physical_offset;
} KirinoReadResult;

typedef struct {
  KirinoStatus status;
  int64_t actual_offset;
} KirinoSeekResult;

/* physical_offset and actual_offset are byte positions in the source resource.
 * The initial read may begin at a nonzero position. Demux uses that position as
 * its logical origin and reports observed physical coordinates on packets.
 * read/seek/info are serialized by the caller's worker. read may wait for data;
 * cancel must unblock it. AGAIN is retried inside that worker, never given to
 * the TS demuxer as temporary EOF. Callbacks must not throw C++ exceptions.
 * cancel/retain/release must be thread-safe, including during open. */
typedef struct {
  void *context;
  KirinoSourceInfo (*info)(void *);
  KirinoReadResult (*read)(void *, uint8_t *, size_t);
  KirinoSeekResult (*seek)(void *, int64_t, KirinoSeekWhence);
  void (*cancel)(void *);
  void (*retain)(void *);
  void (*release)(void *);
} KirinoSource;
#ifdef __cplusplus
}
#endif
#endif
