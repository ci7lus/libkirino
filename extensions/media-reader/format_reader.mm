// SPDX-License-Identifier: MPL-2.0
#import "format_reader.h"
#import "KirinoMediaReader.h"
#import "cursor_navigation.h"
#import "reader_session.h"
#import "track_reader.h"
#import <CommonCrypto/CommonDigest.h>
#import <MediaExtension/MEError.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

namespace kirino::media_reader {
using Clock = std::chrono::steady_clock;

struct ReadBudget {
  Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);
  size_t byte_limit = max_recording_read_bytes;
  size_t physical_bytes = 0, forwarded_bytes = 0, read_requests = 0;
};

namespace {
constexpr size_t max_extended_read_bytes = 2 * max_recording_read_bytes;
constexpr size_t read_ahead_bytes = 64 * 1024;
constexpr size_t max_read_requests = 8192;
constexpr size_t max_process_reads = 16;
constexpr size_t max_process_windows = 16;
constexpr size_t max_recording_operations = 32;
constexpr size_t max_process_operations = 128;
constexpr size_t max_track_anchors = 64;
constexpr size_t max_mix_checkpoints = 512;
std::atomic_size_t process_reads = 0;
std::atomic_size_t process_windows = 0;
std::atomic_size_t process_operations = 0;

bool reserve(std::atomic_size_t &count, size_t limit) {
  auto current = count.load();
  while (current < limit) {
    if (count.compare_exchange_weak(current, current + 1))
      return true;
  }
  return false;
}

enum class ReadFailure { none, cancelled, deadline, io, early_eof, invalid_read, busy, capacity };

NSError *media_error(MEError code, NSString *reason, NSError *underlying = nil) {
  NSMutableDictionary *details =
      [@{@"io.github.ci7lus.libkirino.media-reader.reason" : reason} mutableCopy];
  if (underlying)
    details[NSUnderlyingErrorKey] = underlying;
  return [NSError errorWithDomain:MediaExtensionErrorDomain code:code userInfo:details];
}

struct ByteRequest {
  explicit ByteRequest(Clock::time_point cutoff) : deadline(cutoff) {}

  const Clock::time_point deadline;
  std::mutex mutex;
  std::condition_variable ready;
  bool completed = false;
  NSData *data = nil;
  NSError *error = nil;
  ReadFailure failure = ReadFailure::none;

  void finish(size_t requested, NSData *bytes, NSError *readError) {
    const auto completed_at = Clock::now();
    std::lock_guard lock(mutex);
    if (completed)
      return;
    if (completed_at >= deadline) {
      failure = ReadFailure::deadline;
    } else if (readError) {
      failure = [readError.domain isEqualToString:MediaExtensionErrorDomain] &&
                        readError.code == MEErrorEndOfStream
                    ? ReadFailure::early_eof
                    : ReadFailure::io;
      error = readError;
    } else if (!bytes.length) {
      failure = ReadFailure::early_eof;
    } else if (bytes.length > requested) {
      failure = ReadFailure::invalid_read;
    } else {
      data = [bytes copy];
    }
    completed = true;
    ready.notify_one();
  }
};

class SourceWitness {
public:
  static constexpr size_t page_bytes = 4096;

  bool compare(uint64_t offset, NSData *data) {
    const auto *bytes = static_cast<const uint8_t *>(data.bytes);
    std::span<const uint8_t> input(bytes, size_t(data.length));
    if (!compare_prefix(offset, input))
      return false;
    if (partial_size_ && offset == partial_page_ * page_bytes + partial_size_) {
      const auto count = std::min(input.size(), page_bytes - partial_size_);
      std::memcpy(partial_.data() + partial_size_, input.data(), count);
      partial_size_ += count;
      if (partial_size_ < page_bytes)
        return true;
      if (!compare_page(partial_page_, partial_.data()))
        return false;
      offset += count;
      input = input.subspan(count);
    }
    partial_size_ = 0;
    const auto skipped = (page_bytes - offset % page_bytes) % page_bytes;
    if (skipped >= input.size())
      return true;
    offset += skipped;
    input = input.subspan(skipped);
    auto page = offset / page_bytes;
    while (input.size() >= page_bytes) {
      if (!compare_page(page++, input.data()))
        return false;
      input = input.subspan(page_bytes);
    }
    if (!input.empty()) {
      std::ranges::copy(input, partial_.begin());
      partial_page_ = page;
      partial_size_ = input.size();
    }
    return true;
  }

private:
  using Digest = std::array<unsigned char, CC_SHA256_DIGEST_LENGTH>;

