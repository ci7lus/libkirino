// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "kirino/dvr.h"

namespace kirino::dvr {
struct ResourceError : api::Error {
  KirinoDVRResourceFailure resource;

  ResourceError(KirinoDVRResourceKind kind, KirinoDVRResourceUnit unit, uint64_t requested,
                uint64_t used, uint64_t limit)
      : api::Error{KIRINO_LIMIT}, resource{kind, unit, requested, used, limit} {}
};

inline KirinoStatus resource_limit(KirinoDVRFailureDetail *detail, KirinoDVRResourceKind kind,
                                   KirinoDVRResourceUnit unit, uint64_t requested, uint64_t used,
                                   uint64_t limit) {
  if (detail) {
    detail->native_status = KIRINO_LIMIT;
    detail->has_resource = true;
    detail->resource = {kind, unit, requested, used, limit};
  }
  return KIRINO_LIMIT;
}

template <class F, class Cleanup>
KirinoStatus boundary(F &&run, Cleanup &&cleanup, KirinoDVRFailureDetail *detail) noexcept {
  auto status = api::boundary(
      [&] {
        try {
          return run();
        } catch (const ResourceError &error) {
          if (detail) {
            detail->has_resource = true;
            detail->resource = error.resource;
          }
          throw;
        }
      },
      static_cast<Cleanup &&>(cleanup));
  if (detail && status != KIRINO_OK && status != KIRINO_AGAIN && status != KIRINO_END)
    detail->native_status = status;
  return status;
}

template <class F> KirinoStatus boundary(F &&run, KirinoDVRFailureDetail *detail) noexcept {
  return boundary(static_cast<F &&>(run), [](KirinoStatus) noexcept {}, detail);
}

template <class F>
KirinoStatus call(KirinoDVRFailureDetail *detail, KirinoDVRFailureStage stage, F &&run) noexcept {
  if (detail) {
    *detail = {};
    detail->stage = stage;
  }
  auto status = boundary(static_cast<F &&>(run), detail);
  if (detail && status != KIRINO_OK && detail->native_status == KIRINO_OK)
    detail->native_status = status;
  return status;
}

inline KirinoDVRFailureDetail failure(KirinoDVRFailureStage stage, const api::Error &error) {
  KirinoDVRFailureDetail detail{};
  detail.stage = stage;
  detail.native_status = error.status;
  return detail;
}

inline KirinoDVRFailureDetail failure(KirinoDVRFailureStage stage, const ResourceError &error) {
  auto detail = failure(stage, static_cast<const api::Error &>(error));
  detail.has_resource = true;
  detail.resource = error.resource;
  return detail;
}
} // namespace kirino::dvr
