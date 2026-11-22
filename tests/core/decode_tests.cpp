// SPDX-License-Identifier: MPL-2.0
#include "../../apple/Sources/KirinoAppleBridge/codec_recovery.hpp"
#include "api/status_boundary.hpp"
#include "decode/decoder_internal.hpp"
#include "decode/video_budget.hpp"
#include "ts_fixture.hpp"
#include <functional>
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <map>
#include <memory>
#include <semaphore>
#include <thread>
#include <utility>
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;

struct Result {
  size_t video = 0, samples = 0;
  int channels = 0;
  KirinoAudioLayout layout = KIRINO_LAYOUT_UNKNOWN;
  bool hardware = false;
  std::vector<Frame> retained;
  std::vector<std::array<uint64_t, 2>> hashes;
};

static fixture::Bytes load(const std::string &name) {
  std::ifstream f(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name + ".ts",
                  std::ios::binary);
  CHECK(f.good());
  return {std::istreambuf_iterator<char>(f), {}};
}

static void receive(KirinoDecoder *d, Result &result) {
  for (;;) {
    KirinoFrame *raw = nullptr;
    auto status = kirino_decoder_receive(d, &raw);
    if (status == KIRINO_AGAIN || status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    CHECK(raw);
    Frame frame(raw, kirino_frame_release);
    auto *v = kirino_frame_view(raw);
    CHECK(v);
    CHECK(v->pts.valid);
    CHECK(v->duration.valid);
    CHECK(v->source_pts.valid);
    CHECK_EQ(v->source_pts.epoch, v->epoch);
    CHECK_GT(v->duration.value, 0);
    CHECK_GT(v->format_id, 0);
    CHECK_EQ(v->epoch, 0);
    if (v->kind == KIRINO_MEDIA_VIDEO) {
      ++result.video;
      result.hardware |= v->hardware;
      CHECK_EQ(v->width, 320);
      CHECK_EQ(v->height, 240);
      if (v->hardware) {
        CHECK_EQ(v->plane_count, 0);
        CHECK_EQ(v->pixel_format, KIRINO_PIXEL_HARDWARE);
      } else {
        CHECK_GT(v->plane_count, 0);
        CHECK(v->planes[0].data);
        CHECK_GT(v->planes[0].size, 0);
      }
    } else {
      result.samples += v->sample_count;
      result.channels = v->channels;
      result.layout = v->audio_layout;
      CHECK_EQ(v->sample_rate, 48000);
      CHECK_EQ(v->sample_format, KIRINO_SAMPLE_F32);
      CHECK(v->planar);
      CHECK_EQ(v->plane_count, size_t(v->channels));
    }
    if (std::none_of(result.retained.begin(), result.retained.end(), [&](const Frame &held) {
          return kirino_frame_view(held.get())->kind == v->kind;
        }))
      result.retained.push_back(std::move(frame));
  }
}

static Result decode(fixture::Bytes input, KirinoDecodeConfig config = {}) {
  fixture::MemorySource memory(std::move(input));
  auto source = memory.source();
  KirinoDemux *raw_demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw_demux), KIRINO_OK);
  Demux demux(raw_demux, kirino_demux_destroy);
  KirinoCatalog *raw_catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw_demux, &raw_catalog), KIRINO_OK);
  Catalog catalog(raw_catalog, kirino_catalog_release);
  auto *view = kirino_catalog_view(raw_catalog);
  std::map<uint64_t, Decoder> decoders;
  for (size_t n = 0; n < view->track_count; ++n) {
    const auto &track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_VIDEO && track.kind != KIRINO_MEDIA_AUDIO)
      continue;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&track, &config, &decoder, nullptr), KIRINO_OK);
    CHECK(decoder);
    decoders.emplace(track.id.value, Decoder(decoder, kirino_decoder_destroy));
  }
  Result result;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(raw_demux, &raw);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(raw, kirino_packet_release);
    auto found = decoders.find(kirino_packet_view(raw)->track.value);
    if (found == decoders.end())
      continue;
    for (;;) {
      status = kirino_decoder_send(found->second.get(), raw);
      if (status != KIRINO_AGAIN)
        break;
      receive(found->second.get(), result);
    }
    CHECK_EQ(status, KIRINO_OK);
    packet.reset();
    receive(found->second.get(), result);
  }
  for (auto &[id, d] : decoders) {
    (void)id;
    auto status = kirino_decoder_drain(d.get());
    while (status == KIRINO_AGAIN) {
      receive(d.get(), result);
      status = kirino_decoder_drain(d.get());
    }
    CHECK(status == KIRINO_OK || status == KIRINO_END);
    receive(d.get(), result);
    KirinoFrame *f = nullptr;
    CHECK_EQ(kirino_decoder_receive(d.get(), &f), KIRINO_END);
  }
  decoders.clear();
  catalog.reset();
  demux.reset();
  for (auto &frame : result.retained) {
    auto *v = kirino_frame_view(frame.get());
    if (!v->hardware && v->plane_count) {
      volatile auto byte = v->planes[0].data[0];
      (void)byte;
    }
  }
  return result;
}

