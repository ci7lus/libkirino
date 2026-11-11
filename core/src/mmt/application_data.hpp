// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_data.h"
#include "mmt/application_signalling.hpp"
#include "storage/retained_budget.hpp"
#include <atomic>

namespace kirino::analysis {
struct MMTState;
}

namespace kirino::mmt {
struct ApplicationTable;
}

struct KirinoMMTApplicationPage {
  kirino::storage::RetainedLease lease;
  std::atomic<size_t> references{1};
  KirinoMMTApplicationPageView view{};
  std::shared_ptr<const kirino::mmt::ApplicationTable> baseline;
  std::unique_ptr<KirinoMMTApplicationChangeView[]> changes;
  std::unique_ptr<std::shared_ptr<const kirino::mmt::ApplicationTable>[]> tables;
};

struct KirinoMMTApplicationData final : kirino::mmt::ApplicationSink {
  std::atomic<size_t> references{1};
  explicit KirinoMMTApplicationData(KirinoMMTApplicationLimits);

  KirinoStatus attach(const kirino::analysis::MMTState *, KirinoObservationID, KirinoServiceID);
  void detach() noexcept;
  void begin_epoch(KirinoObservationID) noexcept;
  void invalidate(KirinoStatus) noexcept;
  KirinoStatus read(const KirinoMMTApplicationCursor *, KirinoMMTApplicationPage **) const;
  bool is_current(const KirinoMMTApplicationReceipt &) const noexcept;

  void on_application_route(const std::optional<kirino::mmt::ApplicationRoute> &) noexcept override;
  bool on_mh_ait(const kirino::mmt::MhAit &) noexcept override;

private:
  struct Change {
    KirinoMMTApplicationChangeView view{};
    std::shared_ptr<const kirino::mmt::ApplicationTable> table;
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
  std::shared_ptr<const kirino::mmt::ApplicationTable> table_;
  KirinoStatus status_ = KIRINO_CANCELLED;
  size_t first_ = 0, count_ = 0;
  uint64_t evicted_through_ = 0, lost_at_ = 0;
  KirinoStatus loss_status_ = KIRINO_OK;

  KirinoMMTApplicationStateView state() const noexcept;
  void publish(KirinoMMTApplicationChangeKind) noexcept;
  void evict() noexcept;
  void reset(KirinoStatus) noexcept;
  void lose_publication(KirinoStatus) noexcept;
};
