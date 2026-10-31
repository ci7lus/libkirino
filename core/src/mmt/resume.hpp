// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/resume.h"
#include "mmt/initialization.hpp"
#include "mmt/parser.hpp"
#include <atomic>

namespace kirino::mmt {
bool matches_presentation_binding(const Sample::Header &original_origin,
                                  const Sample::Header &replay_origin,
                                  const Sample::Header &original,
                                  const Sample::Header &replay) noexcept;

struct Witness {
  Sample::Header header{};
  std::shared_ptr<const TrackConfiguration> configuration;
  std::array<uint8_t, 32> digest{};
  Range mpt_range{};
  uint64_t route_generation = 0;
  UdpFlow flow{};
  bool has_flow = false;
  size_t payload_bytes = 0, resource_bytes = 0, resource_count = 0;
  uint64_t raw_begin = 0, raw_end = 0;
  std::optional<uint64_t> bootstrap_begin;
  std::array<uint8_t, 32> raw_digest{};
};

class ResumeProof final {
  friend class Index;
  std::shared_ptr<const Reservation> metadata_owner_, raw_owner_;

  ResumeProof(KirinoResumeProofView view, std::vector<uint8_t> raw, std::vector<Witness> witnesses,
              std::shared_ptr<const Reservation> metadata,
              std::shared_ptr<const Reservation> raw_owner,
              std::vector<std::shared_ptr<const HEVCHeaderReferences>> headers)
      : metadata_owner_(std::move(metadata)), raw_owner_(std::move(raw_owner)), view(view),
        raw(std::move(raw)), witnesses(std::move(witnesses)), headers(std::move(headers)) {}

public:
  ResumeProof(const ResumeProof &) = delete;
  ResumeProof &operator=(const ResumeProof &) = delete;
  const KirinoResumeProofView view;
  const std::vector<uint8_t> raw;
  const std::vector<Witness> witnesses;
  const std::vector<std::shared_ptr<const HEVCHeaderReferences>> headers;
};
} // namespace kirino::mmt

struct KirinoResumeProof {
  std::atomic<size_t> references{1};
  std::shared_ptr<const kirino::mmt::ResumeProof> value;
  std::shared_ptr<const kirino::mmt::Reservation> reservation;
};
