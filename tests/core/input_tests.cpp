// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "demux/demux_internal.hpp"
#include "kirino/demux.h"
#include "ts_fixture.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <vector>
using namespace std::chrono_literals;

namespace {
struct FakeSource {
  std::mutex mutex;
  std::condition_variable changed;
  bool entered = false, cancelled = false, completed = false, finite = false;
  bool again_first = false;
  std::atomic<int> references{1};
  std::atomic<int> calls{0};

  KirinoSource source() {
    return {this,
            [](void *c) {
              auto &self = *static_cast<FakeSource *>(c);
              return KirinoSourceInfo{self.finite, false, true, 0};
            },
            [](void *c, uint8_t *, size_t) {
              auto &self = *static_cast<FakeSource *>(c);
              std::unique_lock lock(self.mutex);
              ++self.calls;
              if (self.again_first && self.calls == 1)
                return KirinoReadResult{KIRINO_AGAIN, 0, 0};
              self.entered = true;
              self.changed.notify_all();
              if (!self.finite)
                self.changed.wait(lock, [&] { return self.cancelled; });
              self.completed = true;
              return KirinoReadResult{self.cancelled ? KIRINO_CANCELLED : KIRINO_END, 0, 0};
            },
            nullptr,
            [](void *c) {
              auto &self = *static_cast<FakeSource *>(c);
              std::lock_guard lock(self.mutex);
              self.cancelled = true;
              self.changed.notify_all();
            },
            [](void *c) { ++static_cast<FakeSource *>(c)->references; },
            [](void *c) { --static_cast<FakeSource *>(c)->references; }};
  }

  bool wait_for_read() {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, 2s, [&] { return entered; });
  }

  bool read_completed() {
    std::lock_guard lock(mutex);
    return completed;
  }
};

void cancel_wakes_read(bool again) {
  FakeSource input;
  input.again_first = again;
  auto source = input.source();
  auto result = std::async(std::launch::async, [&] {
    KirinoDemux *d = nullptr;
    auto status = kirino_demux_open(&source, nullptr, &d);
    kirino_demux_destroy(d);
    return status;
  });
  bool entered = input.wait_for_read();
  bool waiting = !input.read_completed();
  source.cancel(source.context);
  bool timely = result.wait_for(2s) == std::future_status::ready;
  auto status = result.get();
  CHECK(entered);
  CHECK(waiting);
  CHECK(timely);
  CHECK_EQ(status, KIRINO_CANCELLED);
  CHECK_EQ(input.references, 1);
  if (again)
    CHECK_GT(input.calls, 1);
}

void bounded_prepare() {
  FakeSource input;
  auto source = input.source();
  KirinoDemuxConfig config{};
  config.max_prepare_milliseconds = 100;
  auto future = std::async(std::launch::async, [&] {
    KirinoDemux *d = nullptr;
    auto s = kirino_demux_open(&source, &config, &d);
    kirino_demux_destroy(d);
    return s;
  });
  bool entered = input.wait_for_read();
  bool timely = future.wait_for(2s) == std::future_status::ready;
  if (!timely)
    source.cancel(source.context);
  auto status = future.get();
  CHECK(entered);
  CHECK(timely);
  CHECK_EQ(status, KIRINO_LIMIT);
  CHECK_EQ(input.references, 1);
}

void empty_finite_eof() {
  FakeSource input;
  input.finite = true;
  auto source = input.source();
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &demux), KIRINO_END);
  CHECK_EQ(demux, nullptr);
  CHECK_EQ(input.references, 1);
}

void error_classification_after_eof() {
  FakeSource input;
  input.finite = true;
  auto source = input.source();
  KirinoDemux demux(source, nullptr);
  demux.io.set_status(KIRINO_END);
  CHECK_EQ(demux.error(AVERROR(ENOMEM)), KIRINO_NO_MEMORY);
  CHECK_EQ(demux.error(AVERROR(EIO)), KIRINO_IO_ERROR);
  CHECK_EQ(demux.error(AVERROR_INVALIDDATA), KIRINO_INVALID_DATA);
}

struct BlockingStream {
  fixture::MemorySource memory;
  std::mutex mutex;
  std::condition_variable changed;
  bool waiting = false;

  explicit BlockingStream(fixture::Bytes bytes) : memory(std::move(bytes)) {
    memory.finite = false;
    memory.seekable = false;
  }

  KirinoSource source() {
    return {this,
            [](void *c) {
              auto base = static_cast<BlockingStream *>(c)->memory.source();
              return base.info(base.context);
            },
            [](void *c, uint8_t *out, size_t capacity) {
              auto &self = *static_cast<BlockingStream *>(c);
              if (self.memory.position < self.memory.bytes.size()) {
                auto base = self.memory.source();
                return base.read(base.context, out, capacity);
              }
              std::unique_lock lock(self.mutex);
              self.waiting = true;
              self.changed.notify_all();
              self.changed.wait(lock, [&] { return self.memory.cancelled.load(); });
              return KirinoReadResult{KIRINO_CANCELLED, 0, self.memory.position};
            },
            nullptr,
            [](void *c) {
              auto &self = *static_cast<BlockingStream *>(c);
              std::lock_guard lock(self.mutex);
              self.memory.cancelled = true;
              self.changed.notify_all();
            },
            [](void *c) { ++static_cast<BlockingStream *>(c)->memory.references; },
            [](void *c) { --static_cast<BlockingStream *>(c)->memory.references; }};
  }
};

void demux_cancel_wakes_active_read() {
  auto segment = fixture::multiplex(false);
  fixture::Bytes bytes;
  for (int n = 0; n < 4; ++n)
    bytes.insert(bytes.end(), segment.begin(), segment.end());
  BlockingStream stream(std::move(bytes));
  auto source = stream.source();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  auto future = std::async(std::launch::async, [&] {
    for (;;) {
      KirinoPacket *packet = nullptr;
      auto status = kirino_demux_next(raw, &packet);
      kirino_packet_release(packet);
      if (status != KIRINO_OK)
        return status;
    }
  });
  bool entered;
  {
    std::unique_lock lock(stream.mutex);
    entered = stream.changed.wait_for(lock, 2s, [&] { return stream.waiting; });
  }
  kirino_demux_cancel(raw);
  bool timely = future.wait_for(2s) == std::future_status::ready;
  auto status = future.get();
  CHECK(entered);
  CHECK(timely);
  CHECK_EQ(status, KIRINO_CANCELLED);
  demux.reset();
  CHECK_EQ(stream.memory.references, 1);
}

} // namespace

int main() {
  try {
    cancel_wakes_read(false);
    cancel_wakes_read(true);
    bounded_prepare();
    empty_finite_eof();
    demux_cancel_wakes_active_read();
    error_classification_after_eof();
    std::cout << "PASS input 6\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
