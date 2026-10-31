// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/sample.hpp"
#include <array>
#include <atomic>
#include <chrono>

namespace kirino::mmt {
enum class AccessUnitExtent { incomplete, complete };
enum class HEVCHeaderVerificationReason {
  acquired,
  incomplete_access_unit,
  invalid_syntax,
  unsupported_profile,
  limit,
  cancelled,
  deadline,
  no_memory,
  dependency_unavailable
};

struct InitializationWork {
  const std::atomic<bool> *cancelled = nullptr;
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  size_t max_scan_bytes = 96 * 1024 * 1024;
  size_t *consumed_scan_bytes = nullptr;
  size_t max_metadata_bytes = 2 * 1024 * 1024;
  bool (*is_cancelled)(const void *) = nullptr;
  const void *cancel_context = nullptr;
};

struct HEVCHeaderFact {
  size_t au_offset = 0, size = 0;
  uint8_t nal_type = 0, id = 0, reference_id = 0, profile_idc = 0, temporal_id_plus1 = 0;
  std::array<uint8_t, 32> sha256{};
  bool first_slice = false;
  bool operator==(const HEVCHeaderFact &) const = default;
};

class HEVCHeaderReferences {
  friend struct HEVCHeaderReferencesVerifier;
  std::shared_ptr<const Reservation> reservation_;

  HEVCHeaderReferences(std::vector<HEVCHeaderFact> facts, std::shared_ptr<const Reservation> owner)
      : reservation_(std::move(owner)), headers(std::move(facts)) {}

public:
  HEVCHeaderReferences(const HEVCHeaderReferences &) = delete;
  HEVCHeaderReferences(HEVCHeaderReferences &&) = delete;
  HEVCHeaderReferences &operator=(const HEVCHeaderReferences &) = delete;
  HEVCHeaderReferences &operator=(HEVCHeaderReferences &&) = delete;
  const std::vector<HEVCHeaderFact> headers;
};

struct HEVCHeaderVerificationResult {
  HEVCHeaderVerificationReason reason = HEVCHeaderVerificationReason::invalid_syntax;
  std::shared_ptr<const HEVCHeaderReferences> references;
};

HEVCHeaderVerificationResult
verify_hevc_header_references(Budget &, std::span<const uint8_t>, AccessUnitExtent,
                              const InitializationWork & = {}) noexcept;
} // namespace kirino::mmt
