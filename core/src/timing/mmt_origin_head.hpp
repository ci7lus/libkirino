// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "analysis/budget.hpp"
#include "mmt/context.hpp"
#include <memory>
#include <vector>

namespace kirino::timing {
struct MMTOriginHeadCertificate {
  std::unique_ptr<analysis::Reservation> reservation;
  KirinoObservationID observation{};
  // The raw parser confirmed this first TLV boundary; discarded prefix is outside the proof.
  uint64_t origin_identity = 0, continuity_identity = 0, coverage_begin = 0, coverage_end = 0,
           source_revision = 0;
  int64_t timeline_origin_us = 0;
  mmt::ContextKey context;
  mmt::UdpFlow flow;
  std::vector<uint8_t> package;
  bool native_head = true;
};
} // namespace kirino::timing