  bool compare_page(uint64_t number, const uint8_t *data) {
    Digest digest;
    CC_SHA256(data, page_bytes, digest.data());
    auto &page = pages_[number % pages_.size()];
    if (page.number == number)
      return digest == page.digest;
    page = {number, digest};
    return true;
  }

  bool compare_prefix(uint64_t offset, std::span<const uint8_t> input) {
    if (offset > prefix_size_ || offset >= prefix_.size())
      return true;
    const auto start = size_t(offset);
    const auto length = std::min(input.size(), prefix_.size() - start);
    const auto known = std::min(length, prefix_size_ - start);
    if (std::memcmp(prefix_.data() + start, input.data(), known))
      return false;
    if (known < length) {
      std::memcpy(prefix_.data() + prefix_size_, input.data() + known, length - known);
      prefix_size_ = start + length;
    }
    return true;
  }

  struct Page {
    uint64_t number = UINT64_MAX;
    Digest digest;
  };

  // Keep the head and a bounded set of raw page digests for later replay.
  std::array<Page, 8192> pages_{};
  std::array<uint8_t, page_bytes> prefix_, partial_;
  uint64_t partial_page_ = 0;
  size_t prefix_size_ = 0, partial_size_ = 0;
};

class ReadSlot {
public:
  enum class Admission { ready, cancelled, busy, limit };

  ~ReadSlot() {
    if (pending_)
      --process_reads;
  }

  Admission start(const std::shared_ptr<ByteRequest> &request) {
    std::lock_guard lock(mutex_);
    if (cancelled_)
      return Admission::cancelled;
    if (pending_)
      return Admission::busy;
    if (!reserve(process_reads, max_process_reads))
      return Admission::limit;
    pending_ = request;
    return Admission::ready;
  }

  void finish(const std::shared_ptr<ByteRequest> &request, size_t requested, NSData *data,
              NSError *error) {
    std::lock_guard lock(mutex_);
    if (pending_ != request)
      return;
    request->finish(requested, data, error);
    pending_.reset();
    --process_reads;
  }

  void cancel() {
    std::lock_guard lock(mutex_);
    cancelled_ = true;
    if (!pending_)
      return;
    std::lock_guard request_lock(pending_->mutex);
    pending_->completed = true;
    pending_->ready.notify_one();
  }

  bool cancelled() const { return cancelled_.load(); }

private:
  std::mutex mutex_;
  std::shared_ptr<ByteRequest> pending_;
  std::atomic_bool cancelled_ = false;
};

class ByteInput {
public:
  ByteInput(MEByteSource *source, int64_t length, std::shared_ptr<ReadSlot> slot,
            ReadBudget &budget, SourceWitness &witness)
      : source_(source), length_(length), slot_(std::move(slot)), budget_(budget),
        witness_(witness) {}

  bool unchanged() const { return source_.fileLength == length_; }

  KirinoStatus verify_prefix() {
    std::array<uint8_t, SourceWitness::page_bytes> scratch;
    const auto count = std::min(scratch.size(), size_t(length_));
    size_t checked = 0;
    while (checked < count) {
      const auto result = read(scratch.data(), count - checked, false);
      if (result.status != KIRINO_OK)
        return result.status;
      checked += result.count;
    }
    return seek(0, KIRINO_SEEK_SET).status;
  }

  KirinoSource callbacks() {
    return {this,
            [](void *context) { return static_cast<ByteInput *>(context)->info(); },
            [](void *context, uint8_t *destination, size_t size) {
              return static_cast<ByteInput *>(context)->read(destination, size);
            },
            [](void *context, int64_t offset, KirinoSeekWhence whence) {
              return static_cast<ByteInput *>(context)->seek(offset, whence);
            },
            [](void *context) { static_cast<ByteInput *>(context)->stop(ReadFailure::deadline); },
            [](void *) {},
            [](void *) {}};
  }

  void stop(ReadFailure failure) {
    std::shared_ptr<ByteRequest> request;
    {
      std::lock_guard lock(mutex_);
      if (failure_ == ReadFailure::none)
        failure_ = failure;
      request = pending_;
    }
    if (request) {
      std::lock_guard lock(request->mutex);
      request->completed = true;
      request->ready.notify_one();
    }
  }

