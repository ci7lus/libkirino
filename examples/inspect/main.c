/* SPDX-License-Identifier: MPL-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <kirino/analysis.h>
#include <kirino/caption.h>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static volatile sig_atomic_t interrupted;

static void cancel(int signo) { interrupted = signo; }

static const char *state(KirinoSIState s) {
  switch (s) {
  case KIRINO_SI_MISSING:
    return "missing";
  case KIRINO_SI_PARTIAL:
    return "partial";
  case KIRINO_SI_COMPLETE:
    return "complete";
  case KIRINO_SI_INVALID:
    return "invalid";
  }
  return "invalid";
}

static int ready(const KirinoAcquisitionSummary *v) {
  return v->pat.state == KIRINO_ACQUISITION_AVAILABLE &&
         v->pmt.state == KIRINO_ACQUISITION_AVAILABLE &&
         v->services.state == KIRINO_ACQUISITION_AVAILABLE &&
         (v->events.state == KIRINO_ACQUISITION_AVAILABLE ||
          v->events.state == KIRINO_ACQUISITION_ABSENT) &&
         v->clock.state == KIRINO_ACQUISITION_AVAILABLE;
}

static void summary(FILE *f, const char *reason, const KirinoSISnapshotView *v) {
  fprintf(f,
          "{\"reason\":\"%s\",\"pat\":\"%s\",\"pmt\":\"%s\",\"sdt\":\"%s\","
          "\"eit\":\"%s\",\"time\":\"%s\",\"services\":%zu,\"events\":%zu,"
          "\"input_bytes\":%" PRIu64 "}\n",
          reason, state(v->pat_state), state(v->pmt_state), state(v->sdt_state),
          state(v->eit_state), state(v->time_state), v->service_count, v->event_count,
          v->input_bytes);
}

static void string(FILE *f, const char *p, size_t n) {
  fputc('"', f);
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = (unsigned char)p[i];
    if (c == '"' || c == '\\') {
      fputc('\\', f);
      fputc(c, f);
    } else if (c < 32)
      fprintf(f, "\\u%04x", c);
    else
      fputc(c, f);
  }
  fputc('"', f);
}

static void text(FILE *f, KirinoSITextView t) {
  fputs("\"name\":", f);
  string(f, t.utf8, t.utf8_size);
  fprintf(f, ",\"text_complete\":%s,\"raw_hex\":\"", t.complete ? "true" : "false");
  for (size_t i = 0; i < t.raw_size; ++i)
    fprintf(f, "%02x", t.raw[i]);
  fputc('"', f);
}

static void details(FILE *f, const char *reason, const KirinoSISnapshotView *v) {
  fprintf(f, "{\"reason\":\"%s\",\"services\":[", reason);
  for (size_t i = 0; i < v->service_count; ++i) {
    if (i)
      fputc(',', f);
    fprintf(f, "{\"service_id\":%u,", v->services[i].service_id);
    text(f, v->services[i].name);
    fputc('}', f);
  }
  fputs("],\"events\":[", f);
  for (size_t i = 0; i < v->event_count; ++i) {
    const KirinoSIEventView *e = &v->events[i];
    if (i)
      fputc(',', f);
    fprintf(f, "{\"service_id\":%u,\"event_id\":%u,\"following\":%s,", e->service_id, e->event_id,
            e->following ? "true" : "false");
    text(f, e->short_event_count ? e->short_events[0].name : (KirinoSITextView){0});
    fputs(",\"start_unix\":", f);
    if (e->start_time.valid)
      fprintf(f, "%" PRId64, e->start_time.value);
    else
      fputs("null", f);
    fputc('}', f);
  }
  fputs("]}\n", f);
}

int main(int argc, char **argv) {
  const char *input = NULL, *output = NULL, *max = NULL;
  for (int i = 1; i < argc; ++i) {
    const char **slot = NULL;
    if (!strcmp(argv[i], "--input"))
      slot = &input;
    else if (!strcmp(argv[i], "--output"))
      slot = &output;
    else if (!strcmp(argv[i], "--max-bytes"))
      slot = &max;
    if (!slot || *slot || i + 1 == argc) {
      fputs("invalid arguments\n", stderr);
      return 2;
    }
    *slot = argv[++i];
  }
  if (!input || !max || !*max || strspn(max, "0123456789") != strlen(max)) {
    fputs("invalid arguments\n", stderr);
    return 2;
  }
  errno = 0;
  char *end = NULL;
  uint64_t cap = strtoull(max, &end, 10);
  if (errno || *end || !cap) {
    fputs("invalid byte limit\n", stderr);
    return 2;
  }
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = cancel;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) {
    fputs("signal setup failed\n", stderr);
    return 2;
  }
  KirinoAnalysisConfig config = {0};
  config.max_input_bytes = cap;
  KirinoAnalysis *analysis = NULL;
  KirinoSISnapshot *snapshot = NULL;
  if (kirino_analysis_create(&config, &analysis) != KIRINO_OK) {
    fputs("analysis creation failed\n", stderr);
    return 2;
  }
  FILE *file = fopen(input, "rb");
  if (!file) {
    kirino_analysis_destroy(analysis);
    fputs("input open failed\n", stderr);
    return 2;
  }
  uint64_t total = 0;
  const char *reason = "eof";
  int result = 0;
  for (;;) {
    if (interrupted) {
      reason = "cancelled";
      result = 128 + interrupted;
      break;
    }
    if (total == cap) {
      reason = "limit";
      result = 3;
      break;
    }
    unsigned char buffer[188];
    size_t want = cap - total < sizeof(buffer) ? (size_t)(cap - total) : sizeof(buffer);
    errno = 0;
    size_t count = fread(buffer, 1, want, file);
    if (count) {
      KirinoStatus status = kirino_analysis_feed(analysis, buffer, count, total);
      total += count;
      if (status != KIRINO_OK) {
        reason = status == KIRINO_LIMIT ? "limit" : "error";
        result = status == KIRINO_LIMIT ? 3 : 2;
        break;
      }
      KirinoAcquisitionSummary acquisition;
      if (kirino_analysis_query(analysis, &acquisition) != KIRINO_OK) {
        reason = "error";
        result = 2;
        break;
      }
      if (ready(&acquisition)) {
        reason = "ready";
        break;
      }
    }
    if (interrupted) {
      reason = "cancelled";
      result = 128 + interrupted;
      break;
    }
    if (count < want) {
      if (ferror(file)) {
        reason = "error";
        result = 2;
      }
      break;
    }
  }
  fclose(file);
  kirino_analysis_finish(analysis);
  kirino_si_snapshot_release(snapshot);
  snapshot = NULL;
  KirinoStatus status = kirino_analysis_snapshot(analysis, 0, &snapshot);
  kirino_analysis_destroy(analysis);
  if (status != KIRINO_OK) {
    fputs("snapshot failed\n", stderr);
    return 2;
  }
  const KirinoSISnapshotView *view = kirino_si_snapshot_view(snapshot);
  if (output) {
    FILE *out = fopen(output, "wx");
    if (!out) {
      fputs("output creation failed\n", stderr);
      result = 2;
      reason = "error";
    } else {
      details(out, reason, view);
      int failed = ferror(out);
      if (fclose(out))
        failed = 1;
      if (failed) {
        fputs("output write failed\n", stderr);
        result = 2;
        reason = "error";
      }
    }
  }
  summary(stdout, reason, view);
  if (ferror(stdout))
    result = 2;
  kirino_si_snapshot_release(snapshot);
  return result;
}
