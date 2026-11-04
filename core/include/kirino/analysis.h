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
  KirinoAcquisitionItem acquisition;
  KirinoServiceID selected_service;
  KirinoObservationID observation;
} KirinoServiceSelectionInfo;

typedef struct {
  KirinoObservationID observation;
  uint64_t content_revision, state_revision, clock_mapping_revision, program_history_revision;
  uint64_t typed_content_revision; /* Services/components/events; excludes
                                      time-table ticks. */
  KirinoAcquisitionItem inventory, components, services, events, clock, clock_mapping;
  bool finished;
  KirinoStatus terminal_status;
  KirinoServiceSelectionInfo selection;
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
  size_t max_bytes;                /* Retained wire payload budget; 0 selects the default. */
  size_t max_sections, max_events; /* 0 selects the default. */
  uint64_t max_input_bytes;        /* Per-handle input budget; 0 selects the default. */
  KirinoSourceIdentity *identity;  /* Retained. NULL creates a new source. */
  size_t max_parsed_bytes;         /* Shared parsed nodes and view arrays. */
  size_t max_snapshots, max_snapshot_bytes; /* Outstanding distinct handles
     and all shared snapshot storage. Zero selects each default. */
  KirinoAnalysisMode mode;
  bool observe_clock;        /* Optional selected-service PCR/PES/UTC collection. */
  size_t max_retained_bytes; /* Aggregate retained storage; 0 selects 16 MiB. */
  KirinoTransport transport; /* UNKNOWN uses a canonical hint, otherwise TS. */
  KirinoServiceSelector selection;
  /* Set only for finite, non-live, non-DVR input. A valid limit bounds the elapsed time at the TOT. */
  bool assume_origin_continuity;
  KirinoTime assumed_elapsed_limit;
} KirinoAnalysisConfig;

typedef enum { KIRINO_SI_TEXT_ARIB, KIRINO_SI_TEXT_UTF8 } KirinoSITextEncoding;

typedef struct {
  const uint8_t *raw;
  size_t raw_size;
  const char *utf8;
  size_t utf8_size;
  bool complete;
  size_t invalid_count; /* Malformed or unsupported coding units. */
  KirinoSITextEncoding encoding;
} KirinoSITextView;

typedef struct {
  KirinoTransport kind;

  union {
    struct {
      uint16_t original_network_id, transport_stream_id, service_id;
    } ts;

    struct {
      KirinoMMTContextView context;
      uint16_t original_network_id, tlv_stream_id, service_id;
    } mmt;
  } value;

  bool actual;
} KirinoSISubjectView;

typedef struct {
  KirinoTransport kind;
  uint8_t table_id;

  union {
    struct {
      uint16_t pid;
    } ts;

    struct {
      KirinoMMTContextView context;
      uint16_t packet_id;
    } mmt;
  } value;
} KirinoSISourceView;

typedef enum {
  KIRINO_SI_ASSOCIATION_UNRESOLVED,
  KIRINO_SI_ASSOCIATION_BOUND,
  KIRINO_SI_ASSOCIATION_AMBIGUOUS
} KirinoSIAssociationState;

typedef struct {
  KirinoSIAssociationState state;
  KirinoServiceID service;
} KirinoSIAssociationView;

typedef struct {
  KirinoTrackTransportView transport;
  bool has_component_tag;
  uint16_t component_tag;

  union {
    struct {
      bool has_data_component_id, has_caption_timing;
      uint16_t data_component_id;
      uint8_t caption_timing;
    } ts;

    struct {
      bool has_identifier_provenance;
      uint8_t identifier_type;
      uint32_t identifier_scheme;
    } mmt;
  } details;

  KirinoTrackID id; /* Zero without retained identity proof. */
  uint64_t observed_offset;
  bool has_observed_offset;
  const KirinoLanguageView *languages;
  size_t language_count;
  KirinoAudioPresentationLayout declared_audio_layout;
  bool has_main_component, main_component;
} KirinoSIComponentView;

typedef struct {
  KirinoServiceTransportView transport;
  KirinoSITextView name;
  const KirinoSIComponentView *components;
  size_t component_count;
  KirinoSIState state; /* Publication quality, not live acquisition. */
  KirinoServiceID id;  /* Zero without retained identity proof. */

  union {
    struct {
      uint16_t original_network_id, pmt_pid;
      bool has_original_network_id;
      uint8_t pmt_version;
    } ts;

    struct {
      bool mpt_acquired, has_mpt_source_packet;
      uint16_t mpt_source_packet;
      size_t unsupported_asset_count;
    } mmt;
  } details;
} KirinoSIServiceView;