  NSError *error(KirinoStatus status) {
    std::lock_guard lock(mutex_);
    if (status == KIRINO_OK)
      status = read_status();
    if (status == KIRINO_LIMIT || status == KIRINO_CANCELLED || status == KIRINO_IO_ERROR) {
      switch (failure_) {
      case ReadFailure::cancelled:
        return media_error(MEErrorInternalFailure, @"cancelled");
      case ReadFailure::deadline:
        return media_error(MEErrorInternalFailure, @"timeout");
      case ReadFailure::early_eof:
        return media_error(MEErrorInternalFailure, @"early-eof", underlying_);
      case ReadFailure::invalid_read:
        return media_error(MEErrorInternalFailure, @"invalid-read");
      case ReadFailure::io: {
        const bool denied = [underlying_.domain isEqualToString:MediaExtensionErrorDomain] &&
                            underlying_.code == MEErrorPermissionDenied;
        return media_error(denied ? MEErrorPermissionDenied : MEErrorInternalFailure, @"io-error",
                           underlying_);
      }
      case ReadFailure::busy:
        return media_error(MEErrorInternalFailure, @"read-pending");
      case ReadFailure::capacity:
        return media_error(MEErrorInternalFailure, @"read-limit");
      case ReadFailure::none:
        break;
      }
    }
    switch (status) {
    case KIRINO_OK:
      return nil;
    case KIRINO_UNSUPPORTED:
      return media_error(MEErrorUnsupportedFeature, @"unsupported");
    case KIRINO_INVALID_DATA:
      return media_error(MEErrorParsingFailure, @"invalid-data");
    case KIRINO_SOURCE_CHANGED:
      return media_error(MEErrorParsingFailure, @"source-changed");
    case KIRINO_NO_MEMORY:
      return media_error(MEErrorAllocationFailure, @"allocation-failure");
    case KIRINO_END:
      return media_error(MEErrorEndOfStream, @"end-of-stream");
    case KIRINO_CANCELLED:
      return media_error(MEErrorInternalFailure, @"cancelled");
    case KIRINO_LIMIT:
      return media_error(MEErrorInternalFailure, @"limit");
    case KIRINO_IO_ERROR:
      return media_error(MEErrorInternalFailure, @"io-error");
    case KIRINO_AGAIN:
      return media_error(MEErrorInternalFailure, @"incomplete-read");
    }
  }

private:
  KirinoSourceInfo info() const {
    // The acquisition validates the remote length before and after demux.
    return {true, true, true, uint64_t(length_)};
  }

  KirinoSeekResult seek(int64_t offset, KirinoSeekWhence whence) {
    std::lock_guard lock(mutex_);
    if (const auto status = read_status(); status != KIRINO_OK)
      return {status, -1};
    int64_t base = 0, target;
    switch (whence) {
    case KIRINO_SEEK_SET:
      break;
    case KIRINO_SEEK_CUR:
      base = position_;
      break;
    case KIRINO_SEEK_END:
      base = length_;
      break;
    default:
      return {KIRINO_INVALID_DATA, -1};
    }
    if (__builtin_add_overflow(base, offset, &target) || target < 0 || target > length_)
      return {KIRINO_INVALID_DATA, -1};
    position_ = target;
    return {KIRINO_OK, position_};
  }

  KirinoStatus read_status() const {
    if (slot_->cancelled())
      return KIRINO_CANCELLED;
    switch (failure_) {
    case ReadFailure::none:
      return KIRINO_OK;
    case ReadFailure::cancelled:
      return KIRINO_CANCELLED;
    case ReadFailure::deadline:
      return KIRINO_LIMIT;
    case ReadFailure::early_eof:
    case ReadFailure::busy:
    case ReadFailure::capacity:
      return KIRINO_LIMIT;
    case ReadFailure::invalid_read:
    case ReadFailure::io:
      return KIRINO_IO_ERROR;
    }
  }

