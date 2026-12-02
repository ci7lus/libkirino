// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "analysis/budget.hpp"
#include "api/status_boundary.hpp"
#include "catalog/service_selection.hpp"
#include "detail/section_assembler.hpp"
#include "detail/table_parser.hpp"
#include "detail/time_table.hpp"
#include "mmt/information.hpp"
#include "mmt/sample.hpp"
#include "si_work.hpp"
#include "storage/retained_budget.hpp"
#include "timing/mmt_clock_receipt.hpp"
#include "timing/recording_origin.hpp"
#include "transport/ts_framer.hpp"
#include <atomic>
#include <compare>
#include <deque>
#include <functional>
#include <kirino/analysis.h>
#include <kirino/timing.h>

namespace kirino::broadcast {
class BroadcastLease;
class BroadcastBudget;
struct CatalogContent;
} // namespace kirino::broadcast
struct KirinoBroadcast;
struct KirinoMMTApplicationData;

namespace kirino::timing {
class ClockJournal;
struct PFHistory;
} // namespace kirino::timing

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <variant>

namespace kirino::analysis {
using Bytes = std::vector<uint8_t>;

struct SiTextResult {
  std::string utf8;
  bool complete = false;
  size_t invalid_count = 0;
};

SiTextResult decode_si_text(const uint8_t *, size_t);

struct TableKey {
  uint16_t pid = 0, extension = 0, tsid = 0, onid = 0;
  uint8_t id = 0;
  auto operator<=>(const TableKey &) const = default;
};

using ParsedSection =
    std::variant<kirino::broadcast::ProgramAssociationSection, kirino::broadcast::ProgramMapSection,
                 kirino::si::SdtSnapshot, kirino::si::EitSnapshot, kirino::si::TotSnapshot>;

struct SectionData {
  std::unique_ptr<Reservation> reservation;
  std::vector<std::byte> raw;
  ParsedSection parsed;
  void account(const std::shared_ptr<Budget> &);
};

struct Section {
  std::shared_ptr<const SectionData> data;
  uint64_t offset = 0;
  size_t events = 0;
  uint64_t completion_offset = 0;

  const std::vector<std::byte> &raw() const { return data->raw; }
};

struct TrackIdentityProof {
  uint16_t pid;
  uint8_t stream_type;
  KirinoTrackID id;
  uint64_t offset;
};

struct IdentityProofs {
  std::unique_ptr<Reservation> reservation;
  KirinoServiceID service{};
  std::vector<std::pair<uint16_t, KirinoServiceID>> services;
  std::vector<TrackIdentityProof> tracks;
};

struct TableState {
  std::map<uint8_t, Section> published, pending;
  uint8_t published_version = 0, pending_version = 0, last = 0;
  bool invalid = false, conflict = false;
};

struct Table : TableState {
  std::unique_ptr<Reservation> pf_reservation;
  std::unique_ptr<TableState> pf;
  std::optional<IdentityProofs> identities;
};

struct EventDetails {
  std::vector<KirinoSIShortEventView> short_events;
  std::vector<KirinoSIExtendedFragmentView> extended_fragments;
  std::vector<KirinoSIExtendedGroupView> extended_groups;
  std::vector<std::vector<KirinoSIExtendedItemView>> fragment_items, group_items;
  std::vector<KirinoSIGenreView> genres;
  std::vector<KirinoSIDescriptorView> descriptors;
};

struct Content {
  std::unique_ptr<Reservation> reservation;
  std::vector<std::shared_ptr<const SectionData>> owners;
  std::vector<std::vector<KirinoSIComponentView>> component_storage;
  std::vector<KirinoSIServiceView> services;
  std::vector<KirinoSIEventView> events;
  std::vector<EventDetails> event_details;
  std::vector<KirinoSIServiceDetailsView> service_details;
  void account(const std::shared_ptr<Budget> &);
};

struct ProgramPublication {
  std::shared_ptr<const Content> content;
  KirinoObservationID observation{};
  uint64_t offset = 0;
};

struct Roster {
  std::unique_ptr<Reservation> reservation;
  std::vector<std::shared_ptr<const SectionData>> owners;
  std::vector<KirinoSISectionView> sections;
  std::vector<KirinoSITableView> tables;
  std::vector<KirinoSIProgramView> programs;
  void account(const std::shared_ptr<Budget> &);
};

std::span<const std::byte> bytes(std::span<const uint8_t>);
KirinoSITextView text_view(const kirino::si::AribString &);
KirinoSIState table_state(const TableState &);
const TableState &pf_table(const Table &);
KirinoSIState pf_table_state(const Table &);
bool accept_pf(Table &, const Section &, uint8_t version, uint8_t number, size_t max_events);
} // namespace kirino::analysis

