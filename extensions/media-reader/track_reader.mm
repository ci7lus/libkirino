// SPDX-License-Identifier: MPL-2.0
#import "track_reader.h"
#import "cursor_navigation.h"

#include <mutex>

namespace {
using namespace kirino::media_reader;
using CursorHandler = void (^)(id<MESampleCursor>, NSError *);
using CountHandler = void (^)(int64_t, NSError *);
using TimeHandler = void (^)(CMTime, BOOL, NSError *);

class CursorState {
public:
  explicit CursorState(CursorBookmark position) : position_(std::move(position)) {}

  CursorBookmark snapshot() const {
    std::lock_guard lock(mutex_);
    return position_;
  }

  void update(CursorBookmark position) {
    std::lock_guard lock(mutex_);
    position_ = std::move(position);
  }

private:
  mutable std::mutex mutex_;
  CursorBookmark position_;
};
} // namespace

@interface KirinoSampleCursor : NSObject <MESampleCursor>
- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session
                           kind:(TrackKind)kind
                       position:(CursorBookmark)position;
@end

@implementation KirinoSampleCursor {
  std::shared_ptr<ReaderSession> _session;
  std::shared_ptr<CursorState> _cursor;
  TrackKind _kind;
}

- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session
                           kind:(TrackKind)kind
                       position:(CursorBookmark)position {
  if ((self = [super init])) {
    _session = std::move(session);
    _kind = kind;
    try {
      _cursor = std::make_shared<CursorState>(std::move(position));
    } catch (const std::bad_alloc &) {
      return nil;
    }
  }
  return self;
}

- (id)copyWithZone:(NSZone *)zone {
  return [[KirinoSampleCursor allocWithZone:zone] initWithSession:_session
                                                             kind:_kind
                                                         position:_cursor->snapshot()];
}

- (CMTime)presentationTimeStamp {
  return _cursor->snapshot().presentation;
}

- (CMTime)decodeTimeStamp {
  return _cursor->snapshot().decode;
}

- (CMTime)currentSampleDuration {
  const auto duration = _cursor->snapshot().duration;
  return CMTIME_IS_VALID(duration) ? duration : kCMTimeIndefinite;
}

- (CMFormatDescriptionRef)currentSampleFormatDescription {
  const auto position = _cursor->snapshot();
  const auto format = (__bridge CMFormatDescriptionRef)position.format;
  return static_cast<CMFormatDescriptionRef>(CFAutorelease(CFRetain(format)));
}

- (AVSampleCursorSyncInfo)syncInfo {
  return _cursor->snapshot().sync;
}

- (AVSampleCursorDependencyInfo)dependencyInfo {
  return _cursor->snapshot().dependency;
}

- (void)stepCount:(int64_t)count
    inPresentationOrder:(bool)presentation
             completion:(CountHandler)completion {
  auto state = _cursor;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    auto result = step_cursor(operation, kind, state->snapshot(), count, presentation);
    if (result.position.window)
      state->update(bookmark_cursor(kind, result.position));
    const auto actual = result.count;
    auto error = result.error;
    deliver(^{
      completion(actual, error);
    });
  });
}

- (void)stepInDecodeOrderByCount:(int64_t)count completionHandler:(CountHandler)completion {
  [self stepCount:count inPresentationOrder:false completion:completion];
}

- (void)stepInPresentationOrderByCount:(int64_t)count completionHandler:(CountHandler)completion {
  [self stepCount:count inPresentationOrder:true completion:completion];
}

- (void)stepTime:(CMTime)delta
    inPresentationOrder:(bool)presentation
             completion:(TimeHandler)completion {
  auto state = _cursor;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    auto result = step_cursor(operation, kind, state->snapshot(), delta, presentation);
    auto actual = kCMTimeInvalid;
    if (result.position.window) {
      actual = result.position.track(kind).timestamp(result.position.index, presentation);
      state->update(bookmark_cursor(kind, result.position));
    }
    const BOOL pinned = result.pinned;
    auto error = result.error;
    deliver(^{
      completion(actual, pinned, error);
    });
  });
}

- (void)stepByDecodeTime:(CMTime)delta completionHandler:(TimeHandler)completion {
  [self stepTime:delta inPresentationOrder:false completion:completion];
}

- (void)stepByPresentationTime:(CMTime)delta completionHandler:(TimeHandler)completion {
  [self stepTime:delta inPresentationOrder:true completion:completion];
}

- (BOOL)sharesTrackWith:(id<MESampleCursor>)cursor {
  if (![cursor isKindOfClass:KirinoSampleCursor.class])
    return NO;
  KirinoSampleCursor *other = (KirinoSampleCursor *)cursor;
  return _session == other->_session && _kind == other->_kind;
}

- (BOOL)samplesWithEarlierDTSsMayHaveLaterPTSsThanCursor:(id<MESampleCursor>)cursor {
  if (![self sharesTrackWith:cursor])
    return YES;
  const auto position = _cursor->snapshot();
  const auto target = cursor == self ? position.presentation : cursor.presentationTimeStamp;
  return valid_cursor_time(position.earlier_pts_max) &&
         CMTimeCompare(position.earlier_pts_max, target) > 0;
}

- (BOOL)samplesWithLaterDTSsMayHaveEarlierPTSsThanCursor:(id<MESampleCursor>)cursor {
  if (![self sharesTrackWith:cursor])
    return YES;
  const auto position = _cursor->snapshot();
  const auto target = cursor == self ? position.presentation : cursor.presentationTimeStamp;
  return valid_cursor_time(position.later_pts_min) &&
         CMTimeCompare(position.later_pts_min, target) < 0;
}