  KirinoReadResult read(uint8_t *destination, size_t size, bool read_ahead = true) {
    const auto offset = uint64_t(position_);
    const auto requested =
        std::min({size, size_t(length_ - position_), budget_.byte_limit - budget_.forwarded_bytes});
    std::shared_ptr<ByteRequest> request;
    size_t physical_request;
    {
      std::lock_guard lock(mutex_);
      if (failure_ == ReadFailure::none && Clock::now() >= budget_.deadline)
        failure_ = ReadFailure::deadline;
      if (const auto status = read_status(); status != KIRINO_OK)
        return {status, 0, offset};
      if (position_ == length_)
        return {KIRINO_END, 0, offset};
      if (!destination || !size)
        return {KIRINO_INVALID_DATA, 0, offset};
      if (!requested)
        return {KIRINO_LIMIT, 0, offset};
      if (offset >= cached_offset_ && offset - cached_offset_ < cached_.length)
        return copy_cached(destination, requested, offset);
      const auto preferred = read_ahead && budget_.read_requests ? read_ahead_bytes : requested;
      physical_request = std::min({preferred, read_ahead_bytes, size_t(length_ - position_),
                                   budget_.byte_limit - budget_.physical_bytes});
      if (!physical_request || budget_.read_requests == max_read_requests)
        return {KIRINO_LIMIT, 0, offset};
      try {
        request = std::make_shared<ByteRequest>(budget_.deadline);
      } catch (const std::bad_alloc &) {
        return {KIRINO_NO_MEMORY, 0, offset};
      }
      switch (slot_->start(request)) {
      case ReadSlot::Admission::cancelled:
        return {KIRINO_CANCELLED, 0, offset};
      case ReadSlot::Admission::busy:
        failure_ = ReadFailure::busy;
        return {KIRINO_LIMIT, 0, offset};
      case ReadSlot::Admission::limit:
        failure_ = ReadFailure::capacity;
        return {KIRINO_LIMIT, 0, offset};
      case ReadSlot::Admission::ready:
        break;
      }
      ++budget_.read_requests;
      pending_ = request;
    }

    auto slot = slot_;
    @autoreleasepool {
      [source_ readDataOfLength:physical_request
                     fromOffset:position_
              completionHandler:^(NSData *data, NSError *error) {
                slot->finish(request, physical_request, data, error);
              }];
    }

    NSData *data;
    NSError *error;
    ReadFailure failure;
    {
      std::unique_lock lock(request->mutex);
      if (!request->ready.wait_until(lock, budget_.deadline, [&] { return request->completed; })) {
        request->failure = ReadFailure::deadline;
        request->completed = true;
      }
      data = request->data;
      error = request->error;
      failure = request->failure;
      request->data = nil;
      request->error = nil;
    }
    {
      std::lock_guard lock(mutex_);
      pending_.reset();
      if (failure_ == ReadFailure::none) {
        failure_ = failure;
        underlying_ = error;
      }
      if (const auto status = read_status(); status != KIRINO_OK)
        return {status, 0, offset};
    }

    budget_.physical_bytes += data.length;
    if (!witness_.compare(offset, data))
      return {KIRINO_SOURCE_CHANGED, 0, offset};
    cached_ = data;
    cached_offset_ = offset;
    return copy_cached(destination, requested, offset);
  }

  KirinoReadResult copy_cached(uint8_t *destination, size_t requested, uint64_t offset) {
    const auto start = size_t(offset - cached_offset_);
    const auto count = std::min(requested, cached_.length - start);
    std::memcpy(destination, static_cast<const uint8_t *>(cached_.bytes) + start, count);
    position_ += static_cast<int64_t>(count);
    budget_.forwarded_bytes += count;
    return {KIRINO_OK, count, offset};
  }

  MEByteSource *const source_;
  const int64_t length_;
  const std::shared_ptr<ReadSlot> slot_;
  ReadBudget &budget_;
  SourceWitness &witness_;
  int64_t position_ = 0;
  NSData *cached_ = nil;
  uint64_t cached_offset_ = 0;
  std::mutex mutex_;
  std::shared_ptr<ByteRequest> pending_;
  ReadFailure failure_ = ReadFailure::none;
  NSError *underlying_ = nil;
};

class WindowReservation {
public:
  WindowReservation() : held_(reserve(process_windows, max_process_windows)) {}

  ~WindowReservation() {
    if (held_)
      --process_windows;
  }

  bool held() const { return held_; }

  WindowReservation(const WindowReservation &) = delete;
  WindowReservation &operator=(const WindowReservation &) = delete;

private:
  const bool held_;
};

struct ReservedWindow {
  WindowReservation reservation;
  RecordingWindow window;
};

class ProcessWindowCache {
  using Window = std::shared_ptr<const RecordingWindow>;

public:
  void insert(const void *owner, const Window &window) {
    std::lock_guard lock(mutex_);
    windows_.push_back({owner, window});
  }

  void touch(const Window &window, bool delivered_video_buffer) {
    std::lock_guard lock(mutex_);
    const auto found = std::ranges::find(windows_, window, &Entry::window);
    if (found == windows_.end())
      return;
    if (delivered_video_buffer) {
      for (auto &entry : windows_)
        if (entry.owner == found->owner)
          entry.delivered_video_buffer = false;
      found->delivered_video_buffer = true;
    }
    std::rotate(found, std::next(found), windows_.end());
  }

