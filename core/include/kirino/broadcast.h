/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_BROADCAST_H
#define KIRINO_BROADCAST_H
#include "analysis.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoBroadcast KirinoBroadcast;
typedef struct KirinoBroadcastSnapshot KirinoBroadcastSnapshot;

enum {
  KIRINO_BROADCAST_CATALOG = 1u,
  KIRINO_BROADCAST_RAW = 2u,
  KIRINO_BROADCAST_RESOURCES = 4u,
  KIRINO_BROADCAST_EVENTS = 8u
};

typedef struct {
  size_t max_retained_bytes, max_handles;
  size_t max_ingress_sections, max_ingress_bytes, max_process_sections;
  size_t max_services, max_components, max_modules, max_blocks_per_module;
  size_t max_wire_module_bytes, max_expanded_module_bytes, max_metadata_bytes;
  size_t max_resources, max_module_resources, max_multipart_depth;
  size_t max_raw_sections, max_raw_bytes, max_raw_page_sections, max_raw_page_bytes;
  size_t max_events, max_event_bytes, max_dedupe_records, max_dedupe_bytes;
  size_t max_changes, max_reservations, max_waiters, max_copied_bytes;
  size_t max_subscribers, max_subscriber_events, max_subscriber_bytes;
} KirinoBroadcastLimits;

typedef struct {
  uint64_t parse;
  uint64_t text_decode;
  uint64_t raw_copy;
  uint64_t collection_build;
  uint64_t index_build;
  uint64_t assembly;
  uint64_t clock_snapshot;
  uint64_t clock_publication;
  uint64_t module_metadata_copies;
  uint64_t module_metadata_copy_bytes;
  uint64_t resource_metadata_copies;
  uint64_t resource_metadata_copy_bytes;
  uint64_t resource_comparisons;
  uint64_t module_visits;
  uint64_t roster_visits;
  uint64_t change_visits;
  uint64_t cache_equal_items;
  uint64_t cache_equal_bytes;
  uint64_t body_copy_bytes, assembly_copy_bytes, ingress_copy_bytes;
  uint64_t full_reads;
  uint64_t delta_reads;
  uint64_t resource_descriptor_builds;
} KirinoBroadcastWorkCounters;

typedef struct {
  size_t retained_bytes, metadata_bytes, copied_bytes, storage_bytes;
  size_t handles, reservations, waiters;
  size_t control_bytes, metadata_storage_bytes, wire_bytes, expanded_bytes;
  size_t ingress_bytes, raw_bytes, event_bytes;
} KirinoBroadcastRetention;

typedef struct {
  uint32_t mask;
  const uint16_t *services;
  size_t service_count;
  const uint8_t *component_tags;
  size_t component_count;
  const uint16_t *raw_pids;
  size_t raw_pid_count;
} KirinoBroadcastRequest;

typedef struct {
  KirinoObservationID observation;
  uint64_t content_revision, state_revision, request_revision;
} KirinoBroadcastStamp;

typedef struct {
  KirinoBroadcastStamp stamp;
  uint32_t requested_mask, observed_mask;
  KirinoAcquisitionItem catalog, resources, events, raw;
  uint64_t event_sequence, event_loss_revision;
  uint32_t event_loss_reasons;
  uint64_t raw_sequence, raw_diagnostic_revision;
  uint32_t raw_loss_reasons;
  uint64_t publication_sequence, progress_revision, diagnostic_revision;
  uint64_t ingress_gaps;
  size_t retained_bytes, outstanding_handles;
} KirinoBroadcastSummary;

typedef struct {
  KirinoBroadcastWorkCounters counters;
  KirinoBroadcastRetention retention;
  KirinoBroadcastSummary summary;
  size_t module_count, resource_count;
  uint64_t handoff_calls, handoff_total_ns, handoff_max_ns, handoff_p99_upper_ns;
} KirinoBroadcastWork;

KirinoStatus kirino_broadcast_work(KirinoBroadcast *, KirinoBroadcastWork *);

