/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <kirino/timing.h>

static uint64_t interval(const KirinoClockIntervalView *v) {
  switch (v->kind) {
  case KIRINO_TRANSPORT_TS:
    return v->value.ts.first_pcr_offset + v->value.ts.last_pcr_offset + v->value.ts.pcr_pid;
  case KIRINO_TRANSPORT_MMT:
    return v->value.mmt.begin.ntp32_32 + v->value.mmt.end.timescale +
           v->value.mmt.service.value.mmt.package_id.size;
  default:
    return 0;
  }
}

static uint64_t anchor(const KirinoClockAnchorView *v) {
  switch (v->kind) {
  case KIRINO_TRANSPORT_TS:
    return v->value.ts.table_id + v->value.ts.before_pcr_offset;
  case KIRINO_TRANSPORT_MMT:
    return v->value.mmt.ntp_observed_offset + v->value.mmt.has_era;
  default:
    return 0;
  }
}

static uint64_t point(const KirinoClockPointView *v) {
  switch (v->kind) {
  case KIRINO_TRANSPORT_TS:
    return v->value.ts.raw_pts;
  case KIRINO_TRANSPORT_MMT:
    return v->value.mmt.pts.ntp32_32 + v->value.mmt.access_unit_index;
  default:
    return 0;
  }
}

int main(void) {
  KirinoClockIntervalView i = {0};
  KirinoClockAnchorView a = {0};
  KirinoClockPointView p = {0};
  i.kind = a.kind = p.kind = KIRINO_TRANSPORT_TS;
  i.value.ts.pcr_pid = 256;
  a.value.ts.table_id = 0x73;
  p.value.ts.raw_pts = 90000;
  assert(interval(&i) == 256 && anchor(&a) == 0x73 && point(&p) == 90000);
  i = (KirinoClockIntervalView){0};
  a = (KirinoClockAnchorView){0};
  p = (KirinoClockPointView){0};
  i.kind = a.kind = p.kind = KIRINO_TRANSPORT_MMT;
  i.value.mmt.end.timescale = 60000;
  a.value.mmt.ntp_observed_offset = 128;
  p.value.mmt.access_unit_index = 2;
  assert(interval(&i) == 60000 && anchor(&a) == 128 && point(&p) == 2);
  return 0;
}