typedef enum {
  KIRINO_SI_DESCRIPTOR_UNKNOWN,
  KIRINO_SI_DESCRIPTOR_SUPPORTED,
  KIRINO_SI_DESCRIPTOR_UNSUPPORTED,
  KIRINO_SI_DESCRIPTOR_MALFORMED
} KirinoSIDescriptorSupport;

typedef enum {
  KIRINO_SI_PROFILE_UNCHECKED,
  KIRINO_SI_PROFILE_CONFORMANT,
  KIRINO_SI_PROFILE_WARNING,
  KIRINO_SI_PROFILE_ERROR
} KirinoSIProfileState;

enum {
  KIRINO_SI_EXTENDED_REORDERED = 1u,
  KIRINO_SI_EXTENDED_DUPLICATE = 2u,
  KIRINO_SI_EXTENDED_CONFLICT = 4u,
  KIRINO_SI_EXTENDED_MISSING = 8u,
  KIRINO_SI_EXTENDED_INCONSISTENT_LAST = 16u,
  KIRINO_SI_EXTENDED_MIXED_LANGUAGE = 32u,
  KIRINO_SI_EXTENDED_MALFORMED_ITEM = 64u,
  KIRINO_SI_EXTENDED_CAPACITY = 128u
};

typedef struct {
  uint8_t tag;
  KirinoSIDescriptorSupport support;
  KirinoSIProfileState profile;
  uint32_t profile_issues;
  const uint8_t *raw;
  size_t raw_size;
} KirinoSIDescriptorView;

typedef struct {
  char language[4]; /* ISO 639 three-byte code followed by NUL. */
  KirinoSITextView name, text;
} KirinoSIShortEventView;

typedef struct {
  KirinoSITextView description, value, joined_value;
  uint8_t first_fragment, last_fragment;
  bool complete;
} KirinoSIExtendedItemView;

typedef struct {
  char language[4];
  uint8_t number, last_number;
  bool has_numbers;
  KirinoSITextView text;
  const KirinoSIExtendedItemView *items;
  size_t item_count;
} KirinoSIExtendedFragmentView;

typedef struct {
  char language[4];
  uint8_t declared_last_fragment;
  bool complete, structurally_valid;
  uint32_t issues;
  const KirinoSIExtendedItemView *items;
  size_t item_count;
} KirinoSIExtendedGroupView;

typedef struct {
  uint8_t level1, level2, user1, user2;
} KirinoSIGenreView;

typedef struct {
  KirinoSISubjectView subject;
  KirinoSISourceView source;
  KirinoSIAssociationView association;
  uint8_t service_type;
  bool has_service_type;
  bool eit_schedule, eit_present_following, free_ca_mode;
  uint8_t running_status, version;
  uint64_t observed_offset;
  KirinoSITextView provider, name;
} KirinoSIServiceDetailsView;

typedef struct {
  const KirinoSIShortEventView *short_events;
  size_t short_event_count;
  const KirinoSIExtendedFragmentView *extended_fragments;
  size_t extended_fragment_count;
  const KirinoSIExtendedGroupView *extended_groups;
  size_t extended_group_count;
  const KirinoSIDescriptorView *descriptors;
  size_t descriptor_count;
  bool raw_complete, text_complete, descriptors_complete;
  size_t invalid_text_count;
} KirinoSITSEventDetailsView;

typedef struct {
  KirinoSITextView description, value;
} KirinoSIMMTExtendedItemView;

typedef struct {
  KirinoBytesView language;
  KirinoSITextView title, description, extended_description;
  const KirinoSIMMTExtendedItemView *extended_items;
  size_t extended_item_count;
  KirinoAcquisitionItem raw_descriptors, fragment_structure;
} KirinoSIMMTEventDetailsView;

typedef struct {
  KirinoSISubjectView subject;
  KirinoSISourceView source;
  KirinoSIAssociationView association;
  uint16_t event_id;
  bool following;
  KirinoTime start_time; /* Unix UTC in its timescale; TS is normalized from JST. */
  KirinoTime duration;
  uint8_t running_status;
  bool free_ca_mode;
  const KirinoSIGenreView *genres;
  size_t genre_count;

  union {
    KirinoSITSEventDetailsView ts;
    KirinoSIMMTEventDetailsView mmt;
  } details;

  uint8_t version;
  /* Physical publication offset; TS points to the first source section byte. */
  uint64_t observed_offset;
  KirinoSIState state; /* Publication quality, not live acquisition. */
} KirinoSIEventView;