void audio_gap_and_damage();
void truncated_pce_recovers_audio();
void audio_format_and_epoch();
void unknown_layout_and_colour();
void dual_mono_selection(const std::string &);
void stale_token_epoch();
void unknown_time_after_damage();

static void finite_decode() {
  auto m = decode(load("mpeg2-mono"));
  CHECK_EQ(m.video, 30);
  CHECK_EQ(m.samples, 49152);
  CHECK_EQ(m.channels, 1);
  CHECK_EQ(m.layout, KIRINO_LAYOUT_MONO);
  auto s = decode(load("avc-stereo"));
  CHECK_EQ(s.video, 25);
  CHECK_EQ(s.samples, 49152);
  CHECK_EQ(s.layout, KIRINO_LAYOUT_STEREO);
  auto surround = decode(load("mpeg2-surround"));
  CHECK_EQ(surround.channels, 6);
  CHECK(surround.layout == KIRINO_LAYOUT_5_1_BACK || surround.layout == KIRINO_LAYOUT_5_1_SIDE);
}

struct VideoRecoveryOutput {
  size_t errors = 0;
  std::vector<int64_t> pts;
  KirinoDecodeFailure storage_failure{};
};

static void damaged_h264_preserves_references() {
  fixture::MemorySource memory(load("avc-stereo"));
  auto source = memory.source();
  KirinoDemux *raw_demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw_demux), KIRINO_OK);
  Demux demux(raw_demux, kirino_demux_destroy);
  KirinoCatalog *raw_catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw_demux, &raw_catalog), KIRINO_OK);
  Catalog catalog(raw_catalog, kirino_catalog_release);
  auto *catalog_view = kirino_catalog_view(raw_catalog);
  auto *track = std::find_if(catalog_view->tracks, catalog_view->tracks + catalog_view->track_count,
                             [](const auto &t) { return t.codec == KIRINO_CODEC_H264; });
  CHECK(track != catalog_view->tracks + catalog_view->track_count);
  std::vector<Packet> packets;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(raw_demux, &raw);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(raw, kirino_packet_release);
    if (packet->view.track.value == track->id.value)
      packets.push_back(std::move(packet));
  }
  CHECK_EQ(packets.size(), 25u);
  auto run = [&](bool direct, bool damage, uint64_t epoch, KirinoDecoder *d) {
    VideoRecoveryOutput output;
    auto collect = [&] {
      for (unsigned attempt = 0;; ++attempt) {
        CHECK_LE(attempt, 256u);
        if (direct) {
          auto *raw = av_frame_alloc();
          CHECK(raw);
          std::unique_ptr<AVFrame, void (*)(AVFrame *)> frame(
              raw, [](AVFrame *f) { av_frame_free(&f); });
          auto status = avcodec_receive_frame(d->context, raw);
          if (status == AVERROR(EAGAIN) || status == AVERROR_EOF)
            break;
          if (status == AVERROR_INVALIDDATA) {
            ++output.errors;
            continue;
          }
          CHECK_EQ(status, 0);
          CHECK(!(raw->flags & AV_FRAME_FLAG_CORRUPT));
          CHECK(raw->pts != AV_NOPTS_VALUE);
          output.pts.push_back(av_rescale_q(raw->pts, d->context->pkt_timebase, {1, 90000}));
        } else {
          KirinoFrame *raw = nullptr;
          auto status = kirino_decoder_receive(d, &raw);
          Frame frame(raw, kirino_frame_release);
          if (status == KIRINO_AGAIN || status == KIRINO_END)
            break;
          if (status == KIRINO_INVALID_DATA) {
            ++output.errors;
            continue;
          }
          CHECK_EQ(status, KIRINO_OK);
          const auto &view = *kirino_frame_view(raw);
          CHECK(view.pts.valid);
          CHECK_EQ(view.epoch, epoch);
          CHECK_EQ(view.source_pts.epoch, epoch);
          output.pts.push_back(av_rescale_q(view.pts.value, {1, view.pts.timescale}, {1, 90000}));
        }
      }
    };
    for (size_t i = 0; i < packets.size(); ++i) {
      KirinoPacket packet;
      packet.native = av_packet_clone(packets[i]->native);
      CHECK(packet.native);
      packet.view = packets[i]->view;
      packet.view.epoch = epoch;
      packet.view.pts.epoch = packet.view.dts.epoch = packet.view.duration.epoch = epoch;
      if (damage && i == 10) {
        CHECK_EQ(av_packet_make_writable(packet.native), 0);
        std::fill_n(packet.native->data, packet.native->size, 0xff);
      }
      for (unsigned attempt = 0;; ++attempt) {
        CHECK_LE(attempt, 256u);
        if (direct) {
          auto status = avcodec_send_packet(d->context, packet.native);
          if (status == AVERROR(EAGAIN)) {
            collect();
            continue;
          }
          if (status == AVERROR_INVALIDDATA)
            ++output.errors;
          else
            CHECK_EQ(status, 0);
        } else {
          auto status = kirino_decoder_send(d, &packet);
          if (status == KIRINO_AGAIN) {
            collect();
            continue;
          }
          if (status == KIRINO_LIMIT) {
            output.storage_failure = kirino_decoder_failure(d);
            return output;
          }
          if (status == KIRINO_INVALID_DATA)
            ++output.errors;
          else
            CHECK_EQ(status, KIRINO_OK);
        }
        break;
      }
      collect();
    }
    CHECK_EQ(direct ? avcodec_send_packet(d->context, nullptr) : int(kirino_decoder_drain(d)), 0);
    collect();
    return output;
  };
  auto create = [&](KirinoVideoBudget *budget = nullptr) {
    KirinoDecoder *raw = nullptr;
    KirinoDecodeConfig config{};
    config.video_path = KIRINO_DECODE_SOFTWARE;
    config.video_budget = budget;
    CHECK_EQ(kirino_decoder_create(track, &config, &raw, nullptr), KIRINO_OK);
    return Decoder(raw, kirino_decoder_destroy);
  };
  auto reference = create();
  reference->context->get_buffer2 = avcodec_default_get_buffer2;
  reference->context->video_storage = nullptr;
  auto expected = run(true, true, 0, reference.get());
  CHECK_EQ(expected.errors, 1u);
  CHECK_EQ(expected.pts.size(), 24u);
  auto actual_decoder = create();

  struct AllocationGate {
    std::binary_semaphore reached{0}, resume{0};
  };

  static AllocationGate *gate = nullptr;
  static size_t additional_backings;
  additional_backings = 0;
  static decltype(actual_decoder->context->get_buffer2) actual_buffer;
  actual_buffer = actual_decoder->context->get_buffer2;
  actual_decoder->context->get_buffer2 = [](AVCodecContext *context, AVFrame *frame, int flags) {
    if (frame->opaque_ref && frame->opaque_ref->size >= sizeof(kirino::decode::PacketTime)) {
      auto &packet = *reinterpret_cast<kirino::decode::PacketTime *>(frame->opaque_ref->data);
      if (!packet.image) {
        ++additional_backings;
        if (auto *waiting = std::exchange(gate, nullptr)) {
          waiting->reached.release();
          waiting->resume.acquire();
        }
      }
    }
    return actual_buffer(context, frame, flags);
  };
  const auto gated_buffer = actual_decoder->context->get_buffer2;
  auto actual = run(false, true, 0, actual_decoder.get());
  std::cout << "damaged H264 direct=" << expected.pts.size() << " libkirino=" << actual.pts.size()
            << '\n';
  CHECK_EQ(actual.errors, expected.errors);
  CHECK_EQ(actual.pts, expected.pts);
  CHECK_EQ(actual.storage_failure.reason, KIRINO_DECODE_REASON_NONE);
  CHECK_GT(additional_backings, 0u);
  kirino_decoder_reset(actual_decoder.get(), 7);
  auto reset = run(false, false, 7, actual_decoder.get());
  CHECK_EQ(reset.errors, 0u);
  CHECK_EQ(reset.pts.size(), 25u);
  actual_decoder.reset();

  auto limits = kirino_video_default_limits();
  limits.max_images = packets.size() + 1;
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&limits, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> scope(
      budget, kirino_video_budget_release);
  auto limited = create(budget);
  limited->context->get_buffer2 = gated_buffer;
  AllocationGate pressure;
  gate = &pressure;
  VideoRecoveryOutput refused;
  std::exception_ptr error;
  std::thread decoding([&] {
    try {
      refused = run(false, true, 0, limited.get());
    } catch (...) {
      error = std::current_exception();
    }
  });
  const auto reached = pressure.reached.try_acquire_for(std::chrono::seconds(5));
  std::vector<Decoder> peers;
  try {
    if (reached) {
      for (;;) {
        KirinoVideoUsage usage{};
        kirino_video_budget_usage(budget, &usage);
        CHECK_LE(usage.images, limits.max_images);
        if (usage.images == limits.max_images)
          break;
        auto peer = create(budget);
        CHECK_EQ(kirino_decoder_send(peer.get(), packets.front().get()), KIRINO_OK);
        peers.push_back(std::move(peer));
        KirinoVideoUsage admitted{};
        kirino_video_budget_usage(budget, &admitted);
        CHECK_GT(admitted.images, usage.images);
      }
    }
  } catch (...) {
    pressure.resume.release();
    decoding.join();
    gate = nullptr;
    throw;
  }
  pressure.resume.release();
  decoding.join();
  gate = nullptr;
  if (error)
    std::rethrow_exception(error);
  CHECK(reached);
  CHECK_EQ(refused.storage_failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
  CHECK(refused.storage_failure.input_consumed);
  limited.reset();
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, peers.size());
  peers.clear();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
  auto recovered = create(budget);
  auto retry = run(false, true, 0, recovered.get());
  CHECK_EQ(retry.pts, expected.pts);
  recovered.reset();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
}

