// SPDX-License-Identifier: MPL-2.0
#include "recording_origin.hpp"
#include "si/si_internal.hpp"
using namespace kirino::timing;
KirinoRecordingOrigin::~KirinoRecordingOrigin() = default;

RecordingOriginState::~RecordingOriginState() { kirino_recording_origin_release(publication_); }

void RecordingOriginState::initialize(KirinoObservationID id, uint16_t service,
                                      std::shared_ptr<analysis::Budget> budget) {
  view_.source = id.source;
  view_.ts_service_id = service;
  view_.origin_identity = id.acquisition_epoch;
  view_.continuity_identity = id.acquisition_epoch;
  budget_ = std::move(budget);
  try {
    reservation_ = std::make_unique<analysis::Reservation>(
        budget_, analysis::Usage{0, sizeof(*this), sizeof(*this), 0});
  } catch (const analysis::Limit &) {
    view_.state = KIRINO_RECORDING_ORIGIN_UNAVAILABLE;
    view_.reason = KIRINO_RECORDING_REASON_LIMIT;
  }
}

void RecordingOriginState::seed(const KirinoRecordingOriginView &view) {
  kirino_recording_origin_release(publication_);
  publication_ = nullptr;
  view_ = view;
}

KirinoRecordingOrigin *RecordingOriginState::publication() {
  if (publication_ && publication_->view.revision == view_.revision) {
    kirino_recording_origin_retain(publication_);
    return publication_;
  }
  kirino_recording_origin_release(publication_);
  publication_ = nullptr;
  auto p = std::make_unique<KirinoRecordingOrigin>();
  p->reservation = std::make_unique<analysis::Reservation>(
      budget_,
      analysis::Usage{0, 0, sizeof(KirinoRecordingOrigin) + sizeof(analysis::Reservation), 1});
  p->view = view_;
  publication_ = p.release();
  kirino_recording_origin_retain(publication_);
  return publication_;
}
