/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/analysis_runner.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  unsigned refs;
  size_t cursor;
  uint8_t bytes[188 * 8];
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

static int run_case(size_t target, size_t max_bytes, KirinoAnalysisRunEnd expected_end,
                    size_t expected_count) {
  Source s = {0};
  memset(s.bytes, 0xff, sizeof(s.bytes));
  const uint8_t tdt[8] = {0x70, 0x70, 5, 0x9e, 0x8b, 9, 0, 0};
  for (unsigned n = 0; n < 8; ++n) {
    uint8_t *packet = s.bytes + n * 188;
    packet[0] = 0x47;
    packet[1] = 0x40;
    packet[2] = 0x14;
    packet[3] = 0x10 | n;
    packet[4] = 0;
    memcpy(packet + 5, tdt, sizeof(tdt));
  }
  KirinoSource source = {&s, info, read_source, 0, cancel_source, retain, release};
  uint16_t pid = 0x14;
  KirinoAnalysisRequest request = {0};
  request.information = KIRINO_INFO_RAW_SI;
  request.broadcast.mask = KIRINO_BROADCAST_RAW;
  request.broadcast.raw_pids = &pid;
  request.broadcast.raw_pid_count = 1;
  request.raw_request.max_sections = target;
  request.raw_request.max_bytes = max_bytes;
  KirinoAnalysisRun *run = 0;
  KirinoAnalysisResult *result = 0;
  KirinoStatus status = kirino_analysis_run_create(&source, &request, &run);
  if (status != KIRINO_OK) {
    fprintf(stderr, "raw runner create: %d\n", status);
    return 1;
  }
  KirinoAnalysisRunState state = {0};
  for (unsigned i = 0; i < 1000 && state.end == KIRINO_RUN_ACTIVE; ++i) {
    if (kirino_analysis_run_step(run) != KIRINO_OK ||
        kirino_analysis_run_query(run, &state) != KIRINO_OK)
      return 2;
  }
  if (state.end != expected_end || state.media_backend_started) {
    fprintf(stderr, "raw runner end: %d expected %d\n", state.end, expected_end);
    return 3;
  }
  if (kirino_analysis_run_result(run, &result) != KIRINO_OK)
    return 4;
  kirino_analysis_run_destroy(run);
  const KirinoAnalysisResultView *view = kirino_analysis_result_view(result);
  if (s.refs || !view || !view->raw || view->media || view->si)
    return 5;
  const KirinoRawPageView *raw = kirino_raw_page_view(view->raw);
  if (!raw || raw->section_count != expected_count || !raw->sections[0].complete ||
      raw->sections[0].integrity != KIRINO_RAW_INTEGRITY_NOT_PRESENT ||
      raw->sections[0].bytes[0] != 0x70) {
    fprintf(stderr, "raw count=%zu expected=%zu end=%d complete=%d integrity=%d size=%zu\n",
            raw ? raw->section_count : 0, expected_count, raw ? raw->end : -1,
            raw && raw->section_count ? raw->sections[0].complete : 0,
            raw && raw->section_count ? (int)raw->sections[0].integrity : -1,
            raw && raw->section_count ? raw->sections[0].size : 0);
    return 6;
  }
  kirino_analysis_result_release(result);
  return 0;
}

int main(void) {
  int status = run_case(4, 4096, KIRINO_RUN_SATISFIED, 4);
  if (!status)
    status = run_case(32, 16384, KIRINO_RUN_EOF, 8);
  if (!status)
    status = run_case(4, 300, KIRINO_RUN_RETAIN_LIMIT, 1);
  if (!status)
    puts("broadcast_c_consumer: 3/3 passed");
  return status;
}
