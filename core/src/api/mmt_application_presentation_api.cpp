// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "mmt/application_presentation.hpp"

extern "C" {
KirinoStatus kirino_mmt_application_data_snapshot(KirinoMMTApplicationData *data,
                                                  KirinoMMTApplicationSnapshot **out) {
  if (out)
    *out = nullptr;
  return kirino::api::boundary(
      [&] { return data && out ? data->snapshot(out) : KIRINO_INVALID_DATA; });
}

void kirino_mmt_application_snapshot_retain(KirinoMMTApplicationSnapshot *s) {
  if (s)
    ++s->references;
}

void kirino_mmt_application_snapshot_release(KirinoMMTApplicationSnapshot *s) {
  if (s && --s->references == 0)
    delete s;
}

KirinoStatus kirino_mmt_application_snapshot_resource(
    const KirinoMMTApplicationSnapshot *s, const KirinoMMTApplicationResourceScope *scope,
    const uint8_t *path, size_t size, KirinoMMTApplicationResourceResult *out) {
  if (out)
    *out = {};
  return kirino::api::boundary([&] {
    if (!s || !scope || !out || !path || !size)
      return KIRINO_INVALID_DATA;
    return s->resource(*scope, {reinterpret_cast<const char *>(path), size}, *out);
  });
}
}

extern "C" {
KirinoStatus kirino_mmt_application_project(const KirinoMMTApplicationSnapshot *snapshot,
                                            const KirinoClockPublication *clock,
                                            KirinoServiceID service, KirinoClockStamp stamp,
                                            KirinoMMTApplicationProjection **out) {
  if (out)
    *out = nullptr;
  return kirino::api::boundary([&] {
    if (!snapshot || !clock || !out || !service.source.value || !service.value)
      return KIRINO_INVALID_DATA;
    return kirino::mmt::project_application(snapshot, clock, service, stamp, out);
  });
}

const KirinoMMTApplicationProjectionView *
kirino_mmt_application_projection_view(const KirinoMMTApplicationProjection *p) {
  return p ? &p->view : nullptr;
}

void kirino_mmt_application_projection_retain(KirinoMMTApplicationProjection *p) {
  if (p)
    ++p->references;
}

void kirino_mmt_application_projection_release(KirinoMMTApplicationProjection *p) {
  if (p && --p->references == 0)
    delete p;
}

bool kirino_mmt_application_projection_is_resource_current(
    const KirinoMMTApplicationProjection *p, const KirinoMMTApplicationResourceReceipt *receipt) {
  return p && receipt && kirino::mmt::resource_version_current(p->resources, *receipt);
}

KirinoStatus kirino_mmt_application_projection_resource(
    const KirinoMMTApplicationProjection *p, const KirinoMMTApplicationResourceScope *scope,
    const uint8_t *path, size_t size, KirinoMMTApplicationResourceResult *out) {
  if (out)
    *out = {};
  return kirino::api::boundary([&] {
    if (!p || !scope || !path || !size || !out)
      return KIRINO_INVALID_DATA;
    return kirino::mmt::read_resource_version(p->resources, *scope,
                                              {reinterpret_cast<const char *>(path), size}, *out);
  });
}

KirinoStatus kirino_mmt_application_event_timing(const KirinoMMTApplicationProjection *p,
                                                 const KirinoMMTApplicationSignalReceipt *receipt,
                                                 bool has_reference, uint8_t reference_tag,
                                                 KirinoMMTApplicationEventTimingView *out) {
  if (out)
    *out = {};
  if (!p || !receipt || !out)
    return KIRINO_INVALID_DATA;
  p->timing(*receipt, has_reference, reference_tag, *out);
  return KIRINO_OK;
}

KirinoStatus kirino_mmt_application_npt_time(const KirinoMMTApplicationProjection *p, uint8_t tag,
                                             uint64_t npt,
                                             KirinoMMTApplicationEventTimingView *out) {
  if (out)
    *out = {};
  if (!p || !out)
    return KIRINO_INVALID_DATA;
  p->npt_time(tag, npt, *out);
  return KIRINO_OK;
}
}
