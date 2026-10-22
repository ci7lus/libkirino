// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "dvr/archive.hpp"
extern "C" {
KirinoStatus kirino_dvr_create(KirinoSourceIdentity *identity, const KirinoDVRLimits *limits,
                               KirinoDVR **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!limits)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = new KirinoDVR(identity, *limits);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_feed(KirinoDVR *d, const uint8_t *bytes, size_t size, uint64_t offset) {
  if (!d || (!bytes && size) || size > UINT64_MAX - offset)
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  if (d->finished)
    return d->reason == KIRINO_DVR_CANCELLED ? KIRINO_CANCELLED : KIRINO_END;
  if (!d->framer)
    return KIRINO_OK;
  return kirino::api::boundary([&] {
    d->framer->feed({bytes, size}, offset, false, *d);
    d->changed.notify_all();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_dvr_finish(KirinoDVR *d, KirinoDVRReason reason) {
  if (!d || (reason != KIRINO_DVR_INPUT_ENDED && reason != KIRINO_DVR_INPUT_FAILED &&
             reason != KIRINO_DVR_FUTURE_LIMIT))
    return KIRINO_INVALID_DATA;
  std::lock_guard lock(d->mutex);
  return kirino::api::boundary([&] {
    if (!d->finished) {
      if (d->framer)
        d->framer->feed({}, d->framer->next_offset(), true, *d);
      d->finished = true;
      d->reason = reason;
      d->changed.notify_all();
    }
    return KIRINO_OK;
  });
}

void kirino_dvr_cancel(KirinoDVR *d) {
  if (!d)
    return;
  std::lock_guard lock(d->mutex);
  if (!d->finished) {
    d->finished = true;
    d->reason = KIRINO_DVR_CANCELLED;
  }
  d->changed.notify_all();
}

void kirino_dvr_retain(KirinoDVR *d) {
  if (d)
    ++d->references;
}

void kirino_dvr_release(KirinoDVR *d) {
  if (d && --d->references == 0)
    delete d;
}

KirinoStatus kirino_dvr_reserve_bytes(KirinoDVR *d, size_t size, KirinoDVRBytes **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!d || size > SIZE_MAX - sizeof(KirinoDVRBytes))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto lease = d->budget->reserve(size + sizeof(KirinoDVRBytes));
    *out = new KirinoDVRBytes{1, std::move(lease)};
    return KIRINO_OK;
  });
}

void kirino_dvr_bytes_retain(KirinoDVRBytes *b) {
  if (b)
    ++b->references;
}

void kirino_dvr_bytes_release(KirinoDVRBytes *b) {
  if (b && --b->references == 0)
    delete b;
}
}
