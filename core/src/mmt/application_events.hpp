// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_data.h"
#include "storage/retained_budget.hpp"
#include <aribtlv/types.hpp>
#include <memory>

namespace kirino::mmt {
struct ApplicationLayout {
  storage::RetainedLease lease;
  KirinoMMTApplicationLayoutView view{};
  std::unique_ptr<KirinoMMTApplicationLayoutDeviceView[]> devices;
  std::unique_ptr<KirinoMMTApplicationLayoutRegionView[]> regions;
  static size_t retained_bytes(const aribtlv::LayoutConfiguration &);
  ApplicationLayout(std::shared_ptr<storage::RetainedBudget>, const aribtlv::LayoutConfiguration &,
                    KirinoObservationID, KirinoServiceID, uint64_t route_generation,
                    uint64_t incarnation);
};

struct ApplicationNotification {
  storage::RetainedLease lease;
  KirinoMMTApplicationChangeKind kind;
  KirinoMMTApplicationEventView event{};
  KirinoMMTApplicationNPTReferenceView reference{};
  KirinoMMTViewerParticipationView viewer{};
  std::unique_ptr<uint8_t[]> bytes;

  static size_t retained_bytes(size_t payload = 0) {
    return sizeof(ApplicationNotification) + 2 * sizeof(void *) + payload;
  }

  ApplicationNotification(std::shared_ptr<storage::RetainedBudget>, const aribtlv::StreamEvent &,
                          KirinoMMTApplicationSignalReceipt);
  ApplicationNotification(std::shared_ptr<storage::RetainedBudget>,
                          const aribtlv::ViewerParticipationNotification &,
                          KirinoMMTApplicationSignalReceipt);
};
} // namespace kirino::mmt
