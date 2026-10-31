// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "input/input_internal.hpp"
#include "mmt/resume.hpp"

namespace kirino::mmt {
struct RawWitnessHash {
  std::array<uint8_t, 32> chain{};
  std::array<uint8_t, 1024> block{};
  size_t pending = 0;
  uint64_t end = 0;
  void update(std::span<const uint8_t>);
  std::array<uint8_t, 32> value() const;
};

class Index final {
  Budget budget_;
  std::shared_ptr<const Reservation> entries_owner_;
  std::vector<Witness> entries_;
  std::shared_ptr<const ResumeProof> current_;
  uint64_t bucket_ = 1, observed_ = 0;
  bool complete_ = true, busy_ = false, source_head_ = false;
  RawWitnessHash raw_;
  RawWitnessHash restart_raw_;
  uint64_t restart_begin_ = 0;
  bool restart_hash_valid_ = false;
  RawWitnessHash previous_restart_raw_;
  uint64_t previous_restart_begin_ = 0;
  bool previous_restart_valid_ = false;
  void thin();

public:
  explicit Index(Budget budget) : budget_(std::move(budget)) {}

  Index(const Index &) = delete;
  Index &operator=(const Index &) = delete;

  void source_head(bool value) noexcept { source_head_ = value; }

  void observe_raw(std::span<const uint8_t>, uint64_t, const Parser &) noexcept;
  void observe(const Sample &, const Parser &) noexcept;
  bool current(const Parser &) const noexcept;
  KirinoStatus resolve(const KirinoResumeRequest &, KirinoInput &independent,
                       KirinoSourceIdentity &, const Parser &, std::shared_ptr<const ResumeProof> &,
                       KirinoResumeReport &) noexcept;

  size_t size() const noexcept { return entries_.size(); }

  uint64_t bucket() const noexcept { return bucket_; }

  bool complete() const noexcept { return complete_; }

  std::span<const Witness> entries() const noexcept { return entries_; }
};
} // namespace kirino::mmt
