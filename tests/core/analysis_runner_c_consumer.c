/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/analysis_runner.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  unsigned refs;
  size_t cursor;
  unsigned char bytes[188 * 8];
} Source;

static KirinoSourceInfo info(void *p) {
  (void)p;
  return (KirinoSourceInfo){true, false, true, 188 * 8};
}

static KirinoReadResult read_source(void *p, uint8_t *out, size_t cap) {
  Source *s = p;
  size_t n = sizeof(s->bytes) - s->cursor;
  if (n > cap)
    n = cap;
  if (!n)
    return (KirinoReadResult){KIRINO_END, 0, s->cursor};
  size_t pos = s->cursor;
  memcpy(out, s->bytes + pos, n);
  s->cursor += n;
  return (KirinoReadResult){KIRINO_OK, n, pos};
}

static void cancel_source(void *p) { (void)p; }

static void retain(void *p) { ++((Source *)p)->refs; }

static void release(void *p) { --((Source *)p)->refs; }

int main(void) {
  Source s = {0};
  memset(s.bytes, 0xff, sizeof(s.bytes));
  for (unsigned n = 0; n < 8; ++n) {
    s.bytes[n * 188] = 0x47;
    s.bytes[n * 188 + 1] = 0x1f;
    s.bytes[n * 188 + 2] = 0xff;
    s.bytes[n * 188 + 3] = 0x10 | n;
  }
  KirinoSource source = {&s, info, read_source, 0, cancel_source, retain, release};
  KirinoAnalysisRequest request = {0};
  request.information = KIRINO_INFO_INPUT;
  KirinoAnalysisRun *run = 0;
  KirinoAnalysisResult *result = 0;
  KirinoAnalysisRunState state = {0};
  if (kirino_analysis_run_create(&source, &request, &run) != KIRINO_OK ||
      kirino_analysis_run_step(run) != KIRINO_OK ||
      kirino_analysis_run_query(run, &state) != KIRINO_OK || state.end != KIRINO_RUN_SATISFIED ||
      kirino_analysis_run_result(run, &result) != KIRINO_OK)
    return 1;
  kirino_analysis_run_destroy(run);
  const KirinoAnalysisResultView *v = kirino_analysis_result_view(result);
  if (s.refs || !v || v->state.format.outer != KIRINO_OUTER_TS188 ||
      v->state.format.inner != KIRINO_INNER_TS)
    return 2;
  kirino_analysis_result_release(result);
  puts("analysis_runner_c_consumer: 1/1 passed");
  return 0;
}