struct KirinoInformationBytes {
  std::shared_ptr<kirino::broadcast::BroadcastLease> broadcast_lease;
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  kirino::storage::RetainedLease retained_lease;
};

namespace kirino::analysis {
KirinoStatus reserve_copied_bytes(std::shared_ptr<Budget>, size_t, KirinoInformationBytes **);
}

struct KirinoSISnapshot {
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  std::atomic<size_t> references{1};
  KirinoSISnapshotView view{};
  std::shared_ptr<const kirino::analysis::Content> content;
  std::shared_ptr<const kirino::analysis::Roster> roster;
  std::shared_ptr<const kirino::timing::PFHistory> pf_history;
  std::shared_ptr<const void> mmt_projection;
  std::shared_ptr<const kirino::mmt::Information> mmt_information;
  KirinoSIMMTEvidenceView mmt_evidence{};
};

namespace kirino::analysis {
struct TSState {
  KirinoAnalysisConfig config;
  selection::Intent selection;
  uint16_t selected_sid = 0;
  bool selection_retired = false;

  uint16_t collection_service() const { return programs_only ? 0 : selected_sid; }

  bool matches_selection(KirinoServiceID id) const {
    const auto *canonical = std::get_if<selection::Canonical>(&selection);
    return !canonical || (!selection_retired && canonical->value.source.value == id.source.value &&
                          canonical->value.value == id.value);
  }

  bool accepts_service(KirinoServiceID id) const { return programs_only || matches_selection(id); }

  bool accepts_ts_subject(uint16_t tsid, uint16_t sid) const;
  kirino::timing::RecordingOriginState recording_origin;
  std::unique_ptr<KirinoRecordingOrigin, decltype(&kirino_recording_origin_release)>
      dvr_recording_origin{nullptr, kirino_recording_origin_release};
  uint64_t dvr_origin_revision = 0;

  const KirinoRecordingOriginView &recording_origin_view() const {
    return dvr_recording_origin ? dvr_recording_origin->view : recording_origin.view();
  }