static void codec_receive_error_advances_input() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  std::vector<CodecOperation> calls;
  auto call = [&](CodecOperation op) {
    calls.push_back(op);
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_INVALID_DATA : KIRINO_OK, 1us};
  };
  CHECK_EQ(pump.advance(10, false, 1024, 5s, call).status, KIRINO_INVALID_DATA);
  CHECK_EQ(calls.size(), 1u);
  for (unsigned wait = 0; wait < 20; ++wait)
    CHECK_EQ(pump.advance({}, false, 1024, 5s, call).status, KIRINO_AGAIN);
  CHECK_EQ(calls.size(), 1u);
  auto sent = pump.advance(10, false, 1024, 5s, call);
  CHECK_EQ(sent.status, KIRINO_OK);
  CHECK_EQ(sent.event, CodecEvent::packet);
  CHECK_EQ(calls.back(), CodecOperation::send);
}

static void codec_fault_cycle_is_finite() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  size_t sends = 0, receives = 0;
  auto fault = [&](CodecOperation op) {
    if (op == CodecOperation::send)
      ++sends;
    else
      ++receives;
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_INVALID_DATA : KIRINO_AGAIN};
  };
  KirinoStatus status = KIRINO_OK;
  for (unsigned step = 0; step < 300 && status != KIRINO_LIMIT; ++step) {
    status = pump.advance(10, false, 100000, 5s, fault).status;
    CHECK(status == KIRINO_INVALID_DATA || status == KIRINO_AGAIN || status == KIRINO_LIMIT);
  }
  CHECK_EQ(status, KIRINO_LIMIT);
  CHECK_GT(sends, 0u);
  CHECK_GT(receives, 0u);
  CHECK_LE(sends + receives, 256u);
}