typedef struct {
  KirinoSISubjectView subject;
  KirinoSISourceView source;
  KirinoSIAssociationView association;
  bool following, has_publication;
  uint8_t version;
  uint64_t observed_offset;
  size_t event_count;
  /* Current acquisition may be partial/stale while complete events remain. */
  KirinoAcquisitionItem acquisition;
} KirinoSIProgramView;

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
  const KirinoSIProgramView *programs;
  size_t program_count;
  const KirinoSIServiceDetailsView *service_details;
  size_t service_details_count;
  const KirinoSISectionView *sections;
  size_t section_count;
  const KirinoSITableView *tables;
  size_t table_count;
  KirinoSIState inventory_state, components_state, sdt_state, eit_state, time_state;
  KirinoTime broadcast_time;
  size_t retained_bytes;
  uint64_t input_bytes, invalid_sections;
  bool finished;
  KirinoStatus terminal_status;
  KirinoAcquisitionSummary acquisition;
  /* Retained table validity; excludes incomplete packet assembly. */
  KirinoAcquisitionItem published_services, published_events;
  KirinoAcquisitionItem raw_sections; /* MMT flattened metadata has no raw sections. */
} KirinoSISnapshotView;

typedef struct {
  KirinoMMTContextView context;
  KirinoMMTNetworkFlow flow;
  uint64_t generation, observed_offset;
} KirinoSIMMTFlowBindingView;

typedef struct {
  KirinoMMTNetworkFlow flow;
  uint8_t version, mode, leap_indicator, stratum;
  /* Raw NTP fixed-point values. No era or Unix UTC conversion is implied. */
  uint64_t reference_ntp, origin_ntp, receive_ntp, transmit_ntp;
  uint64_t observed_offset;
} KirinoSIMMTNTPView;

typedef struct {
  uint32_t mpu_sequence_number;
  uint64_t presentation_ntp;
} KirinoSIMMTMPUTimestampView;

typedef struct {
  uint32_t mpu_sequence_number;
  uint8_t pts_offset_type, leap_indicator;
  uint16_t decoding_time_offset;
  const uint16_t *dts_pts_offsets, *pts_offsets;
  size_t dts_pts_offset_count, pts_offset_count;
  bool uniform_pts_offsets;
} KirinoSIMMTExtendedTimestampView;

typedef struct {
  KirinoBytesView asset_id;
  uint16_t packet_id;
  bool has_declared_timescale;
  uint32_t declared_timescale;
  const KirinoSIMMTMPUTimestampView *timestamps;
  size_t timestamp_count;
  const KirinoSIMMTExtendedTimestampView *extended_timestamps;
  size_t extended_timestamp_count;
} KirinoSIMMTAssetTimingView;

typedef struct {
  KirinoServiceID id;
  KirinoServiceTransportView transport;
  uint16_t source_packet_id;
  uint8_t version, mode;
  /* Zero means no IP binding was proven when this complete MPT was received. */
  uint64_t route_generation, observed_offset;
  const KirinoSIMMTAssetTimingView *assets;
  size_t asset_count;
} KirinoSIMMTMPTEvidenceView;

typedef struct {
  KirinoObservationID observation;
  uint64_t revision;
  KirinoAcquisitionItem routes, ntp, mpt;
  const KirinoSIMMTFlowBindingView *flow_bindings;
  size_t flow_binding_count;
  const KirinoSIMMTNTPView *ntp_observations;
  size_t ntp_observation_count;
  const KirinoSIMMTMPTEvidenceView *mpt_observations;
  size_t mpt_observation_count;
} KirinoSIMMTEvidenceView;

/* Retained consumer copies share the same optional-information storage quota.
 * A lease has no snapshot slot. Release after the last immutable copy owner. */
typedef struct KirinoInformationBytes KirinoInformationBytes;
KirinoStatus kirino_si_reserve_copied_bytes(const KirinoSISnapshot *, size_t,
                                            KirinoInformationBytes **);
size_t kirino_si_available_copied_bytes(const KirinoSISnapshot *);
void kirino_information_bytes_release(KirinoInformationBytes *);
/* Single-threaded feed/snapshot/finish per handle. Feed contiguous physical
 * bytes of 188/192/204-byte TS or raw TLV, beginning at any offset. Discontinuities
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
/* Configured SI backend stages, separate from classification and track output
 * proof. Classified results additionally constrain observed input profiles. */
KirinoStatus kirino_analysis_transport_capabilities(const KirinoAnalysis *,
                                                    KirinoTransportCapabilities *);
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
/* Snapshot-owned raw evidence. NULL for TS; availability is separate from
 * current-route eligibility, media-to-UTC mapping and restart eligibility. */
const KirinoSIMMTEvidenceView *kirino_si_snapshot_mmt_evidence(const KirinoSISnapshot *);
void kirino_si_snapshot_retain(KirinoSISnapshot *);
void kirino_si_snapshot_release(KirinoSISnapshot *);
#ifdef __cplusplus
}
#endif
#endif
