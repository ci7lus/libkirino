// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "demux/demux_internal.hpp"
#include "kirino/demux.h"
#include "si_fixture.hpp"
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

void classified_open_cancels_its_input() {
  FakeSource upstream;
  auto source = upstream.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  KirinoDemuxOpenInfo report{};
  auto open = std::async(std::launch::async, [&] {
    KirinoDemux *demux = nullptr;
    const auto status = kirino_demux_open_input(input, nullptr, &demux, &report);
    kirino_demux_destroy(demux);
    return status;
  });
  const auto entered = upstream.wait_for_read();
  const auto waiting = !upstream.read_completed();
  kirino_input_cancel(input);
  const auto timely = open.wait_for(2s) == std::future_status::ready;
  const auto status = open.get();
  kirino_input_release(input);
  CHECK(entered);
  CHECK(waiting);
  CHECK(timely);
  CHECK_EQ(status, KIRINO_CANCELLED);
  CHECK_EQ(report.input.end_reason, KIRINO_INPUT_END_CANCELLED);
  CHECK_EQ(upstream.references, 1);
}

void classified_open_uses_the_current_cursor() {
  auto segment = fixture::baseline();
  auto bytes = segment;
  bytes.insert(bytes.end(), segment.begin(), segment.end());
  fixture::MemorySource upstream(std::move(bytes));
  auto source = upstream.source();
  KirinoInput *raw = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw, kirino_input_release);
  CHECK_EQ(kirino_input_probe(raw), KIRINO_OK);
  auto positioned = kirino_input_source(raw);
  CHECK_EQ(positioned.seek(positioned.context, int64_t(segment.size()), KIRINO_SEEK_SET).status,
           KIRINO_OK);
  KirinoDemux *opened = nullptr;
  CHECK_EQ(kirino_demux_open_input(raw, nullptr, &opened, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(opened, kirino_demux_destroy);
  CHECK_EQ(demux->io.logical_position(), upstream.position - segment.size());
  CHECK_EQ(demux->io.physical_position(0), int64_t(segment.size()));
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

void suspended_control_wait_preserves_deadline() {
  FakeSource input;
  auto source = input.source();
  kirino::InputReader reader(source);
  reader.begin(1024, 64, 100);
  reader.suspend_deadline(true);
  auto future = std::async(std::launch::async, [&] {
    uint8_t byte;
    return reader.read(&byte, 1).status;
  });
  CHECK(input.wait_for_read());
  CHECK(future.wait_for(200ms) == std::future_status::timeout);
  CHECK_EQ(reader.status(), KIRINO_OK);
  reader.suspend_deadline(false);
  CHECK(future.wait_for(500ms) == std::future_status::ready);
  CHECK_EQ(future.get(), KIRINO_LIMIT);
  reader.end();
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

void prefix_observed_once_and_actual_seek() {
  si_test::Input bytes;
  bytes.add(0, si_test::pat());
  bytes.add(0x100, si_test::pmt());
  bytes.add(0x11, si_test::sdt());
  bytes.add(0x1fff, {});
  bytes.add(0x1fff, {});
  fixture::MemorySource memory(bytes.bytes);
  auto source = memory.source();
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, nullptr, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> owner(input, kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.identity = input->identity;
  auto analysis = si_test::analysis(&config);
  kirino::SourceIO io(source);
  KirinoInputInfo input_info{};
  kirino_input_info(input, &input_info);
  io.attach(kirino_input_source(input), analysis.get(), input_info.observed_begin);
  KirinoAnalysisProgress p{};
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &p), KIRINO_OK);
  CHECK_EQ(p.input_bytes, 0);
  std::array<uint8_t, 4096> out;
  int count = io.read(out.data(), int(out.size()));
  CHECK_EQ(count, bytes.bytes.size());
  CHECK(std::equal(bytes.bytes.begin(), bytes.bytes.end(), out.begin()));
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &p), KIRINO_OK);
  CHECK_EQ(p.input_bytes, bytes.bytes.size());
  auto first = p.observation;
  CHECK_EQ(io.seek(188, SEEK_SET), 188);
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &p), KIRINO_OK);
  CHECK_EQ(p.observation.source.value, first.source.value);
  CHECK_GT(p.observation.acquisition_epoch, first.acquisition_epoch);
  CHECK_EQ(p.input_bytes, 0);
  CHECK_GT(io.read(out.data(), int(out.size())), 0);
  auto before_size_query = p.observation.acquisition_epoch;
  CHECK_EQ(io.seek(0, AVSEEK_SIZE), bytes.bytes.size());
  CHECK_EQ(kirino_analysis_progress(analysis.get(), &p), KIRINO_OK);
  CHECK_EQ(p.observation.acquisition_epoch, before_size_query);
}

void tlv_without_mmt_has_no_backend() {
  fixture::Bytes bytes;
  for (unsigned n = 0; n < 3; ++n)
    bytes.insert(bytes.end(), {0x7f, 0xff, 0, 1, 0xff});
  fixture::MemorySource memory(std::move(bytes));
  auto source = memory.source();
  KirinoDemux demux(source, nullptr);
  CHECK_EQ(demux.initialize(), KIRINO_UNSUPPORTED);
  CHECK(!demux.format);
  CHECK(!demux.avio);
  KirinoInputInfo info{};
  kirino_demux_input_info(&demux, &info);
  CHECK_EQ(info.outer, KIRINO_OUTER_TLV);
  CHECK_EQ(kirino_demux_input_support(&info), KIRINO_DEMUX_INNER_UNSUPPORTED);
  memory.position = 0;
  KirinoDemux *raw = nullptr;
  KirinoDemuxOpenInfo failed{};
  CHECK_EQ(kirino_demux_open_with_info(&source, nullptr, &raw, &failed), KIRINO_UNSUPPORTED);
  CHECK(!raw);
  CHECK_EQ(failed.input.outer, KIRINO_OUTER_TLV);
  CHECK_EQ(failed.input.state, KIRINO_INPUT_IDENTIFIED);
}