static void codec_active_recovery_budgets() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  auto damage = [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_AGAIN : KIRINO_INVALID_DATA, 1ms};
  };
  CodecRecovery bytes;
  CHECK_EQ(bytes.advance(10, false, 20, 5s, damage).status, KIRINO_INVALID_DATA);
  CHECK_EQ(bytes.advance(10, false, 20, 5s, damage).status, KIRINO_LIMIT);
  CodecRecovery active;
  CHECK_EQ(active.advance(10, false, 10000, 3ms, damage).status, KIRINO_INVALID_DATA);
  CHECK_EQ(active.advance(10, false, 10000, 3ms, damage).status, KIRINO_LIMIT);
}

static void codec_frame_and_packet_progress() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  auto receive_error = [](CodecOperation) { return CodecCallResult{KIRINO_INVALID_DATA}; };
  auto blocked = [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_INVALID_DATA : KIRINO_AGAIN};
  };
  CHECK_EQ(pump.advance(10, false, 30, 3ms, receive_error).status, KIRINO_INVALID_DATA);
  for (unsigned i = 0; i < 100; ++i)
    CHECK(pump.advance(10, false, 30, 3ms, blocked).status != KIRINO_LIMIT);
  auto sent = pump.advance(10, false, 30, 3ms, [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::send ? KIRINO_OK : KIRINO_AGAIN};
  });
  CHECK_EQ(sent.event, CodecEvent::packet);
  for (unsigned i = 0; i < 100; ++i)
    CHECK(pump.advance(10, false, 30, 3ms, blocked).status != KIRINO_LIMIT);
  auto frame = pump.advance(10, false, 30, 3ms, [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_OK : KIRINO_AGAIN};
  });
  if (frame.event != CodecEvent::frame)
    frame =
        pump.advance(10, false, 30, 3ms, [](CodecOperation) { return CodecCallResult{KIRINO_OK}; });
  CHECK_EQ(frame.event, CodecEvent::frame);
  auto damage = [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_AGAIN : KIRINO_INVALID_DATA, 1ms};
  };
  CHECK_EQ(pump.advance(10, false, 30, 3ms, damage).status, KIRINO_INVALID_DATA);
}

