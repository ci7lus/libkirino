/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_ANALYSIS_RUNNER_H
#define KIRINO_ANALYSIS_RUNNER_H
#include "analysis.h"
#include "broadcast_events.h"
#include "timing.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAnalysisRun KirinoAnalysisRun;
typedef struct KirinoAnalysisResult KirinoAnalysisResult;

enum {
  KIRINO_INFO_INPUT = 1u,
  KIRINO_INFO_INVENTORY = 2u,
  KIRINO_INFO_COMPONENTS = 4u,
  KIRINO_INFO_SERVICES = 8u,
  KIRINO_INFO_EVENTS = 16u,
  KIRINO_INFO_BROADCAST_TIME = 32u,
  KIRINO_INFO_CLOCK_MAPPING = 64u,
  KIRINO_INFO_TRACKS = 128u,
  KIRINO_INFO_CODEC_HEADERS = 256u,
  KIRINO_INFO_DURATION = 512u,
  KIRINO_INFO_APPLICATIONS = 1024u,
  KIRINO_INFO_RAW_SI = 2048u,
  KIRINO_INFO_RESOURCES = 4096u,
  KIRINO_INFO_DATA_EVENTS = 8192u,
  KIRINO_INFO_ALL = KIRINO_INFO_INPUT | KIRINO_INFO_INVENTORY | KIRINO_INFO_COMPONENTS |
                    KIRINO_INFO_SERVICES | KIRINO_INFO_EVENTS | KIRINO_INFO_BROADCAST_TIME |
                    KIRINO_INFO_CLOCK_MAPPING | KIRINO_INFO_TRACKS | KIRINO_INFO_CODEC_HEADERS |
                    KIRINO_INFO_DURATION | KIRINO_INFO_APPLICATIONS | KIRINO_INFO_RAW_SI |
                    KIRINO_INFO_RESOURCES | KIRINO_INFO_DATA_EVENTS
};

typedef enum {
  KIRINO_RUN_ACTIVE,
  KIRINO_RUN_SATISFIED,
  KIRINO_RUN_EOF,
  KIRINO_RUN_BYTE_LIMIT,
  KIRINO_RUN_READ_LIMIT,
  KIRINO_RUN_RETAIN_LIMIT,
  KIRINO_RUN_DEADLINE,
  KIRINO_RUN_CANCELLED,
  KIRINO_RUN_IO_FAILURE,
  KIRINO_RUN_UNSUPPORTED,
  KIRINO_RUN_INVALID_INPUT,
  KIRINO_RUN_NO_MEMORY,
  KIRINO_RUN_SOURCE_CHANGED,
  KIRINO_RUN_STALE
} KirinoAnalysisRunEnd;

typedef struct {
  uint32_t information;
  uint64_t max_input_bytes, max_reads;
  uint32_t max_milliseconds;
  size_t max_retained_bytes, max_snapshots;
  KirinoBroadcastRequest broadcast;
  KirinoBroadcastLimits broadcast_limits;
  KirinoRawRequest raw_request;
  const KirinoModuleSelector *modules;
  size_t module_count;
  KirinoSourceIdentity *identity; /* Retained by the run; NULL creates a new source. */
  KirinoServiceSelector selection;
} KirinoAnalysisRequest;

typedef struct {
  KirinoAnalysisRunEnd end;
  KirinoStatus status;
  uint32_t requested, satisfied, unsupported;
  KirinoInputInfo format;
  KirinoSourceInfo source;
  KirinoAcquisitionSummary acquisition;
  KirinoAcquisitionItem tracks, codec_headers, duration;
  KirinoRecordingTimeInfo recording_time;
  uint64_t source_bytes, source_reads;
  uint64_t media_revision;
  bool media_backend_started;
  size_t retained_bytes;
  uint32_t elapsed_milliseconds;
  KirinoBroadcastSummary broadcast;
  KirinoRawPageEnd raw_end;
} KirinoAnalysisRunState;

typedef struct {
  KirinoModuleSelector selector;
  bool has_key;
  KirinoModuleKey key;
  KirinoBroadcastAccessState state;
  const KirinoModuleBundle *bundle;
} KirinoAnalysisModuleView;

typedef struct {
  KirinoAnalysisRunState state;
  KirinoTransportCapabilities transport_capabilities;
  /* NULL when no SI view is retained, including before backend creation. */
  const KirinoSISnapshot *si;
  const KirinoClockSnapshot *clock;
  const KirinoRecordingOrigin *recording_origin;
  const KirinoMediaCatalog *media;
  const KirinoBroadcastSnapshot *broadcast;
  /* Owned full DII/module observation borrowed from this result. */
  const KirinoBroadcastDelta *broadcast_changes;
  const KirinoRawPage *raw;
  const KirinoBroadcastEventPage *data_events;
  const KirinoBroadcastBaseline *broadcast_baseline;
  const KirinoAnalysisModuleView *modules;
  size_t module_count;
  uint32_t omitted; /* Requested views omitted because retained storage is full. */
} KirinoAnalysisResultView;

/* Already-open source. All operations are serialized except cancel. Zero
 * budgets choose 64 MiB /65536 reads /5000 ms /32 MiB retained /32 handles.
 * Applications/raw/resources use the optional collector without starting media.
 * Resource requests require 1..256 unique module selectors. The first observed
 * DII identity is fixed per selector; a later change terminates STALE and keeps
 * already acquired bundles in the partial result. Their
 * filters are copied during create. Retained storage is partitioned equally
 * between the analysis and broadcast ledgers; exhaustion of either is a limit.
 * Raw zero budgets choose 64 sections/256 KiB. The section target must fit the
 * configured page count. Byte caps can return a partial page at RETAIN_LIMIT.
 * Only the explicit media factory accepts track/header/duration requests.
 * step returns OK for ordinary terminal outcomes; inspect state.end/status.
 * Terminal step is idempotent. Deadline includes idle time after create.
 * Destroy only after active step has returned. cancel unblocks source.read. */
KirinoStatus kirino_analysis_run_create(const KirinoSource *, const KirinoAnalysisRequest *,
                                        KirinoAnalysisRun **);
KirinoStatus kirino_media_analysis_run_create(const KirinoSource *, const KirinoAnalysisRequest *,
                                              KirinoAnalysisRun **);
KirinoStatus kirino_analysis_run_step(KirinoAnalysisRun *);
KirinoStatus kirino_analysis_run_query(const KirinoAnalysisRun *, KirinoAnalysisRunState *);
KirinoStatus kirino_analysis_run_result(KirinoAnalysisRun *, KirinoAnalysisResult **);
void kirino_analysis_run_cancel(KirinoAnalysisRun *);
void kirino_analysis_run_destroy(KirinoAnalysisRun *);
/* Result and borrowed handles/views survive producer destruction. Repeated
 * unchanged requests share an immutable publication; live progress is query's
 * fixed-size state. A result is an observation, not a currentness guarantee. */
const KirinoAnalysisResultView *kirino_analysis_result_view(const KirinoAnalysisResult *);
void kirino_analysis_result_retain(KirinoAnalysisResult *);
KirinoStatus kirino_analysis_result_reserve_copied_bytes(const KirinoAnalysisResult *, size_t,
                                                         KirinoInformationBytes **);
void kirino_analysis_result_release(KirinoAnalysisResult *);
/* Broadcast copies share the collector's copied-byte and retained-byte caps. */
KirinoStatus kirino_analysis_result_reserve_broadcast_copied_bytes(const KirinoAnalysisResult *,
                                                                   size_t,
                                                                   KirinoInformationBytes **);
#ifdef __cplusplus
}
#endif
#endif
