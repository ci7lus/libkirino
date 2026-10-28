/* SPDX-License-Identifier: MPL-2.0 */
#include <inttypes.h>
#include <kirino/dvr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int drain(KirinoTSWriteJob *job) {
  for (;;) {
    KirinoStatus status = kirino_ts_write_job_step(job, NULL);
    if (status == KIRINO_END)
      return 0;
    if (status != KIRINO_OK && status != KIRINO_AGAIN)
      return 1;
  }
}

static uint64_t hash_file(const char *path) {
  FILE *file = fopen(path, "rb");
  if (!file)
    return 0;
  uint64_t hash = UINT64_C(14695981039346656037);
  unsigned char bytes[4096];
  size_t count;
  while ((count = fread(bytes, 1, sizeof(bytes), file)))
    for (size_t n = 0; n < count; ++n)
      hash = (hash ^ bytes[n]) * UINT64_C(1099511628211);
  if (ferror(file))
    hash = 0;
  fclose(file);
  return hash;
}

int main(int argc, char **argv) {
  if (argc != 4 && argc != 5) {
    fputs("usage: kirino-dvr-record input.ts saved.ts report.json [--record]\n", stderr);
    return 2;
  }
  int recording = argc == 5 && strcmp(argv[4], "--record") == 0;
  if (argc == 5 && !recording)
    return 2;
  FILE *input = fopen(argv[1], "rb");
  if (!input || fseek(input, 0, SEEK_END))
    return 2;
  long size = ftell(input);
  if (size <= 0 || size > 16 * 1024 * 1024 || fseek(input, 0, SEEK_SET)) {
    fclose(input);
    return 2;
  }
  KirinoDVRLimits limits = {0};
  limits.max_total_bytes = 64 * 1024 * 1024;
  limits.max_past_bytes = (uint64_t)size + 188;
  limits.max_index_bytes = 8 * 1024 * 1024;
  limits.max_index_entries = 16384;
  limits.max_bootstrap_bytes = 1024 * 1024;
  limits.max_snapshot_bytes = 1024 * 1024;
  limits.max_readers = 4;
  limits.max_reader_bytes = 262144;
  limits.max_jobs = 2;
  limits.max_export_pin_bytes = 32 * 1024 * 1024;
  limits.max_writer_queue_bytes = 1024 * 1024;
  KirinoDVR *dvr = NULL;
  KirinoDVRSnapshot *snapshot = NULL;
  KirinoTSWriteJob *job = NULL;
  KirinoTSWriteResult *result = NULL;
  KirinoDVRRange requested = {0};
  uint16_t service = 0;
  int exit_code = 1;
  if (kirino_dvr_create(NULL, &limits, &dvr, NULL) != KIRINO_OK)
    goto done;
  unsigned char bytes[65424];
  size_t count;
  uint64_t offset = 0;
  while ((count = fread(bytes, 1, sizeof(bytes), input))) {
    if (kirino_dvr_feed(dvr, bytes, count, offset, NULL) != KIRINO_OK)
      goto done;
    offset += count;
  }
  if (ferror(input) || kirino_dvr_snapshot(dvr, &snapshot, NULL) != KIRINO_OK)
    goto done;
  const KirinoDVRSnapshotView *view = kirino_dvr_snapshot_view(snapshot);
  if (!view->range_count) {
    fputs("no proven original bootstrap\n", stderr);
    goto done;
  }
  requested = view->ranges[0];
  KirinoDVRReaderResult reader = {0};
  if (kirino_dvr_reader_create(dvr, &requested.begin, &reader, NULL) != KIRINO_OK || !reader.reader)
    goto done;
  service = reader.clock.ts_service_id;
  kirino_dvr_reader_release(reader.reader);
  if (recording) {
    KirinoDVRRecordingStart start = {KIRINO_DVR_RECORD_POSITION, requested.begin};
    if (kirino_dvr_record_create(dvr, &start, argv[2], NULL, &job, NULL) != KIRINO_OK)
      goto done;
    if (kirino_ts_write_job_finish(job, NULL) != KIRINO_OK)
      goto done;
  } else if (kirino_dvr_export_create(dvr, &requested, argv[2], NULL, &job, NULL) != KIRINO_OK)
    goto done;
  if (kirino_dvr_finish(dvr, KIRINO_DVR_INPUT_ENDED, NULL) != KIRINO_OK || drain(job))
    goto done;
  if (kirino_ts_write_job_result(job, &result, NULL) != KIRINO_OK)
    goto done;
  const KirinoTSWriteResultView *saved = kirino_ts_write_result_view(result);
  KirinoDVRMemoryUsage memory = {0};
  if (kirino_dvr_memory_usage(dvr, &memory) != KIRINO_OK)
    goto done;
  FILE *report = fopen(argv[3], "wx");
  if (!report)
    goto done;
  int success = saved->end == KIRINO_TS_COMPLETED || saved->end == KIRINO_TS_FINISHED;
  fprintf(
      report,
      "{\"status\":\"%s\",\"job_end\":%u,\"source\":%" PRIu64 ",\"request_source\":%" PRIu64
      ",\"result_source\":%" PRIu64 ",\"dvr_id\":%" PRIu64 ",\"ts_service_id\":%u,"
      "\"saved_begin\":%" PRIu64 ",\"saved_end\":%" PRIu64 ",\"packet_count\":%" PRIu64
      ",\"complete_packet_bytes\":%" PRIu64 ",\"file_size\":%" PRIu64 ",\"peak_bytes\":%" PRIu64
      ",\"max_total_bytes\":%" PRIu64 ",\"packet_hash_fnv1a64\":\"%016" PRIx64 "\","
      "\"bootstrap_reason\":%u,\"partial_file\":%s,\"flush_completed\":%s,\"close_completed\":%s,"
      "\"io_errno\":%d,\"flush_errno\":%d,\"close_errno\":%d,\"sync_errno\":%d,"
      "\"readers\":0,\"workers\":0,\"http_connections\":0,\"display_evidence\":false,\"audio_"
      "evidence\":false}\n",
      success ? "completed" : "failed", (unsigned)saved->end, view->source.value,
      requested.begin.source.value, saved->source_observation.source.value, view->dvr_id, service,
      saved->begin_offset, saved->end_offset, saved->complete_packet_bytes / 188,
      saved->complete_packet_bytes, saved->file_size, memory.peak_bytes, limits.max_total_bytes,
      hash_file(argv[2]), (unsigned)saved->bootstrap_reason, saved->partial_file ? "true" : "false",
      saved->flush_completed ? "true" : "false", saved->close_completed ? "true" : "false",
      saved->io_errno, saved->flush_errno, saved->close_errno, saved->sync_errno);
  int report_failed = ferror(report);
  if (fclose(report))
    report_failed = 1;
  exit_code = success && !report_failed ? 0 : 1;
done:
  if (job) {
    kirino_ts_write_job_cancel(job);
    kirino_ts_write_job_release(job);
  }
  kirino_ts_write_result_release(result);
  kirino_dvr_snapshot_release(snapshot);
  kirino_dvr_release(dvr);
  fclose(input);
  return exit_code;
}