static void codec_drain_and_cancel() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  CHECK_EQ(pump.advance({}, false, 1024, 5s,
                        [](CodecOperation) { return CodecCallResult{KIRINO_INVALID_DATA}; })
               .status,
           KIRINO_INVALID_DATA);
  size_t calls = 0;
  auto cancelled = pump.advance(10, false, 1024, 5s, [&](CodecOperation) {
    ++calls;
    return CodecCallResult{KIRINO_CANCELLED};
  });
  CHECK_EQ(cancelled.status, KIRINO_CANCELLED);
  CHECK_EQ(calls, 1u);
  auto drain = pump.advance({}, true, 1024, 5s, [](CodecOperation op) {
    CHECK_EQ(op, CodecOperation::drain);
    return CodecCallResult{KIRINO_OK};
  });
  CHECK_EQ(drain.event, CodecEvent::drain);
  CHECK(pump.drain_sent);
  auto frame = pump.advance({}, true, 1024, 5s, [](CodecOperation op) {
    CHECK_EQ(op, CodecOperation::receive);
    return CodecCallResult{KIRINO_OK};
  });
  CHECK_EQ(frame.event, CodecEvent::frame);
  CHECK_EQ(
      pump.advance({}, true, 1024, 5s, [](CodecOperation) { return CodecCallResult{KIRINO_END}; })
          .event,
      CodecEvent::end);
  CHECK(pump.ended);
}

