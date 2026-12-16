// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "recording.hpp"
#import <MediaExtension/MEFormatReader.h>

namespace kirino::media_reader {
inline constexpr size_t max_recording_windows = 6;

struct RecordingWindow {
  std::shared_ptr<const Recording> recording;
  std::shared_ptr<const RecordingIdentity> identity;
  uint64_t physical_start;
  bool begins_recording, ends_recording;
  WindowRequest replay;
};

struct WindowLoad {
  std::shared_ptr<const RecordingWindow> window;
  NSError *error;
};

struct RecordingAnchor {
  uint64_t offset;
  CMTime decode;
};

struct ReadBudget;

class ReadOperation {
public:
  WindowLoad head();
  WindowLoad load(WindowRequest);
  void prefetch(WindowRequest);
  std::span<const std::weak_ptr<const RecordingWindow>> windows() const;
  void touch(const std::shared_ptr<const RecordingWindow> &, bool delivered_video_buffer = false);
  std::span<const RecordingAnchor> anchors(TrackKind) const;
  bool prefer_ts_byte_seek() const;
  size_t bytes_read() const;
  size_t remaining_read_bytes() const;
  void extend_read_budget();
  NSError *error() const;
  void invalidate();

private:
  friend class ReaderSession;
  struct State;
  ReadOperation(State &, ReadBudget &, NSError *admission_error = nil);
  ReadOperation(const ReadOperation &) = delete;
  ReadOperation &operator=(const ReadOperation &) = delete;
  WindowLoad acquire(WindowRequest, bool is_head);

  State &state_;
  ReadBudget &budget_;
  NSError *admission_error_;
};

class ReaderSession {
public:
  ReaderSession(MEByteSource *, int64_t, RecordingFormats formats = RecordingFormats::all);
  ~ReaderSession();
  ReaderSession(const ReaderSession &) = delete;
  ReaderSession &operator=(const ReaderSession &) = delete;
  void perform(void (^)(ReadOperation &));

private:
  std::shared_ptr<ReadOperation::State> state_;
};

void deliver(dispatch_block_t);
} // namespace kirino::media_reader