  bool evict_unused(const void *owner = nullptr) {
    Window evicted;
    {
      std::lock_guard lock(mutex_);
      const auto unused = [&](const Entry &entry) {
        return (!owner || entry.owner == owner) && entry.window.use_count() == 1;
      };
      auto oldest = std::ranges::find_if(windows_, [&](const Entry &entry) {
        return unused(entry) && !entry.delivered_video_buffer;
      });
      if (oldest == windows_.end())
        oldest = std::ranges::find_if(windows_, unused);
      if (oldest == windows_.end())
        return false;
      evicted = std::move(oldest->window);
      windows_.erase(oldest);
    }
    return true;
  }

  void remove(const void *owner) {
    std::lock_guard lock(mutex_);
    std::erase_if(windows_, [&](const Entry &entry) { return entry.owner == owner; });
  }

private:
  struct Entry {
    const void *owner;
    Window window;
    bool delivered_video_buffer = false;
  };

  std::mutex mutex_;
  std::vector<Entry> windows_;
};

ProcessWindowCache window_cache;

void add_anchor(std::vector<RecordingAnchor> &anchors, const Sample &sample) {
  const auto offset = uint64_t(sample.source_offset);
  const auto where = std::ranges::lower_bound(anchors, offset, {}, &RecordingAnchor::offset);
  if ((where != anchors.end() &&
       (where->offset == offset || CMTimeCompare(sample.decode, where->decode) >= 0)) ||
      (where != anchors.begin() && CMTimeCompare(sample.decode, std::prev(where)->decode) <= 0))
    return;
  if (anchors.size() == max_track_anchors) {
    // Retain both extremes and every other interior point.
    for (size_t i = 1; i < max_track_anchors / 2; ++i)
      anchors[i] = anchors[2 * i];
    anchors[max_track_anchors / 2] = anchors.back();
    anchors.resize(max_track_anchors / 2 + 1);
  }
  anchors.insert(std::ranges::lower_bound(anchors, offset, {}, &RecordingAnchor::offset),
                 {offset, sample.decode});
}

bool contradicts_anchor(std::span<const RecordingAnchor> anchors, const Sample &sample) {
  if (sample.source_offset < 0)
    return false;
  const auto offset = uint64_t(sample.source_offset);
  const auto before = std::ranges::lower_bound(anchors, offset, {}, &RecordingAnchor::offset);
  const auto after = std::ranges::upper_bound(anchors, offset, {}, &RecordingAnchor::offset);
  return (before != anchors.begin() &&
          CMTimeCompare(sample.decode, std::prev(before)->decode) < 0) ||
         (after != anchors.end() && CMTimeCompare(sample.decode, after->decode) > 0);
}

bool conflicting_video(const Recording &a, const Recording &b) {
  const auto x = a.track(TrackKind::video).samples();
  const auto y = b.track(TrackKind::video).samples();
  for (const auto &sample : x) {
    if (sample.source_offset < 0)
      continue;
    const auto first = std::ranges::lower_bound(
        y, sample.decode, [](CMTime left, CMTime right) { return CMTimeCompare(left, right) < 0; },
        &Sample::decode);
    for (auto it = first; it != y.end() && CMTimeCompare(sample.decode, it->decode) == 0; ++it)
      if (sample.source_offset == it->source_offset && sample.source_end == it->source_end &&
          CMTimeCompare(sample.presentation, it->presentation) == 0 &&
          !std::ranges::equal(sample.bytes(), it->bytes()))
        return true;
  }
  return false;
}

bool same_first_samples(const Recording &head, const Recording &replay) {
  for (auto kind : {TrackKind::video, TrackKind::audio}) {
    const auto &a = head.track(kind), &b = replay.track(kind);
    const auto &p = a.samples().front(), &q = b.samples().front();
    if (CMTimeCompare(p.presentation, q.presentation) != 0 ||
        CMTimeCompare(p.decode, q.decode) != 0 ||
        !CMFormatDescriptionEqual(a.format(), b.format()) ||
        !std::ranges::equal(p.bytes(), q.bytes()))
      return false;
  }
  return true;
}
} // namespace

struct ReadOperation::State {
  const RecordingFormats formats;

  State(MEByteSource *input, int64_t file_length, RecordingFormats formats)
      : formats(formats), source(input), length(file_length) {
    windows.reserve(max_recording_windows);
    for (auto &track : anchors)
      track.reserve(max_track_anchors);
  }

  ~State() { window_cache.remove(this); }