static void codec_waits_preserve_recovery_and_fatal_errors() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  auto damage = [](CodecOperation op) {
    return CodecCallResult{op == CodecOperation::receive ? KIRINO_AGAIN : KIRINO_INVALID_DATA, 1us};
  };
  CHECK_EQ(pump.advance(10, false, 100, 1ms, damage).status, KIRINO_INVALID_DATA);
  for (unsigned step = 0; step < 1000; ++step) {
    CHECK_EQ(pump.advance({}, false, 100, 1ms,
                          [](CodecOperation op) {
                            CHECK_EQ(op, CodecOperation::receive);
                            return CodecCallResult{KIRINO_AGAIN};
                          })
                 .status,
             KIRINO_AGAIN);
  }
  for (auto fatal : {KIRINO_NO_MEMORY, KIRINO_UNSUPPORTED, KIRINO_IO_ERROR})
    CHECK_EQ(pump.advance({}, false, 100, 1ms,
                          [&](CodecOperation) { return CodecCallResult{fatal, 10s}; })
                 .status,
             fatal);
  CHECK_EQ(pump.advance(10, false, 100, 1ms,
                        [](CodecOperation op) {
                          CHECK_EQ(op, CodecOperation::receive);
                          return CodecCallResult{KIRINO_OK, 1us};
                        })
               .event,
           CodecEvent::frame);
}

static void codec_drain_fault_cycle_is_finite() {
  using namespace kirino::apple;
  using namespace std::chrono_literals;
  CodecRecovery pump;
  size_t calls = 0;
  KirinoStatus status = KIRINO_OK;
  for (unsigned step = 0; step < 300 && status != KIRINO_LIMIT; ++step)
    status = pump.advance({}, true, 1024, 5s,
                          [&](CodecOperation op) {
                            ++calls;
                            return CodecCallResult{
                                op == CodecOperation::receive ? KIRINO_INVALID_DATA : KIRINO_AGAIN};
                          })
                 .status;
  CHECK_EQ(status, KIRINO_LIMIT);
  CHECK_EQ(calls, 256u);
}

static void decoder_requires_an_acquired_source_scoped_configuration() {
  KirinoTrackView track{};
  track.codec = KIRINO_CODEC_AAC;
  track.kind = KIRINO_MEDIA_AUDIO;
  track.framing = KIRINO_PAYLOAD_AAC_ADTS;
  track.time_base_num = 1;
  track.time_base_den = 90000;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &raw, nullptr), KIRINO_INVALID_DATA);
  CHECK(!raw);
  track.id = {{3}, 42};
  track.service = {{3}, 7};
  track.observation = {{3}, 1};
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &raw, nullptr), KIRINO_AGAIN);
  CHECK(!raw);
  track.configuration_revision = 1;
  track.observation.source.value = 4;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &raw, nullptr), KIRINO_INVALID_DATA);
  CHECK(!raw);
}

