// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clock_map.hpp"
#include "mmt/clock.hpp"
#include "mmt/information.hpp"
#include <deque>

namespace kirino::timing {
struct MMTClockRoot {
  ClockReservation reservation;
  mmt::ContextKey context;
  mmt::UdpFlow flow;
  std::vector<uint8_t> package, asset;
  KirinoServiceID service{};
  uint16_t packet = 0, source_packet = 0;
  uint64_t route_generation = 0, serial = 0;
  uint8_t version = 0;
  bool has_timestamp = false, has_extended = false;
  mmt::MappingReceipt timestamp_receipt{}, extended_receipt{};
  KirinoMMTMappingReceiptsView supporting_receipts{};
  mmt::Range receipt{};
  uint32_t timescale = 0;
  mmt::MpuTimestamp timestamp;
  mmt::MpuExtendedTimestamp extended;
  std::weak_ptr<const KirinoClockEvidence> evidence;
};

struct MMTClockReceipt {
  mmt::UdpFlow flow;
  uint64_t offset = 0, ntp = 0;
  int32_t era = 0;
  uint8_t leap = 0;
  int8_t precision = 0;
  int64_t utc = 0, uncertainty_us = 0;
  bool qualified = false;
};

struct MMTCalendarReceipt {
  uint64_t offset = 0;
  int64_t unix_ms = 0;
  std::optional<MMTClockReceipt> before, after;
};

struct MMTPFPublication {
  mmt::ProgramSubject subject;
  KirinoServiceID service{};
  KirinoSIAssociationState association = KIRINO_SI_ASSOCIATION_UNRESOLVED;
  uint8_t version = 0;
  uint64_t offset = 0, route_generation = 0, gap_serial = 0;
  std::optional<mmt::Event> present, following;
  std::optional<MMTClockReceipt> before, after;
  ClockReservation reservation;
  std::array<KirinoSIEventView, 2> views{};
  std::array<std::vector<KirinoSIMMTExtendedItemView>, 2> items;
  std::array<std::vector<KirinoSIGenreView>, 2> genres;
};

struct MMTClockHistory {
  ClockReservation reservation;
  std::vector<std::shared_ptr<const MMTClockRoot>> mappings, conflicts;
  std::vector<std::shared_ptr<const KirinoClockEvidence>> points;
  std::vector<MMTClockReceipt> ntp;
  std::vector<std::shared_ptr<const MMTPFPublication>> programs;
  std::optional<MMTCalendarReceipt> calendar;
  std::vector<KirinoServiceID> evicted_services;
  bool eviction_overflow = false, calendar_domain_unresolved = false;
  uint64_t gap_serial = 0;
  bool limited = false, conflicting = false;
};

class MMTClockJournal final : public mmt::InformationSink {
  std::shared_ptr<analysis::Budget> budget_;
  ClockReservation reservation_;
  KirinoObservationID observation_{};
  std::shared_ptr<const KirinoClockJournalIdentity> identity_;

  struct Mapping {
    std::shared_ptr<const MMTClockRoot> source;
    std::shared_ptr<const KirinoClockEvidence> evidence;
    uint64_t confirmed = 0;
    bool conflict = false, membership_confirmed = false;
  };

  std::vector<Mapping> mappings_;
  std::vector<std::shared_ptr<const MMTPFPublication>> programs_;
  std::array<MMTClockReceipt, 64> ntp_{};
  size_t ntp_count_ = 0;
  // The newest MH-TOT is checked against the NTP after it; until then the
  // previous checked one applies.
  std::optional<MMTCalendarReceipt> calendar_, checked_calendar_;

  const std::optional<MMTCalendarReceipt> &applied_calendar() const {
    return calendar_ && !calendar_->after && checked_calendar_ ? checked_calendar_ : calendar_;
  }

  uint64_t serial_ = 0, revision_ = 0, gap_serial_ = 0;
  std::optional<uint64_t> missed_through_;
  std::array<KirinoServiceID, 64> evicted_services_{};
  size_t evicted_count_ = 0;
  bool eviction_overflow_ = false, calendar_domain_unresolved_ = false;
  bool limited_ = false, conflicting_ = false, mapping_limited_ = false, binding_limited_ = false;
  void collect(const mmt::Information &);
  void collect_program(const mmt::Information &, const mmt::PresentFollowing &,
                       const mmt::ScopeReceipt &);
  bool evict() noexcept;
  void drop_program() noexcept;
  std::shared_ptr<const MMTClockHistory> history();
  MMTClockJournal(std::shared_ptr<analysis::Budget>, KirinoObservationID, ClockReservation);

public:
  static std::unique_ptr<MMTClockJournal> create(std::shared_ptr<analysis::Budget>,
                                                 KirinoObservationID);
  void published(const mmt::Information &) noexcept override;
  void program_received(const mmt::Information &, const mmt::ScopeReceipt &) noexcept override;
  void reset(KirinoObservationID);

  KirinoAcquisitionItem acquisition() const noexcept {
    return {mappings_.empty() && !missed_through_ ? KIRINO_ACQUISITION_UNOBSERVED
                                                  : KIRINO_ACQUISITION_PARTIAL,
            (limited_ || mapping_limited_ || binding_limited_ || missed_through_)
                ? uint32_t(KIRINO_ACQUISITION_REASON_LIMIT)
                : (std::any_of(mappings_.begin(), mappings_.end(),
                               [](const auto &m) { return m.conflict; })
                       ? uint32_t(KIRINO_ACQUISITION_REASON_CONFLICT)
                       : uint32_t(KIRINO_ACQUISITION_REASON_INCOMPLETE))};
  }

  void binding_limit() noexcept {
    if (!binding_limited_) {
      binding_limited_ = true;
      ++revision_;
    }
  }

  uint64_t revision() const noexcept { return revision_; }

  // The recording origin is the analysis reducer's view and the owner of its
  // transport bytes, carried as given.
  KirinoClockSnapshot *snapshot(KirinoAcquisitionItem, const KirinoRecordingOriginView &,
                                std::shared_ptr<const void>);
  KirinoClockPublication *publication(const KirinoRecordingOriginView &,
                                      std::shared_ptr<const void>);
  // project_mmt_clock over the current journal, without copying its history.
  KirinoClockPointView project(const KirinoClockEvidence &, int64_t requested) const;
  std::shared_ptr<const KirinoClockEvidence> bind(const mmt::SampleClockInput &,
                                                  const mmt::Information &raw,
                                                  const mmt::Information &media, mmt::Budget);
};

KirinoClockPointView project_mmt_clock(const KirinoClockEvidence &, const MMTClockHistory &,
                                       int64_t requested);
KirinoStatus project_mmt_program(const KirinoSISnapshot *, const KirinoClockSnapshot *,
                                 const KirinoClockPublication *, KirinoServiceID, KirinoClockStamp,
                                 KirinoProgramProjection **);
} // namespace kirino::timing
