// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_presentation.h"
#include "mmt/application_data.hpp"

struct KirinoMMTApplicationSnapshot {
  kirino::storage::RetainedLease lease;
  std::shared_ptr<kirino::storage::RetainedBudget> budget;
  std::atomic<size_t> references{1};
  KirinoMMTApplicationCursor cursor{};
  uint64_t evicted_through = 0;
  uint64_t processed_end = 0;
  KirinoStatus status = KIRINO_OK;
  bool timing_limited = false;
  KirinoMMTApplicationData::Change baseline;
  std::vector<KirinoMMTApplicationData::Change> history;
  KirinoStatus resource(const KirinoMMTApplicationResourceScope &, std::string_view,
                        KirinoMMTApplicationResourceResult &) const;
};

namespace kirino::timing {
struct MMTClockHistory;
}

struct KirinoMMTApplicationProjection {
  kirino::storage::RetainedLease lease;
  std::atomic<size_t> references{1};
  KirinoMMTApplicationProjectionView view{};
  const KirinoMMTApplicationSnapshot *snapshot = nullptr;
  std::shared_ptr<const KirinoClockEvidence> evidence;
  std::shared_ptr<const kirino::timing::MMTClockHistory> clocks;
  std::shared_ptr<const kirino::mmt::ApplicationResourceVersion> resources;
  std::vector<KirinoMMTApplicationProjectedChangeView> changes;
  std::vector<KirinoMMTApplicationNPTReferenceView> npt_references;
  ~KirinoMMTApplicationProjection();
  void npt_time(uint8_t, uint64_t, KirinoMMTApplicationEventTimingView &) const;
  void timing(const KirinoMMTApplicationSignalReceipt &, bool, uint8_t,
              KirinoMMTApplicationEventTimingView &) const;
};

namespace kirino::mmt {
KirinoStatus project_application(const KirinoMMTApplicationSnapshot *,
                                 const KirinoClockPublication *, KirinoServiceID, KirinoClockStamp,
                                 KirinoMMTApplicationProjection **);
}
