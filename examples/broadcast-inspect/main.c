/* SPDX-License-Identifier: MPL-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <kirino/broadcast_events.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;

static void cancel(int signal) { interrupted = signal; }

typedef struct {
  FILE *file;
  uint64_t length, position, deadline;
} Input;

static KirinoSourceInfo input_info(void *context) {
  Input *input = context;
  return (KirinoSourceInfo){true, false, true, input->length};
}

static KirinoReadResult input_read(void *context, uint8_t *bytes, size_t capacity) {
  Input *input = context;
  if (interrupted || kirino_broadcast_uptime_ns() >= input->deadline)
    return (KirinoReadResult){KIRINO_CANCELLED, 0, input->position};
  size_t count = fread(bytes, 1, capacity, input->file);
  KirinoReadResult result = {count                 ? KIRINO_OK
                             : ferror(input->file) ? KIRINO_IO_ERROR
                                                   : KIRINO_END,
                             count, input->position};
  input->position += count;
  return result;
}

static void input_cancel(void *context) { (void)context; }

static void input_retain(void *context) { (void)context; }

static void input_release(void *context) { (void)context; }

static void require(KirinoStatus status) {
  if (status != KIRINO_OK) {
    fprintf(stderr, "broadcast status %d\n", status);
    exit(1);
  }
}

static uint64_t number(const char *value) {
  char *end;
  errno = 0;
  if (!*value || *value == '-') {
    fprintf(stderr, "invalid number\n");
    exit(2);
  }
  unsigned long long result = strtoull(value, &end, 10);
  if (errno || *end) {
    fprintf(stderr, "invalid number\n");
    exit(2);
  }
  return result;
}

static void hash(FILE *out, const uint8_t *bytes, size_t count) {
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  if (count > UINT32_MAX)
    exit(1);
  CC_SHA256(bytes, (CC_LONG)count, digest);
  fputc('"', out);
  for (size_t i = 0; i < sizeof(digest); ++i)
    fprintf(out, "%02x", digest[i]);
  fputc('"', out);
}

int main(int argc, char **argv) {
  const char *usage = "usage: kirino-broadcast-inspect INPUT --service SID "
                      "--max-bytes N --deadline-ms N --report REPORT\n";
  if (argc == 2 && !strcmp(argv[1], "--help")) {
    fputs(usage, stdout);
    return 0;
  }
  if (argc < 2 || (argc - 2) % 2) {
    fputs(usage, stderr);
    return 2;
  }
  uint64_t max_bytes = 64 * 1024 * 1024, deadline_ms = 5000, service = 0;
  const char *report = NULL;
  for (int i = 2; i < argc; i += 2) {
    if (!strcmp(argv[i], "--service"))
      service = number(argv[i + 1]);
    else if (!strcmp(argv[i], "--max-bytes"))
      max_bytes = number(argv[i + 1]);
    else if (!strcmp(argv[i], "--deadline-ms"))
      deadline_ms = number(argv[i + 1]);
    else if (!strcmp(argv[i], "--report"))
      report = argv[i + 1];
    else {
      fputs(usage, stderr);
      return 2;
    }
  }
  if (!report || service > UINT16_MAX || !max_bytes || !deadline_ms || deadline_ms > 86400000)
    return 2;
  uint64_t deadline = kirino_broadcast_uptime_ns() + deadline_ms * 1000000;
  int descriptor = open(argv[1], O_RDONLY | O_NONBLOCK);
  struct stat attributes;
  if (descriptor < 0)
    return 1;
  if (fstat(descriptor, &attributes) || !S_ISREG(attributes.st_mode)) {
    close(descriptor);
    return 1;
  }
  FILE *input = fdopen(descriptor, "rb");
  if (!input) {
    close(descriptor);
    return 1;
  }
  int report_descriptor = open(report, O_WRONLY | O_CREAT | O_NONBLOCK, 0600);
  struct stat report_attributes;
  if (report_descriptor < 0) {
    fclose(input);
    return 1;
  }
  if (fstat(report_descriptor, &report_attributes) || !S_ISREG(report_attributes.st_mode) ||
      (attributes.st_dev == report_attributes.st_dev &&
       attributes.st_ino == report_attributes.st_ino) ||
      ftruncate(report_descriptor, 0)) {
    close(report_descriptor);
    fclose(input);
    return 1;
  }
  FILE *out = fdopen(report_descriptor, "w");
  if (!out) {
    close(report_descriptor);
    fclose(input);
    return 1;
  }
  signal(SIGINT, cancel);
  signal(SIGTERM, cancel);
  KirinoAnalysisConfig config = {0};
  if (service) {
    config.selection.kind = KIRINO_SERVICE_TS;
    config.selection.value.ts_service_id = (uint16_t)service;
  }
  config.max_input_bytes = max_bytes;
  KirinoAnalysis *analysis = NULL;
  KirinoBroadcast *broadcast = NULL;
  require(kirino_analysis_create(&config, &analysis));
  require(kirino_broadcast_create(NULL, &broadcast));
  Input file = {input, (uint64_t)attributes.st_size, 0, deadline};
  KirinoSource source = {&file,        input_info,   input_read,   NULL,
                         input_cancel, input_retain, input_release};
  KirinoInputConfig input_config = {0};
  input_config.identity = kirino_analysis_identity(analysis);
  input_config.max_probe_bytes = max_bytes < 65536 ? max_bytes : 65536;
  input_config.max_probe_milliseconds = (uint32_t)deadline_ms;
  KirinoInput *classified = NULL;
  require(kirino_input_create(&source, &input_config, &classified));
  KirinoStatus probe_status = kirino_input_probe(classified);
  KirinoInputInfo format = {0};
  kirino_input_info(classified, &format);
  KirinoSource reader = kirino_input_source(classified);
  const char *format_name = format.outer == KIRINO_OUTER_TS188   ? "ts188"
                            : format.outer == KIRINO_OUTER_TS192 ? "ts192"
                            : format.outer == KIRINO_OUTER_TS204 ? "ts204"
                                                                 : "unverified";
  uint16_t selected = (uint16_t)service;
  KirinoBroadcastRequest request = {0};
  request.mask = KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS;
  if (service) {
    request.services = &selected;
    request.service_count = 1;
  }
  require(kirino_analysis_set_broadcast(analysis, broadcast, &request));
  uint8_t bytes[188 * 16];
  uint64_t offset = 0;
  const char *terminal = "eof";
  CC_SHA256_CTX input_hash;
  CC_SHA256_Init(&input_hash);
  while (probe_status == KIRINO_OK && format.inner == KIRINO_INNER_TS) {
    if (interrupted) {
      terminal = "cancelled";
      break;
    }
    if (kirino_broadcast_uptime_ns() >= deadline) {
      terminal = "deadline";
      break;
    }
    if (offset == max_bytes) {
      terminal = offset == file.length ? "eof" : "byte-limit";
      break;
    }
    size_t capacity =
        (size_t)((max_bytes - offset) < sizeof(bytes) ? max_bytes - offset : sizeof(bytes));
    KirinoReadResult read = reader.read(reader.context, bytes, capacity);
    size_t count = read.count;
    if (read.status == KIRINO_CANCELLED) {
      terminal = interrupted ? "cancelled" : "deadline";
      break;
    }
    if (read.status != KIRINO_OK && read.status != KIRINO_END) {
      terminal = "io-error";
      break;
    }
    if (!count)
      break;
    CC_SHA256_Update(&input_hash, bytes, (CC_LONG)count);
    require(kirino_analysis_feed(analysis, bytes, count, offset));
    offset += count;
    require(kirino_broadcast_process(broadcast, 0, NULL));
  }
  if (probe_status != KIRINO_OK || format.inner != KIRINO_INNER_TS)
    terminal = interrupted                                ? "cancelled"
               : kirino_broadcast_uptime_ns() >= deadline ? "deadline"
                                                          : "unsupported-format";
  if (probe_status != KIRINO_OK && format.end_reason == KIRINO_INPUT_END_BYTE_LIMIT &&
      max_bytes <= 65536 && max_bytes < file.length)
    terminal = "byte-limit";
  require(kirino_analysis_finish(analysis));
  kirino_input_release(classified);
  fclose(input);
  for (int i = 0; i < 64; i++)
    require(kirino_broadcast_process(broadcast, 0, NULL));
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(digest, &input_hash);
  KirinoBroadcastDelta *delta = NULL;
  require(kirino_broadcast_changes(broadcast, NULL, &delta));
  const KirinoBroadcastDeltaView *view = kirino_broadcast_delta_view(delta);
  const KirinoBroadcastSnapshotView *catalog = view->catalog;
  fprintf(out,
          "{\"schema\":1,\"format\":\"%s\",\"inputBytes\":"
          "%" PRIu64 ",\"inputSHA256\":\"",
          format_name, offset);
  for (size_t i = 0; i < sizeof(digest); i++)
    fprintf(out, "%02x", digest[i]);
  fprintf(out,
          "\",\"requestedService\":%" PRIu64
          ",\"requestedMask\":%u,\"observedMask\":%u,\"source\":%" PRIu64 ",\"epoch\":%" PRIu64
          ",\"requestRevision\":%" PRIu64 ",\"serviceCount\":%zu,\"bitCount\":%zu,\"components\":[",
          service, request.mask, view->summary.observed_mask,
          view->summary.stamp.observation.source.value,
          view->summary.stamp.observation.acquisition_epoch, view->summary.stamp.request_revision,
          catalog ? catalog->service_count : 0, catalog ? catalog->bit_count : 0);
  size_t component_count = 0;
  if (catalog)
    for (size_t i = 0; i < catalog->service_count; i++)
      for (size_t j = 0; j < catalog->services[i].component_count; j++) {
        const KirinoBroadcastComponentView *component = &catalog->services[i].components[j];
        if (component_count++)
          fputc(',', out);
        fprintf(out, "{\"serviceID\":%u,\"pid\":%u,\"componentTag\":%u}",
                catalog->services[i].service_id, component->pid, component->component_tag);
      }
  fputs("],\"diis\":[", out);
  for (size_t i = 0; i < view->dii_count; ++i) {
    const KirinoBroadcastDIIComponentView *dii = &view->diis[i];
    if (i)
      fputc(',', out);
    fprintf(out,
            "{\"serviceID\":%u,\"pid\":%u,\"componentTag\":%u,"
            "\"state\":%u,\"reasons\":%u,\"hasDII\":%s,"
            "\"contentRevision\":%" PRIu64 ",\"downloadID\":%u,"
            "\"transactionID\":%u,\"dataEventID\":%u,\"blockSize\":%u,"
            "\"returnToEntryFlag\":%s,\"modules\":[",
            dii->service_id, dii->pid, dii->component_tag, dii->acquisition.state,
            dii->acquisition.reasons, dii->has_dii ? "true" : "false", dii->content_revision,
            dii->download_id, dii->transaction_id, dii->data_event_id, dii->block_size,
            !dii->has_return_to_entry_flag ? "null"
            : dii->return_to_entry_flag    ? "true"
                                           : "false");
    for (size_t j = 0; j < dii->module_count; ++j) {
      const KirinoBroadcastDIIModuleView *module = &dii->modules[j];
      if (j)
        fputc(',', out);
      fprintf(out, "{\"moduleID\":%u,\"version\":%u,\"declaredSize\":%u}", module->key.module_id,
              module->key.wire_version, module->declared_size);
    }
    fputs("]}", out);
  }
  fputs("],\"modules\":[", out);
  size_t bodies = 0;
  bool acquisition_failed = false;
  for (size_t i = 0; i < view->module_count; i++) {
    if (interrupted) {
      terminal = "cancelled";
      break;
    }
    if (kirino_broadcast_uptime_ns() >= deadline) {
      terminal = "deadline";
      break;
    }
    if (i)
      fputc(',', out);
    const KirinoModuleKey *key = &view->modules[i].key;
    KirinoModuleMetadataResult metadata = {0};
    require(kirino_broadcast_module_metadata(broadcast, key, &metadata));
    KirinoModuleResult result = {0};
    require(kirino_broadcast_acquire_module(broadcast, key, &result));
    const KirinoModuleBundleView *members =
        metadata.metadata ? kirino_module_metadata_view(metadata.metadata) : NULL;
    fprintf(out,
            "{\"moduleID\":%u,\"version\":%u,\"pid\":%u,\"componentTag\":%u,"
            "\"downloadID\":%u,\"transactionID\":%u,\"state\":%u,"
            "\"metadataCount\":%"
            "zu,\"resources\":[",
            key->module_id, key->wire_version, key->pid, key->component_tag, key->download_id,
            key->transaction_id, result.state, members ? members->resource_count : 0);
    if (result.bundle) {
      const KirinoModuleBundleView *bundle = kirino_module_bundle_view(result.bundle);
      for (size_t ordinal = 0; ordinal < bundle->resource_count; ordinal++) {
        if (ordinal)
          fputc(',', out);
        KirinoResource *resource = NULL;
        const uint8_t *body = NULL;
        size_t size = 0;
        require(kirino_module_bundle_resource(result.bundle, ordinal, &resource));
        require(kirino_resource_bytes(resource, &body, &size));
        fprintf(out, "{\"ordinal\":%zu,\"bytes\":%zu,\"sha256\":", ordinal, size);
        hash(out, body, size);
        fputc('}', out);
        ++bodies;
        kirino_resource_release(resource);
      }
      kirino_module_bundle_release(result.bundle);
    } else
      acquisition_failed = true;
    if (metadata.metadata)
      kirino_module_metadata_release(metadata.metadata);
    fputs("]}", out);
  }
  fputs("],\"events\":[", out);
  KirinoBroadcastCursor cursor = {0};
  bool has_cursor = false;
  size_t events = 0;
  uint32_t gaps = 0;
  for (size_t page_index = 0; page_index < 64; page_index++) {
    KirinoBroadcastEventPage *page = NULL;
    require(kirino_broadcast_events(broadcast, has_cursor ? &cursor : NULL, 128, &page));
    const KirinoBroadcastEventPageView *items = kirino_broadcast_event_page_view(page);
    gaps |= items->gap.reasons;
    for (size_t i = 0; i < items->event_count; i++) {
      const KirinoBroadcastEventView *event = &items->events[i];
      if (events++)
        fputc(',', out);
      fprintf(out,
              "{\"sequence\":%" PRIu64 ",\"kind\":%u,\"timeKind\":%u,\"pid\":%u,\"contentID\":%u,"
              "\"nptReference\":%" PRId64 "}",
              event->sequence, event->kind, event->time.kind, event->pid, event->npt.content_id,
              event->npt.npt_reference);
    }
    cursor = items->next_cursor;
    has_cursor = true;
    bool more = items->has_more;
    kirino_broadcast_event_page_release(page);
    if (!more)
      break;
  }
  KirinoBroadcastWork work = {0};
  require(kirino_broadcast_work(broadcast, &work));
  if (interrupted)
    terminal = "cancelled";
  else if (kirino_broadcast_uptime_ns() >= deadline)
    terminal = "deadline";
  fprintf(out,
          "],\"terminal\":\"%s\",\"bodyCount\":%zu,\"eventCount\":%zu,"
          "\"eventGapReasons\":%u,\"eventState\":%u,\"resourceState\":%u,"
          "\"ingressGaps\":%" PRIu64 ",\"retainedBytes\":%zu,\"retainedLimit\":67108864,"
          "\"acquisitionFailed\":%s,\"backendEvidence\":\"analysis-only-link-"
          "closure\",\"decoderEntries\":0}\n",
          terminal, bodies, events, gaps, work.summary.events.state, work.summary.resources.state,
          work.summary.ingress_gaps, work.retention.retained_bytes,
          acquisition_failed ? "true" : "false");
  kirino_broadcast_delta_release(delta);
  kirino_analysis_destroy(analysis);
  kirino_broadcast_release(broadcast);
  if (fclose(out))
    return 1;
  return strcmp(terminal, "eof") ? 1 : 0;
}