  MEByteSource *const source;
  const int64_t length;
  const std::shared_ptr<ReadSlot> slot = std::make_shared<ReadSlot>();
  dispatch_queue_t worker =
      dispatch_queue_create("io.github.ci7lus.libkirino.media-reader", DISPATCH_QUEUE_SERIAL);
  bool head_finished = false;
  bool ts_pid_changed = false;
  bool ts_time_seek_limited = false;
  WindowLoad prepared{};
  NSError *invalid = nil;
  std::vector<std::weak_ptr<const RecordingWindow>> windows;
  std::array<std::vector<RecordingAnchor>, 2> anchors;
  std::vector<AudioMixCheckpoint> mix_checkpoints;
  size_t next_mix_checkpoint = 0;
  SourceWitness witness;
  std::atomic_size_t pending_operations = 0;
};

ReadOperation::ReadOperation(State &state, ReadBudget &budget, NSError *admission_error)
    : state_(state), budget_(budget), admission_error_(admission_error) {}

NSError *ReadOperation::error() const {
  if (admission_error_)
    return admission_error_;
  if (state_.slot->cancelled())
    return media_error(MEErrorInternalFailure, @"cancelled");
  if (!state_.invalid && state_.source.fileLength != state_.length)
    state_.invalid = media_error(MEErrorParsingFailure, @"source-changed");
  if (state_.invalid)
    return state_.invalid;
  if (Clock::now() >= budget_.deadline)
    return media_error(MEErrorInternalFailure, @"timeout");
  return nil;
}

void ReadOperation::invalidate() {
  state_.invalid = media_error(MEErrorParsingFailure, @"source-changed");
  window_cache.remove(&state_);
  state_.windows.clear();
}

std::span<const std::weak_ptr<const RecordingWindow>> ReadOperation::windows() const {
  return state_.windows;
}

void ReadOperation::touch(const std::shared_ptr<const RecordingWindow> &window,
                          bool delivered_video_buffer) {
  window_cache.touch(window, delivered_video_buffer);
}

std::span<const RecordingAnchor> ReadOperation::anchors(TrackKind kind) const {
  return state_.anchors[static_cast<size_t>(kind)];
}

bool ReadOperation::prefer_ts_byte_seek() const {
  return state_.ts_pid_changed || state_.ts_time_seek_limited;
}

size_t ReadOperation::bytes_read() const {
  return std::max(budget_.physical_bytes, budget_.forwarded_bytes);
}

size_t ReadOperation::remaining_read_bytes() const { return budget_.byte_limit - bytes_read(); }

void ReadOperation::extend_read_budget() { budget_.byte_limit = max_extended_read_bytes; }

WindowLoad ReadOperation::head() {
  if (auto failure = error())
    return {nullptr, failure};
  if (!state_.head_finished) {
    state_.prepared = acquire({}, true);
    NSString *reason =
        state_.prepared.error.userInfo[@"io.github.ci7lus.libkirino.media-reader.reason"];
    state_.head_finished = ![reason isEqualToString:@"window-limit"] &&
                           ![reason isEqualToString:@"read-limit"] &&
                           ![reason isEqualToString:@"read-pending"];
  }
  return state_.prepared;
}

WindowLoad ReadOperation::load(WindowRequest request) {
  const auto first = head();
  if (!first.window)
    return first;
  if (!request.byte_offset && !request.presentation_time && !request.read_through_end &&
      !request.target)
    return first;
  request.identity = first.window->identity;
  if (request.identity->outer == KIRINO_OUTER_TLV && request.target &&
      request.target->stop_at_pcm_target) {
    // A PCM span can need a bookmark replay and a second window of multiplexed data.
    extend_read_budget();
  }
  return acquire(request, false);
}

void ReadOperation::prefetch(WindowRequest request) {
  struct RestoreDeadline {
    ReadBudget &budget;
    Clock::time_point deadline;

    ~RestoreDeadline() { budget.deadline = deadline; }
  } restore{budget_, budget_.deadline};

  budget_.deadline = std::min(budget_.deadline, Clock::now() + std::chrono::milliseconds(2500));
  (void)load(std::move(request));
}

