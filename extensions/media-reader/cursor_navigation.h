// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "reader_session.h"
#import <MediaExtension/MEError.h>

namespace kirino::media_reader {
struct CursorPosition {
  std::shared_ptr<const RecordingWindow> window;
  size_t index = 0;

  const Track &track(TrackKind kind) const { return window->recording->track(kind); }
};

struct CursorBookmark {
  std::weak_ptr<const RecordingWindow> window;
  WindowRequest replay;
  size_t index, block_count, block_index;
  CMTime presentation, decode, duration, block_decode, earlier_pts_max, later_pts_min;
  int64_t source_offset;
  uint64_t source_end;
  bool uses_encoded_audio;
  std::array<uint8_t, 32> digest;
  id format;
  AVSampleCursorSyncInfo sync;
  AVSampleCursorDependencyInfo dependency;
};

struct CursorMove {
  CursorPosition position;
  NSError *error = nil;
  int64_t count = 0;
  bool pinned = false;
};

struct CursorBuffer {
  CMSampleBufferRef buffer = nullptr;
  NSError *error = nil;
  std::optional<CursorPosition> prefetch_after = std::nullopt;
};

bool valid_cursor_time(CMTime);
NSError *cursor_error(MEError code, NSString *reason = nil);
CursorBookmark bookmark_cursor(TrackKind, const CursorPosition &);
CMTime confirmed_file_duration(ReadOperation &, const std::shared_ptr<const RecordingWindow> &head);

CursorMove seek_cursor(ReadOperation &, TrackKind, CMTime);
CursorMove last_cursor(ReadOperation &, TrackKind, bool presentation = false);
CursorMove step_cursor(ReadOperation &, TrackKind, const CursorBookmark &, int64_t,
                       bool presentation);
CursorMove step_cursor(ReadOperation &, TrackKind, const CursorBookmark &, CMTime,
                       bool presentation);
CursorBuffer load_cursor_samples(ReadOperation &, TrackKind, const CursorBookmark &,
                                 const CursorBookmark &);
void prefetch_pcm(ReadOperation &, const CursorPosition &);
} // namespace kirino::media_reader
