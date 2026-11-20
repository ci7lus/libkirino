// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_data.h"
#include "mmt/application_clock.hpp"
#include "mmt/application_events.hpp"
#include "mmt/application_resources.hpp"
#include "mmt/application_signalling.hpp"
#include "storage/retained_budget.hpp"
#include <atomic>

namespace kirino::analysis {
struct MMTState;
}

namespace kirino::mmt {
struct ApplicationTable;
struct ApplicationWire;
} // namespace kirino::mmt
struct KirinoMMTApplicationSnapshot;

struct KirinoMMTApplicationPage {
  kirino::storage::RetainedLease lease;
  std::atomic<size_t> references{1};
  KirinoMMTApplicationPageView view{};
  std::shared_ptr<const kirino::mmt::ApplicationTable> baseline;
  std::unique_ptr<KirinoMMTApplicationChangeView[]> changes;
  std::unique_ptr<std::shared_ptr<const kirino::mmt::ApplicationTable>[]> tables;
  std::shared_ptr<const kirino::mmt::ApplicationDirectories> baseline_directories;
  std::shared_ptr<const kirino::mmt::ApplicationLayout> baseline_layout;
  std::unique_ptr<std::shared_ptr<const kirino::mmt::ApplicationDirectories>[]> directories;
  std::unique_ptr<std::shared_ptr<const kirino::mmt::ApplicationLayout>[]> layouts;
  std::unique_ptr<std::shared_ptr<const kirino::mmt::ApplicationNotification>[]> notifications;
};

struct KirinoMMTApplicationResource {
  std::atomic<size_t> references{1};
  kirino::storage::RetainedLease lease;
  KirinoMMTApplicationResourceView view{};
  std::string content_type;
  std::vector<uint8_t> body;
};

struct KirinoMMTApplicationData final : kirino::mmt::ApplicationSink {
  std::atomic<size_t> references{1};
  explicit KirinoMMTApplicationData(KirinoMMTApplicationLimits);
  ~KirinoMMTApplicationData() override;

  KirinoStatus attach(const kirino::analysis::MMTState *, KirinoObservationID, KirinoServiceID);
  void detach() noexcept;
  void begin_epoch(KirinoObservationID) noexcept;
  void invalidate(KirinoStatus) noexcept;
  KirinoStatus read(const KirinoMMTApplicationCursor *, KirinoMMTApplicationPage **) const;
  bool is_current(const KirinoMMTApplicationReceipt &) const noexcept;
  KirinoStatus read_resource(const KirinoMMTApplicationResourceScope &, std::string_view,
                             KirinoMMTApplicationResourceResult &) const;
  bool is_current(const KirinoMMTApplicationResourceReceipt &) const noexcept;
  KirinoStatus directory(const KirinoMMTApplicationResourceScope &, std::string_view,
                         KirinoMMTApplicationDirectoryResult &) const;
  KirinoStatus cache_directory(const KirinoMMTApplicationResourceScope &, std::string_view,
                               KirinoMMTApplicationDirectoryCacheResult &) const;
  bool is_current(const KirinoMMTApplicationDirectorySnapshot &) const noexcept;
  KirinoStatus snapshot(KirinoMMTApplicationSnapshot **);
  void set_wake(KirinoMMTApplicationWake, void *) noexcept;

  void on_application_route(const std::optional<kirino::mmt::ApplicationRoute> &) noexcept override;
  void on_application_route_repeat(const kirino::mmt::ApplicationRoute &,
                                   uint64_t) noexcept override;
  bool on_mh_ait(const kirino::mmt::MhAit &, std::span<const uint8_t>) noexcept override;
  void on_mh_ait_repeat(const kirino::mmt::MhAit &, std::span<const uint8_t>) noexcept override;
  void on_application_ntp(const kirino::mmt::NtpObservation *) noexcept override;

  void on_application_input_end(uint64_t end) noexcept override {
    std::lock_guard lock(mutex_);
    input_end_ = end;
  }

  void on_application_input_consumed(uint64_t end) noexcept override {
    std::lock_guard lock(mutex_);
    processed_end_ = end;
  }

