/* SPDX-License-Identifier: MPL-2.0 */
#include "kirino/decode.h"
#include "kirino/demux.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct {
  FILE *file;
  uint64_t length;
  bool cancelled;
} Input;

static KirinoSourceInfo info(void *p) {
  Input *s = p;
  return (KirinoSourceInfo){true, true, true, s->length};
}

static KirinoReadResult read_input(void *p, uint8_t *out, size_t capacity) {
  Input *s = p;
  uint64_t offset = (uint64_t)ftello(s->file);
  if (s->cancelled)
    return (KirinoReadResult){KIRINO_CANCELLED, 0, offset};
  size_t n = fread(out, 1, capacity, s->file);
  return (KirinoReadResult){n                 ? KIRINO_OK
                            : ferror(s->file) ? KIRINO_IO_ERROR
                                              : KIRINO_END,
                            n, offset};
}

static KirinoSeekResult seek_input(void *p, int64_t offset, KirinoSeekWhence whence) {
  Input *s = p;
  int native = whence == KIRINO_SEEK_SET   ? SEEK_SET
               : whence == KIRINO_SEEK_CUR ? SEEK_CUR
                                           : SEEK_END;
  if (fseeko(s->file, offset, native))
    return (KirinoSeekResult){KIRINO_IO_ERROR, -1};
  return (KirinoSeekResult){KIRINO_OK, ftello(s->file)};
}

static void cancel_input(void *p) { ((Input *)p)->cancelled = true; }

static void lifetime(void *p) { (void)p; }

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  Input input = {.file = fopen(argv[1], "rb")};
  if (!input.file)
    return 3;
  fseeko(input.file, 0, SEEK_END);
  input.length = (uint64_t)ftello(input.file);
  rewind(input.file);
  KirinoSource source = {&input, info, read_input, seek_input, cancel_input, lifetime, lifetime};
  KirinoDemuxConfig config = {.inspection = KIRINO_INSPECTION_HEADERS_ONLY};
  KirinoDemux *demux = NULL;
  KirinoMediaCatalog *catalog = NULL;
  if (kirino_demux_open(&source, &config, &demux) != KIRINO_OK ||
      kirino_demux_media_catalog(demux, &catalog) != KIRINO_OK)
    return 4;
  kirino_demux_destroy(demux);
  fclose(input.file);
  const KirinoMediaCatalogView *v = kirino_media_catalog_view(catalog);
  if (!v || !v->source.value || !v->track_count)
    return 5;
  for (size_t n = 0; n < v->track_count; ++n) {
    const KirinoMediaTrackView *t = &v->tracks[n];
    if (t->id.source.value != v->source.value || t->id.value <= 8191 ||
        t->transport.kind != KIRINO_TRANSPORT_TS || t->id.value == t->transport.value.ts.pid ||
        !t->transport.value.ts.pmt_pid)
      return 6;
    bool belongs = false;
    for (size_t i = 0; i < v->service_count; ++i)
      if (t->service.source.value == v->source.value &&
          t->service.value == v->services[i].id.value &&
          t->transport.value.ts.service_id == v->services[i].transport.value.ts.service_id &&
          t->transport.value.ts.transport_stream_id ==
              v->services[i].transport.value.ts.transport_stream_id)
        belongs = true;
    if (!belongs)
      return 7;
    if (t->kind != KIRINO_MEDIA_CAPTION && t->caption_plane != KIRINO_CAPTION_PLANE_UNKNOWN)
      return 8;
  }
  kirino_media_catalog_retain(catalog);
  kirino_media_catalog_release(catalog);
  kirino_media_catalog_release(catalog);
  puts("PASS public C catalog");
  return 0;
}
