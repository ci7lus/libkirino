// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "kirino/caption.h"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

struct CaptionBudgetObserver {
  KirinoCaptionBudgetObserver value;

  explicit CaptionBudgetObserver(KirinoCaptionBudgetObserver v) : value(v) {
    if (value.retain)
      value.retain(value.context);
  }

  ~CaptionBudgetObserver() {
    if (value.release)
      value.release(value.context);
  }
};

struct KirinoCaptionBudget {
  std::atomic<size_t> refs{1};
  mutable std::mutex mutex;
  KirinoCaptionBudgetConfig limits{};
  KirinoCaptionUsage usage{};
  std::shared_ptr<CaptionBudgetObserver> observer;
};

namespace kirino::caption {
using Budget = std::shared_ptr<KirinoCaptionBudget>;

inline Budget share_budget(KirinoCaptionBudget *b) {
  kirino_caption_budget_retain(b);
  return {b, kirino_caption_budget_release};
}

struct Charge {
  Budget budget;
  size_t documents = 0, snapshots = 0, images = 0, image_bytes = 0;

  Charge(Budget b, size_t docs, size_t snaps = 0, size_t bytes = 0, size_t imgs = 0)
      : budget(std::move(b)), documents(docs), snapshots(snaps), images(imgs), image_bytes(bytes) {
    std::lock_guard lock(budget->mutex);
    auto &u = budget->usage;
    const auto &l = budget->limits;
    if (docs > l.max_document_bytes - u.document_bytes || snaps > l.max_snapshots - u.snapshots ||
        bytes > l.max_image_bytes - u.image_bytes || imgs > l.max_images - u.images)
      throw kirino::api::Error{KIRINO_LIMIT};
    u.document_bytes += docs;
    u.snapshots += snaps;
    u.image_bytes += bytes;
    u.images += imgs;
    u.peak_document_bytes = std::max(u.peak_document_bytes, u.document_bytes);
    u.peak_snapshots = std::max(u.peak_snapshots, u.snapshots);
    u.peak_image_bytes = std::max(u.peak_image_bytes, u.image_bytes);
    u.peak_images = std::max(u.peak_images, u.images);
  }

  ~Charge() {
    std::shared_ptr<CaptionBudgetObserver> observer;
    {
      std::lock_guard lock(budget->mutex);
      auto &u = budget->usage;
      u.document_bytes -= documents;
      u.snapshots -= snapshots;
      u.image_bytes -= image_bytes;
      u.images -= images;
      if (documents || snapshots || image_bytes || images)
        observer = budget->observer;
    }
    if (observer)
      observer->value.capacity_changed(observer->value.context);
  }

  Charge(const Charge &) = delete;
  Charge &operator=(const Charge &) = delete;
};
} // namespace kirino::caption