  void on_layout(const aribtlv::LayoutConfiguration &) noexcept override;
  bool on_stream_event(const aribtlv::StreamEvent &, uint8_t) noexcept override;
  bool on_viewer(const aribtlv::ViewerParticipationNotification &, uint8_t) noexcept override;
  aribtlv::storage::Resource application_data_storage() const noexcept override;
  void on_data_directory(const aribtlv::DataDirectoryTable &, size_t) noexcept override;
  void on_data_management(const aribtlv::DataAssetManagementTable &, size_t) noexcept override;
  void on_data_unit(aribtlv::DataUnit &&) noexcept override;
  void on_application_data_loss(KirinoStatus) noexcept override;

private:
  friend class kirino::mmt::ApplicationResources;
  friend struct KirinoMMTApplicationSnapshot;

  struct Change {
    KirinoMMTApplicationChangeView view{};
    std::shared_ptr<const kirino::mmt::ApplicationTable> table;
    std::shared_ptr<const kirino::mmt::ApplicationDirectories> directories;
    std::shared_ptr<const kirino::mmt::ApplicationLayout> layout;
    std::shared_ptr<const kirino::mmt::ApplicationNotification> notification;
    std::shared_ptr<const kirino::mmt::ApplicationResourceVersion> resources;
    std::shared_ptr<const kirino::mmt::ApplicationReferenceSet> references;
    kirino::mmt::ApplicationActivation activation;
    kirino::mmt::ApplicationStateTiming timing;
    std::array<kirino::mmt::ApplicationActivation, 10> reference_timing;
  };

  const uint64_t id_;
  const size_t history_limit_;
  const std::shared_ptr<kirino::storage::RetainedBudget> budget_;
  kirino::storage::RetainedLease lease_;
  std::unique_ptr<Change[]> history_;
  mutable std::mutex mutex_;
  const kirino::analysis::MMTState *owner_ = nullptr;
  KirinoObservationID observation_{};
  KirinoServiceID service_{};
  uint64_t request_ = 0, sequence_ = 0;
  std::optional<kirino::mmt::ApplicationRoute> route_;
  uint64_t dt_incarnation_ = 0;
  std::shared_ptr<const kirino::mmt::ApplicationWire> accepted_wire_;
  std::shared_ptr<const kirino::mmt::ApplicationTable> table_;
  std::shared_ptr<const kirino::mmt::ApplicationLayout> layout_;
  bool presentation_history_ = false;
  std::shared_ptr<const kirino::mmt::ApplicationReferenceSet> references_;
  kirino::mmt::ApplicationClock latest_clock_;
  kirino::mmt::ApplicationStateTiming timing_;
  kirino::mmt::ApplicationActivation baseline_activation_;
  std::array<kirino::mmt::ApplicationActivation, 10> reference_timing_;
  bool timing_limited_ = false;
  uint64_t input_end_ = 0;
  uint64_t state_completion_ = 0;
  uint64_t processed_end_ = 0;
  KirinoStatus status_ = KIRINO_CANCELLED;
  size_t first_ = 0, count_ = 0;
  uint64_t evicted_through_ = 0, lost_at_ = 0;
  KirinoStatus loss_status_ = KIRINO_OK;
  mutable std::mutex wake_mutex_;
  KirinoMMTApplicationWake wake_ = nullptr;
  void *wake_context_ = nullptr;
  std::unique_ptr<kirino::mmt::ApplicationResources> resources_;

  void signal_update() const noexcept;
  bool accepts_resource_input() const noexcept;
  template <class T, class... Args> void enqueue_resource(T &&, Args...) noexcept;
  KirinoMMTApplicationStateView state() const noexcept;
  void publish(KirinoMMTApplicationChangeKind,
               std::shared_ptr<const kirino::mmt::ApplicationNotification> = {}) noexcept;
  template <class T> bool receive_notification(const T &, uint8_t, uint8_t) noexcept;
  void evict() noexcept;
  void reset(KirinoStatus) noexcept;
  void lose_publication(KirinoStatus) noexcept;
};