static void default_video_total_is_finite() {
  const auto limits = kirino_video_default_limits();
  CHECK_EQ(limits.max_image_bytes, kirino::decode::video_image_bound(7680, 4320));
  CHECK_EQ(limits.max_bytes, 16 * limits.max_image_bytes);
  KirinoVideoBudget *raw = nullptr;
  CHECK_EQ(kirino_video_budget_create(nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> budget(
      raw, kirino_video_budget_release);
  std::vector<std::unique_ptr<kirino::decode::VideoLease>> images;
  for (int n = 0; n < 16; ++n)
    images.push_back(std::make_unique<kirino::decode::VideoLease>(
        raw->state, kirino::decode::VideoStorage::image, limits.max_image_bytes, 1));
  bool refused = false;
  try {
    kirino::decode::VideoLease extra(raw->state, kirino::decode::VideoStorage::image, 1, 1);
  } catch (const kirino::api::Error &error) {
    refused = error.status == KIRINO_LIMIT;
  }
  CHECK(refused);
}

static void observe_decoded_format(KirinoDecodePath path, KirinoVideoDecodeMode mode) {
  fixture::MemorySource memory(load("avc-stereo"));
  auto source = memory.source();
  KirinoDemux *raw_demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw_demux), KIRINO_OK);
  Demux demux(raw_demux, kirino_demux_destroy);
  Decoder decoder(nullptr, kirino_decoder_destroy);
  KirinoDecodedTrackFormat format{};
  bool received = false;
  for (size_t i = 0; i < 128 && !received; ++i) {
    KirinoPacket *raw = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &raw), KIRINO_OK);
    Packet packet(raw, kirino_packet_release);
    const auto &run = *kirino_packet_run(raw);
    if (run.track.kind != KIRINO_MEDIA_VIDEO)
      continue;
    if (!decoder) {
      KirinoDecodeConfig config{};
      config.epoch = run.epoch;
      config.video_path = path;
      KirinoDecoder *handle = nullptr;
      CHECK_EQ(kirino_decoder_create(&run.track, &config, &handle, nullptr), KIRINO_OK);
      decoder.reset(handle);
      CHECK_EQ(kirino_decoder_format(decoder.get(), &format), KIRINO_AGAIN);
    }
    CHECK_EQ(kirino_decoder_send(decoder.get(), raw), KIRINO_OK);
    KirinoFrame *decoded = nullptr;
    if (const auto status = kirino_decoder_receive(decoder.get(), &decoded); status == KIRINO_AGAIN)
      continue;
    else
      CHECK_EQ(status, KIRINO_OK);
    Frame frame(decoded, kirino_frame_release);
    CHECK_EQ(kirino_decoder_format(decoder.get(), &format), KIRINO_OK);
    CHECK_EQ(format.track.value, run.track.id.value);
    CHECK_EQ(format.configuration_revision, run.track.configuration_revision);
    CHECK_EQ(format.format_id, kirino_frame_view(decoded)->format_id);
    CHECK_EQ(format.nominal_frame_rate.numerator, 25);
    CHECK_EQ(format.nominal_frame_rate.denominator, 1);
    CHECK_EQ(format.codec_metadata.evidence, KIRINO_EVIDENCE_DECODED);
    CHECK_EQ(std::string(format.codec_metadata.profile_name), std::string("High"));
    CHECK_EQ(format.codec_metadata.level_major, 1);
    CHECK_EQ(format.codec_metadata.level_minor, 3);
    CHECK_EQ(format.bit_depth, 8);
    CHECK_EQ(format.field_order, KIRINO_FIELD_PROGRESSIVE);
    CHECK_EQ(format.video_decode_mode, mode);
    received = true;
  }
  CHECK(received);
  kirino_decoder_reset(decoder.get(), format.epoch + 1);
  CHECK_EQ(kirino_decoder_format(decoder.get(), &format), KIRINO_AGAIN);
  CHECK_EQ(format.track.value, 0u);
}

static void decoded_format_is_scoped_to_a_successful_receive() {
  observe_decoded_format(KIRINO_DECODE_SOFTWARE, KIRINO_VIDEO_DECODE_SOFTWARE);
}

static void explicit_hardware() {
  observe_decoded_format(KIRINO_DECODE_REQUIRE_HARDWARE, KIRINO_VIDEO_DECODE_HARDWARE);
  KirinoDecodeConfig config{};
  config.video_path = KIRINO_DECODE_REQUIRE_HARDWARE;
  auto hw = decode(load("avc-stereo"), config);
  CHECK(hw.hardware);
  CHECK_EQ(hw.video, 25);
}

static void mpeg2_decodes_in_software() {
  KirinoDecodeConfig config{};
  config.video_path = KIRINO_DECODE_PREFER_HARDWARE;
  auto preferred = decode(load("mpeg2-mono"), config);
  CHECK(!preferred.hardware);
  CHECK_EQ(preferred.video, 30);

  fixture::MemorySource memory(load("mpeg2-mono"));
  auto source = memory.source();
  KirinoDemux *raw_demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw_demux), KIRINO_OK);
  Demux demux(raw_demux, kirino_demux_destroy);
  KirinoCatalog *raw_catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw_demux, &raw_catalog), KIRINO_OK);
  Catalog catalog(raw_catalog, kirino_catalog_release);
  auto *view = kirino_catalog_view(raw_catalog);
  auto *track = std::find_if(view->tracks, view->tracks + view->track_count,
                             [](const auto &t) { return t.codec == KIRINO_CODEC_MPEG2VIDEO; });
  CHECK(track != view->tracks + view->track_count);
  config.video_path = KIRINO_DECODE_REQUIRE_HARDWARE;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  auto status = KIRINO_OK;
  while (status == KIRINO_OK) {
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(raw_demux, &packet), KIRINO_OK);
    Packet owned(packet, kirino_packet_release);
    if (packet->view.track.value != track->id.value)
      continue;
    status = kirino_decoder_send(raw, packet);
    while (status == KIRINO_OK) {
      KirinoFrame *frame = nullptr;
      status = kirino_decoder_receive(raw, &frame);
      CHECK(!frame);
    }
    if (status == KIRINO_AGAIN)
      status = KIRINO_OK;
  }
  CHECK_EQ(status, KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino_decoder_failure(raw).reason, KIRINO_DECODE_HARDWARE_UNAVAILABLE);
}