typedef struct {
  uint64_t accepted_sections, invalid_sections, duplicate_sections;
  uint64_t carousel_sections, ingress_dropped;
  uint64_t ingress_retired_drops, ingress_capacity_drops, ingress_budget_drops;
  uint64_t last_drop_epoch, last_drop_offset;
  uint64_t revision;
} KirinoBroadcastDiagnostics;

typedef struct {
  uint8_t tag;
  const uint8_t *bytes;
  size_t size;
} KirinoBroadcastDescriptorView;

typedef struct {
  bool present, entry_point, has_entry_info, has_carousel_info;
  uint8_t transmission_format, data_event_id, start_priority;
  bool event_section, on_demand_retrieval, file_storable;
  bool auto_start, use_xml, default_version, independent, style_for_tv;
  uint8_t document_resolution;
  uint16_t bml_major_version, bml_minor_version;
  bool has_bxml_version;
  uint16_t bxml_major_version, bxml_minor_version;
} KirinoBroadcastBXMLView;

typedef struct {
  uint8_t component_tag;
  bool stored, event_section;
  bool has_component_size, has_transaction_id, has_timeout_dii, has_leak_rate;
  uint32_t component_size, transaction_id, timeout_dii, leak_rate;
  bool has_data_event_count, has_module_count, has_resource_count, has_compressed_size;
  uint32_t data_event_count, module_count, resource_count, compressed_size;
} KirinoBroadcastCarouselView;

typedef struct {
  bool present, valid, has_selector, selector_parsed;
  uint16_t data_component_id;
  uint8_t entry_component;
  const uint8_t *selector_bytes;
  size_t selector_size;
  uint32_t selector_issues;
  uint8_t transmission_format, document_resolution;
  bool auto_start, use_xml, default_version, independent, style_for_tv;
  bool has_bml_version, has_bxml_version;
  uint16_t bml_major_version, bml_minor_version, bxml_major_version, bxml_minor_version;
  const KirinoBroadcastCarouselView *carousels;
  size_t carousel_count;
} KirinoBroadcastDataContentView;

typedef struct {
  KirinoServiceID service;
  uint16_t service_id, pmt_pid, pid;
  uint8_t stream_type, pmt_version;
  bool has_component_tag, has_data_component_id;
  uint8_t component_tag;
  uint16_t data_component_id;
  KirinoBroadcastBXMLView bxml;
  KirinoBroadcastDataContentView data_content;
  const KirinoBroadcastDescriptorView *descriptors;
  size_t descriptor_count;
} KirinoBroadcastComponentView;

typedef struct {
  uint16_t service_id, pmt_pid;
  bool has_original_network_id;
  uint16_t original_network_id;
  uint8_t version;
  const KirinoBroadcastComponentView *components;
  size_t component_count;
  const KirinoBroadcastDescriptorView *descriptors;
  size_t descriptor_count;
} KirinoBroadcastServiceView;

typedef struct {
  uint16_t service_id;
  uint8_t service_type;
} KirinoBroadcastBITServiceView;

typedef struct {
  uint16_t original_network_id;
  uint8_t broadcaster_id;
} KirinoBroadcastAffiliationView;

typedef struct {
  uint16_t descriptor_ordinal;
  uint8_t broadcaster_type;
  bool layout_decoded, has_terrestrial_id;
  uint16_t terrestrial_id;
  const uint8_t *affiliation_ids;
  size_t affiliation_count;
  const KirinoBroadcastAffiliationView *broadcasters;
  size_t broadcaster_count;
  const uint8_t *private_bytes;
  size_t private_size;
} KirinoBroadcastTerrestrialView;

typedef struct {
  uint8_t broadcaster_id;
  bool has_name;
  KirinoSITextView name;
  const KirinoBroadcastDescriptorView *descriptors;
  size_t descriptor_count;
  const KirinoBroadcastBITServiceView *services;
  size_t service_count;
  const KirinoBroadcastTerrestrialView *terrestrial;
  size_t terrestrial_count;
  uint32_t issues;
} KirinoBroadcastBroadcasterView;

