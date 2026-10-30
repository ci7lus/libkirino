// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "information.hpp"
#include "provider_context.hpp"
#include <algorithm>
#include <map>
#include <memory_resource>

namespace aribtlv {
struct MhEitSection;
struct MhSdtSnapshot;
struct MhTotInfo;
struct FlowBinding;
struct NtpObservation;
struct MptSnapshot;
} // namespace aribtlv

namespace kirino::mmt {
class Catalog {
  class Workspace final : public std::pmr::memory_resource {
    struct Block;
    Budget budget_;
    std::shared_ptr<const Reservation> owner_;
    void *do_allocate(size_t, size_t) override;
    void do_deallocate(void *, size_t, size_t) override;

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
      return this == &other;
    }

  public:
    Workspace(Budget budget, std::shared_ptr<const Reservation> owner)
        : budget_(std::move(budget)), owner_(std::move(owner)) {}
  };

  static std::shared_ptr<Workspace> make_workspace(Budget &);

  template <class Key, class Version> class ReceiptIssues {
    struct Issue {
      Version version;
      uint32_t reasons;
    };

    struct Entry {
      Key key;
      Issue issue;
    };

    std::pmr::vector<Entry> values_;
    size_t maximum_;
    bool overflow_ = false;

    auto position(const Key &key) {
      return std::find_if(values_.begin(), values_.end(),
                          [&](const auto &entry) { return entry.key == key; });
    }

  public:
    ReceiptIssues(size_t maximum, std::pmr::memory_resource *resource)
        : values_(resource), maximum_(maximum) {
      if (maximum > values_.max_size())
        throw api::Error{KIRINO_LIMIT};
      values_.reserve(maximum);
    }

    const Issue *find(const Key &key) const {
      const auto found = std::find_if(values_.begin(), values_.end(),
                                      [&](const auto &entry) { return entry.key == key; });
      return found == values_.end() ? nullptr : &found->issue;
    }

    void record(const Key &key, Version version, uint32_t reasons) noexcept {
      const auto found = position(key);
      if (found != values_.end())
        found->issue = {version, reasons};
      else if (values_.size() < maximum_)
        values_.push_back({key, {version, reasons}});
      else
        overflow_ = true;
    }

    void repeat(const Key &key, Version version) {
      const auto issue = find(key);
      if (issue && issue->version == version && issue->reasons == KIRINO_ACQUISITION_REASON_LIMIT)
        values_.erase(position(key));
    }

    void published(const Key &key) {
      const auto found = position(key);
      if (found != values_.end())
        values_.erase(found);
    }

    uint32_t reasons() const {
      uint32_t result = overflow_ ? KIRINO_ACQUISITION_REASON_LIMIT : 0;
      for (const auto &entry : values_)
        result |= entry.issue.reasons;
      return result;
    }

    void reset() {
      values_.clear();
      overflow_ = false;
    }
  };

  struct Pending {
    uint8_t version = 0, last = 0, repeat_mask = 0;
    uint64_t route_generation = 0;
    bool active = false, conflict = false, limited = false, unsupported = false;
    std::array<std::shared_ptr<const PFSection>, 2> slots;

    size_t events() const {
      return size_t(slots[0] && slots[0]->event.has_value()) +
             size_t(slots[1] && slots[1]->event.has_value());
    }

    size_t sections() const { return size_t(bool(slots[0])) + size_t(bool(slots[1])); }
  };

  Budget budget_;
  std::shared_ptr<Workspace> resource_;
  KirinoObservationID observation_;
  std::pmr::map<ProgramSubject, Pending> pending_;
  ReceiptIssues<TableSource, uint8_t> service_issues_;
  ReceiptIssues<std::pair<ContextKey, uint16_t>, int64_t> time_issues_;
  ReceiptIssues<ContextKey, uint64_t> route_issues_;
  ReceiptIssues<UdpFlow, uint64_t> ntp_issues_;
  ReceiptIssues<uint64_t, uint64_t> mpt_issues_;
  std::shared_ptr<const Information> current_;
  InformationState state_;
  InformationSink *sink_ = nullptr;
  void commit(std::shared_ptr<const Information>) noexcept;
  bool events_limited_ = false;
  uint64_t unsupported_sections_ = 0;

  size_t evidence_limit() const {
    return std::min<size_t>(64, budget_.limits().max_information_subjects);
  }
  enum class Change { typed, clock, route };
  std::shared_ptr<Information> updated_root(Change = Change::typed);
  void apply_scope(Information &, ProgramSubject, uint8_t, uint8_t, uint64_t);
  void remember_scope(ProgramSubject, uint8_t, uint8_t, uint64_t);
  std::shared_ptr<const PFSection> copy_section(const aribtlv::MhEitSection &);
  void accept_section(const aribtlv::MhEitSection &);
  void accept_services(const aribtlv::MhSdtSnapshot &);
  void accept_time(const aribtlv::MhTotInfo &);
  void accept_flow(const aribtlv::FlowBinding &);
  void accept_ntp(const aribtlv::NtpObservation &);
  void accept_mpt(const aribtlv::MptSnapshot &, KirinoServiceID);
  void refresh_state();

  struct LogicalUsage {
    size_t events = 0, sections = 0;
  };

  LogicalUsage other_information(const ProgramSubject &) const;

public:
  Catalog(KirinoObservationID, Budget);

  void set_sink(InformationSink *sink) noexcept { sink_ = sink; }

  std::shared_ptr<std::pmr::memory_resource> workspace() const { return resource_; }

  std::shared_ptr<Information> prepare_membership();
  void stage_inventory(Information &, std::shared_ptr<const Inventory>);
  void commit_membership(std::shared_ptr<const Information>) noexcept;
  KirinoStatus accept(const aribtlv::MhEitSection &);
  KirinoStatus accept(const aribtlv::MhSdtSnapshot &);
  KirinoStatus accept(const aribtlv::MhTotInfo &);
  KirinoStatus accept(const aribtlv::FlowBinding &);
  KirinoStatus accept(const aribtlv::NtpObservation &);
  KirinoStatus accept(const aribtlv::MptSnapshot &, KirinoServiceID);
  void reset(KirinoObservationID);

  std::shared_ptr<const Information> snapshot() const { return current_; }

  InformationState state() const { return state_; }

  KirinoAcquisitionItem program_state(const ProgramSubject &) const;
  KirinoAcquisitionItem service_state(const TableSource &) const;
};
} // namespace kirino::mmt
