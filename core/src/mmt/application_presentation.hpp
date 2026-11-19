// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/mmt_application_presentation.h"
#include "mmt/application_data.hpp"

struct KirinoMMTApplicationSnapshot {
  kirino::storage::RetainedLease lease;
  std::atomic<size_t> references{1};
  KirinoMMTApplicationCursor cursor{};
  uint64_t evicted_through = 0;
  KirinoStatus status = KIRINO_OK;
  KirinoMMTApplicationData::Change baseline;
  std::vector<KirinoMMTApplicationData::Change> history;
  KirinoStatus resource(const KirinoMMTApplicationResourceScope &, std::string_view,
                        KirinoMMTApplicationResourceResult &) const;
};