typedef struct {
  uint16_t original_network_id;
  uint8_t version;
  bool broadcast_view_propriety;
  const KirinoBroadcastBroadcasterView *broadcasters;
  size_t broadcaster_count;
  const KirinoBroadcastDescriptorView *network_descriptors;
  size_t network_descriptor_count;
} KirinoBroadcastBITView;

typedef struct {
  KirinoBroadcastStamp stamp;
  uint32_t requested_mask, observed_mask;
  KirinoAcquisitionItem catalog;
  uint64_t catalog_revision;
  const KirinoBroadcastServiceView *services;
  size_t service_count;
  const KirinoBroadcastBITView *bits;
  size_t bit_count;
} KirinoBroadcastSnapshotView;
typedef struct KirinoModuleBundle KirinoModuleBundle;
typedef struct KirinoModuleMetadata KirinoModuleMetadata;
typedef struct KirinoResource KirinoResource;
typedef struct KirinoBroadcastWait KirinoBroadcastWait;

/* transaction_id reports the DII that last listed the module and is not part of
   its identity. A DII update that leaves the module unchanged keeps the module
   and its bundles; keys from before the update still identify it. */
typedef struct {
  KirinoObservationID observation;
  KirinoServiceID service;
  uint64_t request_revision, module_revision;
  uint32_t download_id, transaction_id;
  uint16_t pid, module_id;
  uint8_t component_tag, data_event_id, wire_version;
} KirinoModuleKey;

typedef struct {
  uint16_t service_id, module_id;
  uint8_t component_tag;
} KirinoModuleSelector;

typedef enum {
  KIRINO_BROADCAST_ACCESS_AVAILABLE,
  KIRINO_BROADCAST_ACCESS_PENDING,
  KIRINO_BROADCAST_ACCESS_STALE,
  KIRINO_BROADCAST_ACCESS_LIMITED,
  KIRINO_BROADCAST_ACCESS_UNSUPPORTED,
  KIRINO_BROADCAST_ACCESS_CANCELLED,
  KIRINO_BROADCAST_ACCESS_DEADLINE,
  KIRINO_BROADCAST_ACCESS_DISABLED
} KirinoBroadcastAccessState;

typedef struct {
  KirinoBroadcastAccessState state;
  uint32_t reason;
  KirinoModuleBundle *bundle;
} KirinoModuleResult;

typedef struct {
  const char *bytes;
  size_t size;
  bool present;
} KirinoBroadcastStringView;

typedef struct {
  KirinoBroadcastStringView name, value;
} KirinoResourceParameterView;

typedef struct {
  KirinoModuleKey module;
  size_t ordinal, byte_count;
  KirinoBroadcastStringView content_type, content_location, locator;
  const KirinoResourceParameterView *parameters;
  size_t parameter_count;
} KirinoResourceView;

typedef struct {
  KirinoModuleKey key;
  const KirinoResourceView *resources;
  size_t resource_count;
  uint64_t metadata_revision;
} KirinoModuleBundleView;

typedef struct {
  KirinoBroadcastAccessState state;
  uint32_t reasons;
  KirinoModuleMetadata *metadata;
} KirinoModuleMetadataResult;

/* Metadata owners retain descriptors and their index, without pinning body
   buffers. The view has the same complete membership as an acquired bundle. */
KirinoStatus kirino_broadcast_module_metadata(KirinoBroadcast *, const KirinoModuleKey *,
                                              KirinoModuleMetadataResult *);
KirinoStatus kirino_module_bundle_metadata(const KirinoModuleBundle *, KirinoModuleMetadata **);
void kirino_module_metadata_retain(KirinoModuleMetadata *);
void kirino_module_metadata_release(KirinoModuleMetadata *);
const KirinoModuleBundleView *kirino_module_metadata_view(const KirinoModuleMetadata *);
KirinoStatus kirino_module_metadata_reserve_copied_bytes(const KirinoModuleMetadata *, size_t,
                                                         KirinoInformationBytes **);