static void byte_seek_recreates_decoder_from_packet_run() {
  fixture::MemorySource memory(load("mpeg2-mono"));
  auto source = memory.source();
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw), KIRINO_OK);
  Demux demux(raw, kirino_demux_destroy);
  const auto next_video = [&] {
    for (;;) {
      KirinoPacket *packet = nullptr;
      CHECK_EQ(kirino_demux_next(raw, &packet), KIRINO_OK);
      Packet owned(packet, kirino_packet_release);
      if (kirino_packet_view(packet)->codec == KIRINO_CODEC_MPEG2VIDEO)
        return owned;
    }
  };
  const auto open_run = [](const KirinoDemuxRunView &run) {
    KirinoDecodeConfig config{};
    config.epoch = run.epoch;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&run.track, &config, &decoder, nullptr), KIRINO_OK);
    return Decoder(decoder, kirino_decoder_destroy);
  };

  const auto first = next_video();
  const auto &old_run = *kirino_packet_run(first.get());
  auto decoder = open_run(old_run);
  CHECK_EQ(kirino_decoder_send(decoder.get(), first.get()), KIRINO_OK);
  KirinoByteSeekResult seek{};
  CHECK_EQ(kirino_demux_seek_byte(raw, 0, &seek), KIRINO_OK);
  const auto next = next_video();
  const auto &run = *kirino_packet_run(next.get());
  CHECK_EQ(run.track.id.value, old_run.track.id.value);
  CHECK(run.track.configuration_revision != old_run.track.configuration_revision);
  kirino_decoder_reset(decoder.get(), run.epoch);
  CHECK_EQ(kirino_decoder_send(decoder.get(), next.get()), KIRINO_INVALID_DATA);
  decoder = open_run(run);
  CHECK_EQ(kirino_decoder_send(decoder.get(), next.get()), KIRINO_OK);
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  int failed = 0;
  for (const auto &[name, test] : std::vector<std::pair<const char *, std::function<void()>>>{
           {"decoder_requires_an_acquired_source_scoped_configuration",
            decoder_requires_an_acquired_source_scoped_configuration},
           {"finite_decode", finite_decode},
           {"byte_seek_recreates_decoder_from_packet_run",
            byte_seek_recreates_decoder_from_packet_run},
           {"codec_receive_error_advances_input", codec_receive_error_advances_input},
           {"codec_fault_cycle_is_finite", codec_fault_cycle_is_finite},
           {"codec_active_recovery_budgets", codec_active_recovery_budgets},
           {"codec_frame_and_packet_progress", codec_frame_and_packet_progress},
           {"codec_drain_and_cancel", codec_drain_and_cancel},
           {"codec_waits_preserve_recovery_and_fatal_errors",
            codec_waits_preserve_recovery_and_fatal_errors},
           {"codec_drain_fault_cycle_is_finite", codec_drain_fault_cycle_is_finite},
           {"damaged_h264_preserves_references", damaged_h264_preserves_references},
           {"default_video_total_is_finite", default_video_total_is_finite},
           {"decoded_format_is_scoped_to_a_successful_receive",
            decoded_format_is_scoped_to_a_successful_receive},
           {"explicit_hardware", explicit_hardware},
           {"mpeg2_decodes_in_software", mpeg2_decodes_in_software},
           {"audio_gap_and_damage", audio_gap_and_damage},
           {"truncated_pce_recovers_audio", truncated_pce_recovers_audio},
           {"audio_format_and_epoch", audio_format_and_epoch},
           {"unknown_layout_and_colour", unknown_layout_and_colour},
           {"stale_token_epoch", stale_token_epoch},
           {"unknown_time_after_damage", unknown_time_after_damage},
           {"dual_mono_selection", [&] { dual_mono_selection(argv[1]); }}}) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failed;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  return failed ? 1 : 0;
}