WindowLoad ReadOperation::acquire(WindowRequest request, bool is_head) try {
  if (auto failure = error())
    return {nullptr, failure};
  const auto discard_expired = [&] {
    std::erase_if(state_.windows, [](const auto &window) { return window.expired(); });
  };
  discard_expired();
  if (state_.windows.size() == max_recording_windows) {
    window_cache.evict_unused(&state_);
    discard_expired();
    if (state_.windows.size() == max_recording_windows)
      return {nullptr, media_error(MEErrorInternalFailure, @"window-limit")};
  }
  auto reserved = std::make_shared<ReservedWindow>();
  for (size_t i = 0;
       !reserved->reservation.held() && i < max_process_windows && window_cache.evict_unused(); ++i)
    reserved = std::make_shared<ReservedWindow>();
  if (!reserved->reservation.held())
    return {nullptr, media_error(MEErrorInternalFailure, @"window-limit")};

  ByteInput input(state_.source, state_.length, state_.slot, budget_, state_.witness);
  if (!input.unchanged()) {
    invalidate();
    return {nullptr, error()};
  }
  request.mix_checkpoints = state_.mix_checkpoints;
  request.formats = state_.formats;
  WindowResult result{KIRINO_OK, {}, {}};
  if (request.byte_offset && request.identity && request.identity->mmt_timeline_origin_us)
    result.status = input.verify_prefix();
  if (result.status == KIRINO_OK)
    result = open_recording_window(input.callbacks(), request);
  if (!input.unchanged() || result.status == KIRINO_SOURCE_CHANGED) {
    invalidate();
    return {nullptr, error()};
  }
  if (auto failure = error())
    return {nullptr, failure};
  if (auto failure = input.error(result.status)) {
    if (request.presentation_time && result.status == KIRINO_LIMIT)
      state_.ts_time_seek_limited = true;
    return {nullptr, failure};
  }
  for (const auto &weak : state_.windows)
    if (auto existing = weak.lock();
        existing && conflicting_video(*existing->recording, *result.recording)) {
      invalidate();
      return {nullptr, error()};
    }
  if (state_.ts_pid_changed || result.ts_pid_changed) {
    for (auto kind : {TrackKind::video, TrackKind::audio}) {
      const auto samples = result.recording->track(kind).samples();
      const auto &known = state_.anchors[static_cast<size_t>(kind)];
      if (std::ranges::any_of(
              samples, [&](const auto &sample) { return contradicts_anchor(known, sample); }))
        return {nullptr, media_error(MEErrorUnsupportedFeature, @"unmapped-timestamp")};
    }
  }
  auto &checkpoints = state_.mix_checkpoints;
  for (const auto &point : result.recording->mix_checkpoints()) {
    const auto old = std::ranges::find(checkpoints, point.key, &AudioMixCheckpoint::key);
    if (old != checkpoints.end()) {
      const auto &mix = old->mix;
      if (mix.surround_origin != point.mix.surround_origin ||
          mix.surround_unapplied != point.mix.surround_unapplied ||
          !std::ranges::equal(mix.surround_index, point.mix.surround_index) ||
          !std::ranges::equal(mix.surround_gain, point.mix.surround_gain)) {
        invalidate();
        return {nullptr, error()};
      }
    } else if (checkpoints.size() < max_mix_checkpoints) {
      if (checkpoints.empty())
        checkpoints.reserve(max_mix_checkpoints);
      checkpoints.push_back(point);
    } else {
      checkpoints[state_.next_mix_checkpoint] = point;
      state_.next_mix_checkpoint = (state_.next_mix_checkpoint + 1) % max_mix_checkpoints;
    }
  }
  for (auto kind : {TrackKind::video, TrackKind::audio}) {
    const auto samples = result.recording->track(kind).samples();
    auto &anchors = state_.anchors[static_cast<size_t>(kind)];
    const auto has_offset = [](const Sample &sample) { return sample.source_offset >= 0; };
    const auto first = std::ranges::find_if(samples, has_offset);
    if (first != samples.end()) {
      add_anchor(anchors, *first);
      const auto last = std::find_if(samples.rbegin(), samples.rend(), has_offset);
      add_anchor(anchors, *last);
    }
  }
  state_.ts_pid_changed |= result.ts_pid_changed;
  const bool starts_at_head =
      request.byte_offset && result.physical_start == 0 && state_.prepared.window &&
      same_first_samples(*state_.prepared.window->recording, *result.recording);
  request.identity.reset();
  request.mix_checkpoints = {};
  reserved->window = {std::move(result.recording),
                      std::move(result.identity),
                      result.physical_start,
                      is_head || starts_at_head ||
                          (!request.presentation_time && !request.byte_offset),
                      result.confirmed_end,
                      std::move(request)};
  auto window = std::shared_ptr<const RecordingWindow>(reserved, &reserved->window);
  state_.windows.push_back(window);
  window_cache.insert(&state_, window);
  return {std::move(window), nil};
} catch (const std::bad_alloc &) {

  return {nullptr, media_error(MEErrorAllocationFailure, @"allocation-failure")};
}

