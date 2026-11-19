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