  KirinoRecordingOrigin *recording_origin_publication();
  bool update_dvr_recording_origin(const KirinoRecordingOrigin &);
  KirinoBroadcast *broadcast = nullptr;
  std::map<uint16_t, std::unique_ptr<kirino::broadcast::BroadcastLease>> broadcast_pids;
  std::shared_ptr<const kirino::broadcast::CatalogContent> broadcast_subscription_content;
  std::shared_ptr<kirino::broadcast::BroadcastBudget> broadcast_subscription_budget;
  uint64_t broadcast_subscription_generation = UINT64_MAX;
  size_t broadcast_retained = 0;
  std::set<uint16_t> broadcast_subscriptions;
  void update_broadcast_subscriptions();
  std::unique_ptr<kirino::timing::ClockJournal> clocks;
  KirinoSourceIdentity *identity = nullptr;
  TSState *program_authority = nullptr;
  bool owns_roster = true, programs_only = false;
  KirinoAcquisitionSummary summary{};
  KirinoAcquisitionItem published_services_state{}, published_events_state{};
  kirino::broadcast::TSSectionExtractor assembler;
  std::shared_ptr<kirino::analysis::Budget> budget;
  std::set<uint16_t> pmt_pids;
  std::map<kirino::analysis::TableKey, kirino::analysis::Table> tables;
  std::optional<kirino::analysis::TableKey> current_pat;
  std::function<void(const kirino::analysis::TableKey &, const kirino::analysis::Table &, uint8_t,
                     uint64_t, uint64_t)>
      program_table_receipt;
  kirino::transport::TSFramer framer;
  std::map<uint16_t, unsigned> partial_kinds;
  uint64_t next_offset = 0, input_bytes = 0, invalid_sections = 0, sequence = 0, clock_offset = 0,
           clock_sequence = 0, roster_revision = 0;
  KirinoTime broadcast_time{};
  uint32_t limited_kinds = 0, stale_kinds = 0;
  uint64_t discarded_input_bytes = 0, evicted_sections = 0;
  size_t catalog_sections = 0;
  uint64_t collection_revision = 0;
  uint64_t media_content_revision = 0;
  uint64_t roster_owner = 0;
  bool has_offset = false, finished = false;
  KirinoStatus terminal = KIRINO_OK;
  std::shared_ptr<const kirino::analysis::Content> content_cache;
  std::shared_ptr<const kirino::analysis::Content> program_cache;
  uint64_t program_cache_revision = UINT64_MAX;
  std::deque<kirino::analysis::ProgramPublication> program_history;
  std::map<uint16_t, kirino::analysis::ProgramPublication> initial_programs;
  bool program_history_enabled = false, preparing_programs = false;
  std::shared_ptr<const kirino::analysis::Roster> typed_roster_cache, raw_roster_cache;
  uint64_t content_cache_revision = UINT64_MAX, roster_cache_revision = UINT64_MAX;
  explicit TSState(KirinoAnalysisConfig, TSState *borrowed = nullptr, std::shared_ptr<Budget> = {});
  ~TSState();
  KirinoStatus feed(const uint8_t *, size_t, uint64_t);
  KirinoStatus finish();
  KirinoStatus set_broadcast(KirinoBroadcast *, const KirinoBroadcastRequest *);
  size_t retained_bytes() const;
  size_t section_count() const;
  void enforce_limits() const;
  KirinoAcquisitionSummary state_summary(bool include_fragments) const;
  KirinoServiceSelectionInfo service_selection(uint16_t sid) const;
  void refresh_state();
  void begin_epoch(uint64_t, KirinoObservationID *);
  void reset_epoch(uint64_t, KirinoObservationID);
  void reclaim(unsigned stage);
  void discard_input(size_t remaining);
  void changed(bool content);
  void pump(bool eof = false);
  void feed_framing(std::span<const uint8_t>, uint64_t, bool eof = false);
  void observe(std::span<const uint8_t>, uint64_t);
  void accept(const kirino::broadcast::TSSectionObservation &);
  KirinoSISnapshot *snapshot(uint32_t flags);
  std::shared_ptr<const kirino::analysis::Content> published_content();
  std::shared_ptr<const kirino::analysis::Content> program_content();
  void remember_programs(uint64_t, uint16_t first_service = 0);
  std::shared_ptr<const kirino::analysis::Content> pf_content(const kirino::analysis::TableKey &,
                                                              KirinoServiceID);
  void enable_program_history();
};

struct MMTState {
  struct Impl;
  std::unique_ptr<Impl> impl;
  explicit MMTState(KirinoAnalysisConfig, std::shared_ptr<Budget> = {});
  ~MMTState();
  KirinoStatus set_application_data(KirinoMMTApplicationData *, KirinoServiceID);
  KirinoStatus feed(const uint8_t *, size_t, uint64_t);
  KirinoStatus finish();
  KirinoStatus begin_epoch(uint64_t, KirinoObservationID *);
  KirinoAcquisitionSummary summary() const;
  KirinoAnalysisProgress progress() const;
  KirinoSISnapshot *snapshot();
  KirinoSourceIdentity *identity() const;
  bool continuous() const;
  bool has_offset() const;
  kirino::timing::RecordingOriginState &recording_origin();
  const kirino::timing::RecordingOriginState &recording_origin() const;
  KirinoClockSnapshot *clock_snapshot();
  KirinoClockPublication *clock_publication();
  uint64_t clock_revision() const noexcept;
  std::optional<kirino::timing::MMTClockReceipt> application_clock(uint64_t offset) const noexcept;
  KirinoStatus seed_recording_origin(const KirinoRecordingOrigin &);
  bool has_pending_dvr_origin(const KirinoRecordingOrigin &, KirinoServiceID,
                              uint64_t origin_identity, int64_t timeline) const;
  void confirm_recording_service(const mmt::Parser &);
  void certify_recording_head(int64_t timeline_origin, uint64_t head_begin, uint64_t head_end,
                              const std::shared_ptr<const KirinoClockEvidence> &);
  std::shared_ptr<const KirinoClockEvidence> bind_sample_clock(KirinoSourceIdentity *,
                                                               const mmt::SampleClockInput &,
                                                               const mmt::Parser &, mmt::Budget);
  // Recording origin evidence from the demux's playback parser. Every sample is
  // reported before it is bound, so lost media continuity is seen even without a clock.
  void observe_recording_continuity(const mmt::Sample &, const mmt::Parser &);
  // A qualified head component of the selected service; component_count is the
  // number of its audio and video tracks.
  void observe_recording_head(const std::shared_ptr<const KirinoClockEvidence> &,
                              KirinoTime head_media, size_t component_count, bool input_head,
                              bool anchor, bool rounded);
  // A bound audio or video sample of the selected service.
  void observe_recording_sample(const KirinoClockEvidence &);
  void invalidate_recording_head(KirinoRecordingOriginReason);
  std::shared_ptr<Budget> budget() const;
};

} // namespace kirino::analysis

struct KirinoAnalysis {
  std::atomic<size_t> references{1};
  explicit KirinoAnalysis(KirinoAnalysisConfig config,
                          std::shared_ptr<kirino::analysis::Budget> = {});
  ~KirinoAnalysis();
  kirino::analysis::TSState *ts() noexcept;
  const kirino::analysis::TSState *ts() const noexcept;
  kirino::analysis::MMTState *mmt() noexcept;
  const kirino::analysis::MMTState *mmt() const noexcept;
  std::shared_ptr<kirino::analysis::Budget> budget() const;

private:
  std::variant<std::unique_ptr<kirino::analysis::TSState>,
               std::unique_ptr<kirino::analysis::MMTState>>
      state;
};
