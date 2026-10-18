/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_ANALYSIS_H
#define KIRINO_ANALYSIS_H
#include "catalog.h"
#include "input.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KirinoAnalysis KirinoAnalysis;
typedef struct KirinoSISnapshot KirinoSISnapshot;

typedef enum {
  KIRINO_SI_MISSING,
  KIRINO_SI_PARTIAL,
  KIRINO_SI_COMPLETE,
  KIRINO_SI_INVALID
} KirinoSIState;

typedef enum {
  KIRINO_ACQUISITION_UNOBSERVED,
  KIRINO_ACQUISITION_PARTIAL,
  KIRINO_ACQUISITION_AVAILABLE,
  KIRINO_ACQUISITION_ABSENT,
  KIRINO_ACQUISITION_UNSUPPORTED,
  KIRINO_ACQUISITION_STALE
} KirinoAcquisitionState;

enum {
  KIRINO_ACQUISITION_REASON_INVALID = 1u,
  KIRINO_ACQUISITION_REASON_CONFLICT = 2u,
  KIRINO_ACQUISITION_REASON_INCOMPLETE = 4u,
  KIRINO_ACQUISITION_REASON_LIMIT = 8u
};

typedef struct {
  KirinoAcquisitionState state;
  uint32_t reasons;
} KirinoAcquisitionItem;

typedef struct {
  KirinoObservationID observation;
  uint64_t content_revision, state_revision;
  KirinoAcquisitionItem pat, pmt, services, events, clock;
  bool finished;
  KirinoStatus terminal_status;
} KirinoAcquisitionSummary;

typedef struct {
  KirinoObservationID observation;
  uint64_t input_bytes, next_offset, sequence, invalid_sections;
  uint64_t clock_observed_offset, clock_observation_sequence;
  size_t retained_wire_bytes, retained_parsed_bytes, snapshot_bytes, outstanding_snapshots;
  uint64_t discarded_input_bytes, evicted_sections;
} KirinoAnalysisProgress;

enum { KIRINO_SNAPSHOT_RAW = 1u };

typedef enum { KIRINO_ANALYSIS_FINITE, KIRINO_ANALYSIS_CONTINUOUS } KirinoAnalysisMode;

typedef struct {
  uint16_t service_id;             /* 0 observes all services. */
  size_t max_bytes;                /* Retained wire payload budget; 0 selects the default. */
  size_t max_sections, max_events; /* 0 selects the default. */
  uint64_t max_input_bytes;        /* Per-handle input budget; 0 selects the default. */
  KirinoSourceIdentity *identity;  /* Retained. NULL creates a new source. */
  size_t max_parsed_bytes;         /* Shared parsed nodes and view arrays. */
  size_t max_snapshots, max_snapshot_bytes; /* Outstanding distinct handles
     and all shared snapshot storage. Zero selects each default. */
  KirinoAnalysisMode mode;
} KirinoAnalysisConfig;

typedef struct {
  const uint8_t *raw;
  size_t raw_size;
  const char *utf8;
  size_t utf8_size;
  bool complete;
  size_t invalid_count; /* Malformed or unsupported coding units. */
} KirinoSITextView;

typedef struct {
  uint16_t pid;
  uint8_t stream_type;
  bool has_component_tag;
  uint8_t component_tag;
  KirinoTrackID id; /* Zero if this publication has no retained identity proof. */
  uint64_t observed_offset;
  const KirinoLanguageView *languages;
  size_t language_count;
  KirinoAudioPresentationLayout declared_audio_layout;
  bool has_main_component, main_component;
} KirinoSIComponentView;

typedef struct {
  uint16_t original_network_id, transport_stream_id, service_id;
  bool has_original_network_id;
  KirinoSITextView name;
  const KirinoSIComponentView *components;
  size_t component_count;
  KirinoSIState state; /* Quality of this publication, not live acquisition. */
  KirinoServiceID id;  /* Zero if this publication has no retained identity proof. */
  uint16_t pmt_pid;
  uint8_t pmt_version;
} KirinoSIServiceView;

typedef struct {
  uint16_t original_network_id, transport_stream_id, service_id, event_id;
  bool following;
  KirinoTime start_time; /* Unix UTC seconds, normalized from JST. */
  KirinoTime duration;
  KirinoSITextView name;
  uint8_t table_id, version;
  uint64_t observed_offset; /* Physical first byte of the source section. */
  KirinoSIState state;      /* Quality of this publication, not live acquisition. */
} KirinoSIEventView;

typedef struct {
  uint16_t pid, table_id_extension;
  uint8_t table_id, version, section_number, last_section_number;
  bool published; /* Belongs to the most recent complete current version. */
  uint64_t observed_offset;
  const uint8_t *raw;
  size_t raw_size;
} KirinoSISectionView;

typedef struct {
  uint16_t pid, table_id_extension;
  uint8_t table_id, version;
  size_t received_sections, expected_sections;
  KirinoSIState state;
} KirinoSITableView;

typedef struct {
  const KirinoSIServiceView *services;
  size_t service_count;
  const KirinoSIEventView *events;
  size_t event_count;
  const KirinoSISectionView *sections;
  size_t section_count;
  const KirinoSITableView *tables;
  size_t table_count;
  KirinoSIState pat_state, pmt_state, sdt_state, eit_state, time_state;
  KirinoTime broadcast_time;
  size_t retained_bytes;
  uint64_t input_bytes, invalid_sections;
  bool finished;
  KirinoStatus terminal_status;
  KirinoAcquisitionSummary acquisition;
} KirinoSISnapshotView;

/* Single-threaded feed/snapshot/finish per handle. Feed contiguous physical
 * bytes of 188/192/204-byte TS, beginning at any offset. Discontinuities
 * require a new handle in finite mode, or begin_epoch in continuous mode.
 * Local corruption is counted and discarded. Finite LIMIT is terminal;
 * continuous storage pressure drops SI observations and reports missing/stale
 * acquisition while transport reads continue. finish preserves partial EOF. No
 * I/O, media decoder, GPU or playback clock is created by these functions. */
KirinoStatus kirino_analysis_create(const KirinoAnalysisConfig *, KirinoAnalysis **);
KirinoStatus kirino_analysis_feed(KirinoAnalysis *, const uint8_t *, size_t, uint64_t offset);
/* Fixed-size queries perform no metadata parse, conversion or allocation. */
KirinoStatus kirino_analysis_query(const KirinoAnalysis *, KirinoAcquisitionSummary *);
KirinoStatus kirino_analysis_progress(const KirinoAnalysis *, KirinoAnalysisProgress *);
KirinoStatus kirino_analysis_snapshot(KirinoAnalysis *, uint32_t flags, KirinoSISnapshot **);
KirinoStatus kirino_analysis_finish(KirinoAnalysis *);
KirinoStatus kirino_analysis_begin_epoch(KirinoAnalysis *, uint64_t first_offset,
                                         KirinoObservationID *);
void kirino_analysis_retain(KirinoAnalysis *);
/* Borrowed owner, valid until this handle's final destroy. */
KirinoSourceIdentity *kirino_analysis_identity(const KirinoAnalysis *);
void kirino_analysis_destroy(KirinoAnalysis *);
/* Every view pointer is immutable and valid until the last snapshot release.
 * A retained snapshot survives later feeds and destruction of its analysis. */
const KirinoSISnapshotView *kirino_si_snapshot_view(const KirinoSISnapshot *);
void kirino_si_snapshot_retain(KirinoSISnapshot *);
void kirino_si_snapshot_release(KirinoSISnapshot *);
#ifdef __cplusplus
}
#endif
#endif
