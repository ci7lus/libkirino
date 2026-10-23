// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <kirino/recording.h>
#include <memory>

namespace kirino::analysis {
struct Budget;
struct Reservation;
} // namespace kirino::analysis

struct KirinoRecordingOrigin {
  std::atomic<size_t> references{1};
  KirinoRecordingOriginView view{};
  std::unique_ptr<kirino::analysis::Reservation> reservation;
  ~KirinoRecordingOrigin();
};

namespace kirino::timing {
class RecordingOriginState {
  KirinoRecordingOriginView view_{};
  std::shared_ptr<analysis::Budget> budget_;
  std::unique_ptr<analysis::Reservation> reservation_;
  KirinoRecordingOrigin *publication_ = nullptr;

public:
  RecordingOriginState() = default;
  ~RecordingOriginState();
  void initialize(KirinoObservationID, uint16_t, std::shared_ptr<analysis::Budget>);

  const KirinoRecordingOriginView &view() const noexcept { return view_; }

  void seed(const KirinoRecordingOriginView &);
  KirinoRecordingOrigin *publication();
};
} // namespace kirino::timing