ReaderSession::ReaderSession(MEByteSource *source, int64_t length, RecordingFormats formats)
    : state_(std::make_shared<ReadOperation::State>(source, length, formats)) {}

ReaderSession::~ReaderSession() { state_->slot->cancel(); }

void ReaderSession::perform(void (^work)(ReadOperation &)) {
  auto state = state_;
  const bool local = reserve(state->pending_operations, max_recording_operations);
  if (!local || !reserve(process_operations, max_process_operations)) {
    if (local)
      --state->pending_operations;
    ReadBudget budget;
    ReadOperation operation(*state, budget,
                            media_error(MEErrorInternalFailure, @"operation-limit"));
    work(operation);
    return;
  }
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  dispatch_async(state->worker, ^{
    @autoreleasepool {
      ReadBudget budget{deadline};
      ReadOperation operation(*state, budget);
      work(operation);
      --state->pending_operations;
      --process_operations;
    }
  });
}

void deliver(dispatch_block_t completion) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      completion();
    }
  });
}
} // namespace kirino::media_reader

using namespace kirino::media_reader;

@interface KirinoFormatReader : NSObject <MEFormatReader>
- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session;
@end

@implementation KirinoFormatReader {
  std::shared_ptr<ReaderSession> _session;
}

- (instancetype)initWithSession:(std::shared_ptr<ReaderSession>)session {
  if ((self = [super init]))
    _session = std::move(session);
  return self;
}

- (void)loadFileInfoWithCompletionHandler:(void (^)(MEFileInfo *, NSError *))completion {
  _session->perform(^(ReadOperation &operation) {
    auto result = operation.head();
    MEFileInfo *info = nil;
    if (result.window) {
      const auto duration = confirmed_file_duration(operation, result.window);
      result.error = operation.error();
      if (!result.error) {
        info = [MEFileInfo new];
        info.duration = duration;
      }
    }
    deliver(^{
      completion(info, result.error);
    });
  });
}

- (void)loadTrackReadersWithCompletionHandler:(void (^)(NSArray<id<METrackReader>> *,
                                                        NSError *))completion {
  std::weak_ptr<ReaderSession> session = _session;
  _session->perform(^(ReadOperation &operation) {
    auto result = operation.head();
    deliver(^{
      auto owner = session.lock();
      if (result.error)
        completion(nil, result.error);
      else if (owner)
        completion(track_readers(std::move(owner), result.window), nil);
      else
        completion(nil, media_error(MEErrorInternalFailure, @"cancelled"));
    });
  });
}

- (void)loadMetadataWithCompletionHandler:(void (^)(NSArray<AVMetadataItem *> *,
                                                    NSError *))completion {
  completion(@[], nil);
}

@end

id<MEFormatReader> KirinoCreateMediaReader(MEByteSource *source, KirinoMediaReaderFormat format,
                                           NSError **error) {
  const auto length = source.fileLength;
  if (!source || length <= 0) {
    if (error)
      *error = !source || length < 0 ? media_error(MEErrorInvalidParameter, @"invalid-source")
                                     : media_error(MEErrorUnsupportedFeature, @"unknown-length");
    return nil;
  }
  RecordingFormats formats;
  switch (format) {
  case KirinoMediaReaderFormatAutomatic:
    formats = RecordingFormats::all;
    break;
  case KirinoMediaReaderFormatTransportStream:
    formats = RecordingFormats::transport;
    break;
  case KirinoMediaReaderFormatMMT:
    formats = RecordingFormats::mmts;
    break;
  default:
    if (error)
      *error = media_error(MEErrorInvalidParameter, @"format");
    return nil;
  }
  try {
    return [[KirinoFormatReader alloc]
        initWithSession:std::make_shared<ReaderSession>(source, length, formats)];
  } catch (const std::bad_alloc &) {
    if (error)
      *error = media_error(MEErrorAllocationFailure, @"allocation-failure");
    return nil;
  }
}

#ifndef KIRINO_READER_LIBRARY
@implementation KirinoFormatReaderExtension

- (id<MEFormatReader>)formatReaderWithByteSource:(MEByteSource *)source
                                         options:(MEFormatReaderInstantiationOptions *)options
                                           error:(NSError **)error {
  return KirinoCreateMediaReader(source, KirinoMediaReaderFormatAutomatic, error);
}

@end
#endif