void live_reads_continue_after_si_budget() {
  fixture::MemorySource memory(fixture::multiplex(false));
  memory.finite = false;
  memory.seekable = false;
  auto source = memory.source();
  KirinoAnalysisConfig observer_config{};
  observer_config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  observer_config.max_parsed_bytes = 128;
  auto observer = si_test::analysis(&observer_config);
  KirinoDemuxConfig config{};
  config.observer = observer.get();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  for (unsigned n = 0; n < 20; ++n) {
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
    CHECK_GT(kirino_packet_view(packet)->payload_size, 0);
    kirino_packet_release(packet);
  }
  KirinoAcquisitionSummary q{};
  CHECK_EQ(kirino_analysis_query(observer.get(), &q), KIRINO_OK);
  CHECK(!q.finished);
  CHECK(q.inventory.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
}

void public_seek_starts_acquisition() {
  fixture::MemorySource memory(fixture::multiplex(false));
  auto source = memory.source();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  KirinoAcquisitionSummary before{}, after{};
  CHECK_EQ(kirino_demux_query_analysis(raw, &before), KIRINO_OK);
  CHECK(before.observation.source.value != 0);
  // FFmpeg's finite duration probe already made physical seeks.
  CHECK_GT(before.observation.acquisition_epoch, 1);
  KirinoTime actual{};
  CHECK_EQ(kirino_demux_seek(raw, {1, 1, 0, true}, &actual), KIRINO_OK);
  CHECK_EQ(kirino_demux_query_analysis(raw, &after), KIRINO_OK);
  CHECK_EQ(after.observation.source.value, before.observation.source.value);
  CHECK_GT(after.observation.acquisition_epoch, before.observation.acquisition_epoch);
}

void size_and_seek_use_current_capabilities() {
  fixture::MemorySource memory({1, 2, 3});
  auto source = memory.source();
  kirino::SourceIO io(source);
  CHECK_EQ(io.seek(0, AVSEEK_SIZE), 3);
  memory.bytes.insert(memory.bytes.end(), {4, 5, 6});
  memory.seekable = false;
  CHECK_EQ(io.seek(0, AVSEEK_SIZE), 6);
  CHECK(!io.info().seekable);
  CHECK_EQ(io.seek(0, SEEK_SET), AVERROR(ENOSYS));
}

void changed_source_is_terminal() {
  FakeSource input;
  auto source = input.source();
  source.read = [](void *context, uint8_t *, size_t) {
    ++static_cast<FakeSource *>(context)->calls;
    return KirinoReadResult{KIRINO_SOURCE_CHANGED, 0, 0};
  };
  KirinoDemux demux(source, nullptr);
  uint8_t buffer[188];
  auto result = demux.io.read(buffer, sizeof(buffer));
  CHECK_EQ(result, AVERROR(EIO));
  CHECK_EQ(demux.error(result), KIRINO_SOURCE_CHANGED);
  CHECK_EQ(demux.io.read(buffer, sizeof(buffer)), AVERROR(EIO));
  CHECK_EQ(input.calls, 1);
}

void discontinuous_physical_positions_are_bounded_and_never_inferred() {
  fixture::MemorySource memory(fixture::Bytes(188 * 512, 0xff));
  auto source = memory.source();
  source.read = [](void *context, uint8_t *out, size_t capacity) {
    auto &input = *static_cast<fixture::MemorySource *>(context);
    auto original = input.source();
    auto result = original.read(context, out, std::min(capacity, size_t(188)));
    result.physical_offset *= 2;
    return result;
  };
  kirino::SourceIO io(source);
  std::array<uint8_t, 188> buffer{};
  for (size_t n = 0; n < 512; ++n) {
    CHECK_EQ(io.read(buffer.data(), int(buffer.size())), 188);
    CHECK_EQ(io.physical_position(int64_t(n * 188 + 50)), int64_t(n * 376 + 50));
  }
  CHECK_EQ(io.physical_position(0), -1);
  CHECK_EQ(io.physical_position(512 * 188 + 1), -1);
  CHECK(io.seek(0, AVSEEK_SIZE) < 0);
}
} // namespace

int main() {
  try {
    cancel_wakes_read(false);
    cancel_wakes_read(true);
    classified_open_cancels_its_input();
    classified_open_uses_the_current_cursor();
    bounded_prepare();
    suspended_control_wait_preserves_deadline();
    empty_finite_eof();
    demux_cancel_wakes_active_read();
    error_classification_after_eof();
    prefix_observed_once_and_actual_seek();
    tlv_without_mmt_has_no_backend();
    live_reads_continue_after_si_budget();
    public_seek_starts_acquisition();
    size_and_seek_use_current_capabilities();
    changed_source_is_terminal();
    discontinuous_physical_positions_are_bounded_and_never_inferred();
    std::cout << "PASS input 15\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