- (MESampleLocation *)sampleLocationReturningError:(NSError **)error {
  if (error)
    *error = cursor_error(MEErrorLocationNotAvailable);
  return nil;
}

- (MESampleCursorChunk *)chunkDetailsReturningError:(NSError **)error {
  if (error)
    *error = cursor_error(MEErrorLocationNotAvailable);
  return nil;
}

- (void)loadSampleBufferContainingSamplesToEndCursor:(id<MESampleCursor>)endCursor
                                   completionHandler:
                                       (void (^)(CMSampleBufferRef, NSError *))completion {
  if (endCursor && ![self sharesTrackWith:endCursor]) {
    completion(nullptr, cursor_error(MEErrorInvalidParameter));
    return;
  }
  auto beginState = _cursor;
  auto endState = endCursor ? ((KirinoSampleCursor *)endCursor)->_cursor : beginState;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    auto begin = beginState->snapshot();
    auto end = beginState == endState ? begin : endState->snapshot();
    const auto result = load_cursor_samples(operation, kind, begin, end);
    const auto buffer = result.buffer;
    NSError *error = result.error;
    deliver(^{
      completion(buffer, error);
      if (buffer)
        CFRelease(buffer);
    });
    if (result.prefetch_after)
      prefetch_pcm(operation, *result.prefetch_after);
  });
}

@end

namespace {
void deliver_cursor(std::weak_ptr<ReaderSession> session, TrackKind kind, CursorMove result,
                    CursorHandler completion) {
  auto error = result.error;
  const auto position =
      result.position.window ? std::optional(bookmark_cursor(kind, result.position)) : std::nullopt;
  deliver(^{
    auto owner = session.lock();
    if (error) {
      completion(nil, error);
    } else if (!owner) {
      completion(nil, cursor_error(MEErrorInternalFailure, @"cancelled"));
    } else if (!position) {
      completion(nil, cursor_error(MEErrorInternalFailure));
    } else {
      auto cursor = [[KirinoSampleCursor alloc] initWithSession:std::move(owner)
                                                           kind:kind
                                                       position:*position];
      completion(cursor, cursor ? nil : cursor_error(MEErrorAllocationFailure));
    }
  });
}
} // namespace

@interface KirinoTrackReader : NSObject <METrackReader>
- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session
                           head:(std::shared_ptr<const RecordingWindow>)head
                           kind:(TrackKind)kind;
@end

@implementation KirinoTrackReader {
  std::shared_ptr<ReaderSession> _session;
  std::shared_ptr<const RecordingWindow> _head;
  TrackKind _kind;
}

- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session
                           head:(std::shared_ptr<const RecordingWindow>)head
                           kind:(TrackKind)kind {
  if ((self = [super init])) {
    _session = std::move(session);
    _head = std::move(head);
    _kind = kind;
  }
  return self;
}

- (void)loadTrackInfoWithCompletionHandler:(void (^)(METrackInfo *, NSError *))completion {
  const auto &track = _head->recording->track(_kind);
  const auto format = track.format();
  auto descriptions = [NSMutableArray arrayWithCapacity:track.format_count()];
  for (size_t i = 0; i < track.format_count(); ++i)
    [descriptions addObject:(__bridge id)track.format_at(i)];
  auto info = [[METrackInfo alloc] initWithMediaType:CMFormatDescriptionGetMediaType(format)
                                             trackID:static_cast<CMPersistentTrackID>(_kind) + 1
                                  formatDescriptions:descriptions];
  info.enabled = YES;
  info.naturalTimescale = track.timestamp(0, true).timescale;
  if (_kind == TrackKind::video) {
    info.naturalSize = CMVideoFormatDescriptionGetPresentationDimensions(format, true, true);
    info.preferredTransform = CGAffineTransformIdentity;
    info.requiresFrameReordering = track.requires_reordering() || !_head->ends_recording;
    double duration_seconds = 0;
    size_t timed_samples = 0;
    for (const auto &sample : track.samples()) {
      if (valid_cursor_time(sample.duration) && sample.duration.value > 0) {
        duration_seconds += CMTimeGetSeconds(sample.duration);
        ++timed_samples;
      }
    }
    if (timed_samples)
      info.nominalFrameRate = Float32(timed_samples / duration_seconds);
  }
  completion(info, nil);
}

- (void)generateSampleCursorAtPresentationTimeStamp:(CMTime)pts
                                  completionHandler:(CursorHandler)completion {
  std::weak_ptr<ReaderSession> session = _session;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    deliver_cursor(session, kind, seek_cursor(operation, kind, pts), completion);
  });
}

- (void)generateSampleCursorAtFirstSampleInDecodeOrderWithCompletionHandler:
    (CursorHandler)completion {
  std::weak_ptr<ReaderSession> session = _session;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    auto head = operation.head();
    deliver_cursor(session, kind, {{std::move(head.window), 0}, head.error}, completion);
  });
}

- (void)generateSampleCursorAtLastSampleInDecodeOrderWithCompletionHandler:
    (CursorHandler)completion {
  std::weak_ptr<ReaderSession> session = _session;
  const auto kind = _kind;
  _session->perform(^(ReadOperation &operation) {
    deliver_cursor(session, kind, last_cursor(operation, kind), completion);
  });
}

@end

namespace kirino::media_reader {
NSArray<id<METrackReader>> *track_readers(std::shared_ptr<ReaderSession> session,
                                          std::shared_ptr<const RecordingWindow> head) {
  return @[
    [[KirinoTrackReader alloc] initWithSession:session head:head kind:TrackKind::video],
    [[KirinoTrackReader alloc] initWithSession:std::move(session)
                                          head:std::move(head)
                                          kind:TrackKind::audio]
  ];
}
} // namespace kirino::media_reader
