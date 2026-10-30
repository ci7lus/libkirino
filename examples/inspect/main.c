/* SPDX-License-Identifier: MPL-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <kirino/analysis_runner.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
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

static void summary(FILE *f, const char *reason, const KirinoSISnapshotView *v,
                    const KirinoInputInfo *format) {
  if (!v) {
    fprintf(
        f,
        "{\"reason\":\"%s\",\"si\":null,\"services\":null,\"events\":null,"
        "\"input_bytes\":null,\"outer\":%u,\"inner\":%u,\"format_state\":%u,\"inner_reason\":%u}\n",
        reason, (unsigned)format->outer, (unsigned)format->inner, (unsigned)format->state,
        format->inner_reason);
    return;
  }
  fprintf(f,
          "{\"reason\":\"%s\",\"inventory\":\"%s\",\"components\":\"%s\",\"sdt\":\"%s\","
          "\"eit\":\"%s\",\"time\":\"%s\",\"services\":%zu,\"events\":%zu,"
          "\"input_bytes\":%" PRIu64
          ",\"outer\":%u,\"inner\":%u,\"format_state\":%u,\"inner_reason\":%u}\n",
          reason, state(v->inventory_state), state(v->components_state), state(v->sdt_state),
          state(v->eit_state), state(v->time_state), v->service_count, v->event_count,
          v->input_bytes, (unsigned)format->outer, (unsigned)format->inner, (unsigned)format->state,
          format->inner_reason);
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

static void hex_bytes(FILE *f, KirinoBytesView bytes) {
  fputc('"', f);
  for (size_t i = 0; i < bytes.size; ++i)
    fprintf(f, "%02x", bytes.data[i]);
  fputc('"', f);
}

static void mmt_context(FILE *f, KirinoMMTContextView context) {
  fputs("\"context\":{", f);
  if (context.kind == KIRINO_MMT_CONTEXT_HCFB) {
    fprintf(f, "\"kind\":\"hcfb\",\"cid\":%u", context.value.hcfb_cid);
  } else if (context.kind == KIRINO_MMT_CONTEXT_ORDINARY_UDP) {
    const KirinoMMTNetworkFlow flow = context.value.ordinary_udp;
    const size_t width = flow.ip_version == 4 ? 4 : 16;
    fprintf(f, "\"kind\":\"ordinary_udp\",\"ip_version\":%u,\"source_hex\":", flow.ip_version);
    hex_bytes(f, (KirinoBytesView){flow.source, width});
    fputs(",\"destination_hex\":", f);
    hex_bytes(f, (KirinoBytesView){flow.destination, width});
    fprintf(f, ",\"source_port\":%u,\"destination_port\":%u", flow.source_port,
            flow.destination_port);
  } else {
    fputs("\"kind\":\"unknown\"", f);
  }
  fputs("},", f);
}

static void subject(FILE *f, KirinoSISubjectView key, KirinoSISourceView source) {
  if (key.kind == KIRINO_TRANSPORT_TS) {
    fprintf(f,
            "\"transport\":\"ts\",\"original_network_id\":%u,"
            "\"transport_stream_id\":%u,\"service_id\":%u,\"eit_pid\":%u,",
            key.value.ts.original_network_id, key.value.ts.transport_stream_id,
            key.value.ts.service_id, source.value.ts.pid);
  } else if (key.kind == KIRINO_TRANSPORT_MMT) {
    fprintf(f,
            "\"transport\":\"mmt\",\"original_network_id\":%u,"
            "\"tlv_stream_id\":%u,\"service_id\":%u,"
            "\"packet_id\":%u,",
            key.value.mmt.original_network_id, key.value.mmt.tlv_stream_id,
            key.value.mmt.service_id, source.value.mmt.packet_id);
    mmt_context(f, source.value.mmt.context);
  } else {
    fputs("\"transport\":\"unknown\",", f);
  }
}

static void details(FILE *f, const char *reason, const KirinoSISnapshotView *v) {
  if (!v) {
    fprintf(f,
            "{\"reason\":\"%s\",\"si\":null,\"services\":null,\"events\":null,\"programs\":null}\n",
            reason);
    return;
  }
  fprintf(f, "{\"reason\":\"%s\",\"services\":[", reason);
  for (size_t i = 0; i < v->service_count; ++i) {
    if (i)
      fputc(',', f);
    const KirinoSIServiceView *service = &v->services[i];
    fprintf(f, "{\"identity\":{\"source\":%" PRIu64 ",\"value\":%" PRIu64 "},",
            service->id.source.value, service->id.value);
    if (service->transport.kind == KIRINO_TRANSPORT_TS) {
      fprintf(f, "\"transport\":\"ts\",\"service_id\":%u,", service->transport.value.ts.service_id);
    } else if (service->transport.kind == KIRINO_TRANSPORT_MMT) {
      fputs("\"transport\":\"mmt\",", f);
      mmt_context(f, service->transport.value.mmt.context);
      fputs("\"package_id_hex\":", f);
      hex_bytes(f, service->transport.value.mmt.package_id);
      fputc(',', f);
    }
    text(f, service->name);
    fputc('}', f);
  }
  fputs("],\"programs\":[", f);
  for (size_t i = 0; i < v->program_count; ++i) {
    const KirinoSIProgramView *p = &v->programs[i];
    if (i)
      fputc(',', f);
    fputc('{', f);
    subject(f, p->subject, p->source);
    fprintf(f, "\"following\":%s,\"has_publication\":%s,\"state\":%u,\"event_count\":%zu}",
            p->following ? "true" : "false", p->has_publication ? "true" : "false",
            (unsigned)p->acquisition.state, p->event_count);
  }
  fputs("],\"events\":[", f);
  for (size_t i = 0; i < v->event_count; ++i) {
    const KirinoSIEventView *e = &v->events[i];
    if (i)
      fputc(',', f);
    fputc('{', f);
    subject(f, e->subject, e->source);
    fprintf(f, "\"event_id\":%u,\"following\":%s,", e->event_id, e->following ? "true" : "false");
    KirinoSITextView title = {0};
    if (e->subject.kind == KIRINO_TRANSPORT_TS && e->details.ts.short_event_count)
      title = e->details.ts.short_events[0].name;
    else if (e->subject.kind == KIRINO_TRANSPORT_MMT)
      title = e->details.mmt.title;
    text(f, title);
    fputs(",\"start_unix\":", f);
    if (e->start_time.valid)
      fprintf(f, "%" PRId64, e->start_time.value);
    else
      fputs("null", f);
    fputc('}', f);
  }
  fputs("]}\n", f);
}

typedef struct {
  int fd;
  bool finite;
  uint64_t length, position;
  _Atomic bool cancelled;
  _Atomic unsigned references;
} InputFile;

static KirinoSourceInfo file_info(void *p) {
  InputFile *s = p;
  return (KirinoSourceInfo){s->finite, false, s->finite, s->length};
}

static KirinoReadResult file_read(void *p, uint8_t *out, size_t capacity) {
  InputFile *s = p;
  for (;;) {
    if (interrupted || atomic_load(&s->cancelled))
      return (KirinoReadResult){KIRINO_CANCELLED, 0, s->position};
    struct pollfd ready = {s->fd, POLLIN, 0};
    int rc = poll(&ready, 1, 20);
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      return (KirinoReadResult){KIRINO_IO_ERROR, 0, s->position};
    }
    if (!rc)
      continue;
    ssize_t n = read(s->fd, out, capacity);
    if (n > 0) {
      uint64_t pos = s->position;
      s->position += (size_t)n;
      return (KirinoReadResult){KIRINO_OK, (size_t)n, pos};
    }
    if (!n)
      return (KirinoReadResult){s->finite ? KIRINO_END : KIRINO_IO_ERROR, 0, s->position};
    if (errno != EAGAIN && errno != EINTR)
      return (KirinoReadResult){KIRINO_IO_ERROR, 0, s->position};
  }
}

static void file_cancel(void *p) { atomic_store(&((InputFile *)p)->cancelled, true); }

static void file_retain(void *p) { atomic_fetch_add(&((InputFile *)p)->references, 1); }

static void file_release(void *p) { atomic_fetch_sub(&((InputFile *)p)->references, 1); }

int main(int argc, char **argv) {
  const char *input = NULL, *output = NULL, *max = NULL, *service = NULL;
  for (int i = 1; i < argc; ++i) {
    const char **slot = NULL;
    if (!strcmp(argv[i], "--input"))
      slot = &input;
    else if (!strcmp(argv[i], "--output"))
      slot = &output;
    else if (!strcmp(argv[i], "--service-id"))
      slot = &service;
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
  unsigned long selected = 0;
  if (service) {
    errno = 0;
    selected = strtoul(service, &end, 10);
    if (errno || !*service || strspn(service, "0123456789") != strlen(service) || *end ||
        !selected || selected > 65535) {
      fputs("invalid service ID\n", stderr);
      return 2;
    }
  }
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = cancel;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) {
    fputs("signal setup failed\n", stderr);
    return 2;
  }
  InputFile file = {.fd = open(input, O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
  struct stat attributes;
  if (file.fd < 0 || fstat(file.fd, &attributes)) {
    if (file.fd >= 0)
      close(file.fd);
    fputs("input open failed\n", stderr);
    return 2;
  }
  file.finite = S_ISREG(attributes.st_mode) && attributes.st_size >= 0;
  file.length = file.finite ? (uint64_t)attributes.st_size : 0;
  KirinoSource source = {&file, file_info, file_read, NULL, file_cancel, file_retain, file_release};
  KirinoAnalysisRequest request = {0};
  request.information = KIRINO_INFO_INVENTORY | KIRINO_INFO_COMPONENTS | KIRINO_INFO_SERVICES |
                        KIRINO_INFO_EVENTS | KIRINO_INFO_BROADCAST_TIME;
  request.max_input_bytes = cap;
  if (selected) {
    request.selection.kind = KIRINO_SERVICE_TS;
    request.selection.value.ts_service_id = (uint16_t)selected;
  }
  KirinoAnalysisRun *run = NULL;
  KirinoAnalysisResult *snapshot = NULL;
  KirinoStatus status = kirino_analysis_run_create(&source, &request, &run);
  if (status != KIRINO_OK) {
    close(file.fd);
    fputs("analysis creation failed\n", stderr);
    return 2;
  }
  KirinoAnalysisRunState acquisition = {0};
  do {
    if (interrupted)
      kirino_analysis_run_cancel(run);
    status = kirino_analysis_run_step(run);
    if (status != KIRINO_OK)
      break;
    status = kirino_analysis_run_query(run, &acquisition);
  } while (status == KIRINO_OK && acquisition.end == KIRINO_RUN_ACTIVE);
  if (status == KIRINO_OK)
    status = kirino_analysis_run_result(run, &snapshot);
  kirino_analysis_run_destroy(run);
  close(file.fd);
  if (status != KIRINO_OK || !snapshot) {
    fputs("snapshot failed\n", stderr);
    return 2;
  }
  const KirinoAnalysisResultView *result_view = kirino_analysis_result_view(snapshot);
  const KirinoSISnapshotView *view = kirino_si_snapshot_view(result_view->si);
  const char *reason = "error";
  int result = 2;
  switch (acquisition.end) {
  case KIRINO_RUN_SATISFIED:
    reason = "ready";
    result = 0;
    break;
  case KIRINO_RUN_EOF:
    reason = "eof";
    result = 0;
    break;
  case KIRINO_RUN_BYTE_LIMIT:
  case KIRINO_RUN_READ_LIMIT:
  case KIRINO_RUN_RETAIN_LIMIT:
  case KIRINO_RUN_DEADLINE:
    reason = "limit";
    result = 3;
    break;
  case KIRINO_RUN_CANCELLED:
    reason = "cancelled";
    result = interrupted ? 128 + interrupted : 130;
    break;
  case KIRINO_RUN_UNSUPPORTED:
    reason = "unsupported";
    result = 4;
    break;
  default:
    break;
  }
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
  summary(stdout, reason, view, &result_view->state.format);
  if (ferror(stdout))
    result = 2;
  kirino_analysis_result_release(snapshot);
  return result;
}