/* Find the current DII identity, including a module whose blocks are pending.
 */
KirinoStatus kirino_broadcast_module_key(KirinoBroadcast *, const KirinoModuleSelector *,
                                         KirinoModuleKey *);
/* A successful transaction reserves one group handle and all member wrappers.
   Resource handles retain that group; they require no further admission.
   Domain failures return OK with a null bundle. Output bundle is owned. */
KirinoStatus kirino_broadcast_acquire_module(KirinoBroadcast *, const KirinoModuleKey *,
                                             KirinoModuleResult *);
void kirino_module_bundle_retain(KirinoModuleBundle *);
void kirino_module_bundle_release(KirinoModuleBundle *);
const KirinoModuleBundleView *kirino_module_bundle_view(const KirinoModuleBundle *);
KirinoStatus kirino_module_bundle_resource(const KirinoModuleBundle *, size_t, KirinoResource **);
void kirino_resource_retain(KirinoResource *);
void kirino_resource_release(KirinoResource *);
const KirinoResourceView *kirino_resource_view(const KirinoResource *);
KirinoStatus kirino_resource_bytes(const KirinoResource *, const uint8_t **, size_t *);
KirinoStatus kirino_module_bundle_reserve_copied_bytes(const KirinoModuleBundle *, size_t,
                                                       KirinoInformationBytes **);
/* Wait control owners use max_waiters and retained bytes, independently of the
   max_handles limit for retained data owners. A one-handle limit permits a
   wait to acquire one bundle. Zero timeout means 5000ms; maximum 30000ms.
   Poll performs no source I/O.
   Terminal poll is repeatable. Each available result owns a bundle reference.
 */
KirinoStatus kirino_broadcast_wait_begin(KirinoBroadcast *, const KirinoModuleKey *,
                                         uint32_t timeout_ms, KirinoBroadcastWait **);
KirinoStatus kirino_broadcast_wait_poll(KirinoBroadcastWait *, KirinoModuleResult *);
void kirino_broadcast_wait_cancel(KirinoBroadcastWait *);
void kirino_broadcast_wait_release(KirinoBroadcastWait *);
/* Zero limits select defaults. No input, thread or media backend is started. */
KirinoStatus kirino_broadcast_create(const KirinoBroadcastLimits *, KirinoBroadcast **);
void kirino_broadcast_retain(KirinoBroadcast *);
void kirino_broadcast_release(KirinoBroadcast *);
/* Analysis is a serial writer. It retains the collector while attached.
   A collector can be attached to one analysis at a time. NULL detaches. */
KirinoStatus kirino_analysis_set_broadcast(KirinoAnalysis *, KirinoBroadcast *,
                                           const KirinoBroadcastRequest *);
/* Optional remaining_sections receives the queued ingress left after this
   batch, so a periodic caller can drain the queue without polling. */
KirinoStatus kirino_broadcast_process(KirinoBroadcast *, size_t max_sections,
                                      size_t *remaining_sections);
KirinoStatus kirino_broadcast_query(const KirinoBroadcast *, KirinoBroadcastSummary *);
KirinoStatus kirino_broadcast_diagnostics(const KirinoBroadcast *, KirinoBroadcastDiagnostics *);
/* Same content shares immutable collections; acquisition state may differ. */
KirinoStatus kirino_broadcast_snapshot(KirinoBroadcast *, uint64_t known_content_revision,
                                       KirinoBroadcastSnapshot **);
void kirino_broadcast_snapshot_retain(KirinoBroadcastSnapshot *);
void kirino_broadcast_snapshot_release(KirinoBroadcastSnapshot *);
const KirinoBroadcastSnapshotView *kirino_broadcast_snapshot_view(const KirinoBroadcastSnapshot *);
KirinoStatus kirino_broadcast_snapshot_reserve_copied_bytes(const KirinoBroadcastSnapshot *, size_t,
                                                            KirinoInformationBytes **);
#ifdef __cplusplus
}
#endif
#endif
