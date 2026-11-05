// SPDX-License-Identifier: MPL-2.0
#include "hevc_fixture.hpp"
#include <unordered_set>

static size_t retained_sei_bytes(const std::vector<Frame> &frames) {
  size_t bytes = 0;
  std::unordered_set<AVBuffer *> backings;
  for (const auto &frame : frames)
    for (int i = 0; i < frame->native->nb_side_data; ++i) {
      auto *data = frame->native->side_data[i];
      if (data->type == AV_FRAME_DATA_SEI_UNREGISTERED) {
        CHECK(data->buf && data->buf->buffer);
        if (backings.insert(data->buf->buffer).second)
          bytes += data->size + 1;
      }
    }
  return bytes;
}

static void pressure(const HEVCFixture &fixture) {
  auto policy = kirino_video_default_limits();
  policy.max_images = 1;
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&policy, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> scope(
      budget, kirino_video_budget_release);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_budget = budget;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  CHECK_EQ(kirino_decoder_send(raw, fixture.packets.front().get()), KIRINO_OK);
  const auto &packet = *fixture.packets[1];
  auto pts = packet.native->pts;
  auto first = packet.native->data[0];
  CHECK_EQ(kirino_decoder_send(raw, &packet), KIRINO_AGAIN);
  auto failure = kirino_decoder_failure(raw);
  CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
  CHECK(!failure.input_consumed);
  CHECK_EQ(packet.native->pts, pts);
  CHECK_EQ(packet.native->data[0], first);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 1u);
  kirino_decoder_reset(raw, 8);
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(kirino_decoder_send(raw, &packet), KIRINO_CANCELLED);
  decoder.reset();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.workspace_bytes, 0u);

  config.max_frame_bytes = 1;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  decoder.reset(raw);
  bool refused = false;
  for (const auto &input : fixture.packets) {
    auto result = kirino_decoder_send(raw, input.get());
    if (result == KIRINO_OK) {
      KirinoFrame *frame = nullptr;
      result = kirino_decoder_receive(raw, &frame);
      CHECK(!frame);
    }
    if (result == KIRINO_LIMIT) {
      failure = kirino_decoder_failure(raw);
      CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
      CHECK(failure.input_consumed);
      refused = true;
      break;
    }
    CHECK(result == KIRINO_OK || result == KIRINO_AGAIN);
  }
  CHECK(refused);
  KirinoFrame *frame = nullptr;
  CHECK_EQ(kirino_decoder_receive(raw, &frame), KIRINO_AGAIN);
  CHECK(!frame);
  decoder.reset();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
}

static void metadata_pressure(const HEVCFixture &fixture, int nals) {
  auto policy = kirino_video_default_limits();
  policy.max_images = 1;
  policy.max_bytes = policy.max_image_bytes + 4 * 1024 * 1024;
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&policy, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> scope(
      budget, kirino_video_budget_release);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_budget = budget;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  KirinoPacket packet;
  packet.view = fixture.packets.front()->view;
  packet.clock = fixture.packets.front()->clock;
  packet.native = av_packet_clone(fixture.packets.front()->native);
  CHECK(packet.native);
  av_packet_unref(packet.native);
  CHECK_EQ(av_new_packet(packet.native, nals * 7), 0);
  for (size_t offset = 0; offset < size_t(packet.native->size); offset += 7) {
    const uint8_t aud[] = {0, 0, 0, 3, 0x46, 1, 0x50};
    std::copy(std::begin(aud), std::end(aud), packet.native->data + offset);
  }
  auto result = kirino_decoder_send(raw, &packet);
  auto failure = kirino_decoder_failure(raw);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  std::cerr << "NALFF AUD count=" << nals << " status=" << result << " reason=" << failure.reason
            << " consumed=" << failure.input_consumed << " workspace=" << usage.workspace_bytes
            << " peak=" << usage.peak_bytes << '\n';
  if (nals == 3000) {
    CHECK(result == KIRINO_OK || result == KIRINO_AGAIN);
    CHECK_EQ(failure.reason, KIRINO_DECODE_REASON_NONE);
  } else {
    CHECK_EQ(result, KIRINO_LIMIT);
    CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
    CHECK(failure.input_consumed);
  }
  CHECK_LE(usage.image_bytes + usage.workspace_bytes + usage.cache_bytes, policy.max_bytes);
  decoder.reset();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
}

static void sei_pressure(const HEVCFixture &fixture) {
  auto policy = kirino_video_default_limits();
  policy.max_images = 2;
  policy.max_image_bytes = 1;
  policy.max_bytes = 4 * 1024 * 1024;
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&policy, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> scope(
      budget, kirino_video_budget_release);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_budget = budget;
  config.max_frame_bytes = 1;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  KirinoPacket packet;
  packet.view = fixture.packets.front()->view;
  packet.clock = fixture.packets.front()->clock;
  packet.native = av_packet_alloc();
  CHECK(packet.native);
  std::vector<uint8_t> nal{0x4e, 1, 5};
  constexpr size_t payload = 16 * 1024 + 16;
  for (size_t left = payload; left >= 255; left -= 255)
    nal.push_back(255);
  nal.push_back(payload % 255);
  nal.insert(nal.end(), payload, 0x55);
  nal.push_back(0x80);
  CHECK_EQ(av_new_packet(packet.native, int(nal.size() + 4)), 0);
  for (unsigned i = 0; i < 4; ++i)
    packet.native->data[i] = uint8_t(nal.size() >> (24 - 8 * i));
  std::copy(nal.begin(), nal.end(), packet.native->data + 4);
  bool refused = false;
  unsigned sent = 0, accepted = 0;
  for (; sent < 1000; ++sent) {
    auto result = kirino_decoder_send(raw, &packet);
    if (result == KIRINO_OK) {
      ++accepted;
      KirinoFrame *frame = nullptr;
      result = kirino_decoder_receive(raw, &frame);
      CHECK(!frame);
    }
    if (result == KIRINO_LIMIT) {
      auto failure = kirino_decoder_failure(raw);
      CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
      CHECK(failure.input_consumed);
      refused = true;
      break;
    }
    CHECK(result == KIRINO_OK || result == KIRINO_AGAIN);
  }
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  std::cerr << "zero-VCL unregistered SEI attempts=" << sent << " accepted=" << accepted
            << " refused=" << refused << " workspace=" << usage.workspace_bytes
            << " peak=" << usage.peak_bytes << '\n';
  CHECK(accepted == sent || (refused && accepted == sent + 1));
  CHECK(refused);
  CHECK_LE(usage.image_bytes + usage.workspace_bytes + usage.cache_bytes, policy.max_bytes);
  CHECK_EQ(kirino_decoder_send(raw, &packet), KIRINO_OK);
  KirinoFrame *frame = nullptr;
  CHECK_EQ(kirino_decoder_receive(raw, &frame), KIRINO_AGAIN);
  CHECK(!frame);
  decoder.reset();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
}

static void create_pressure(const HEVCFixture &fixture) {
  KirinoVideoLimits policy{1, 1, 1};
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&policy, &budget), KIRINO_OK);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_budget = budget;
  config.max_frame_bytes = 1;
  auto track = fixture.track;
  track.codec_config = nullptr;
  track.codec_config_size = 0;
  KirinoDecoder *decoder = nullptr;
  KirinoDecodeFailure failure{};
  const auto result = kirino_decoder_create(&track, &config, &decoder, &failure);
  std::cerr << "create pressure status=" << result << " reason=" << failure.reason
            << " consumed=" << failure.input_consumed << '\n';
  CHECK_EQ(result, KIRINO_LIMIT);
  CHECK(!decoder);
  CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
  CHECK(!failure.input_consumed);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
  kirino_video_budget_release(budget);
  policy.max_images = SIZE_MAX;
  policy.max_bytes = 4 * 1024 * 1024;
  CHECK_EQ(kirino_video_budget_create(&policy, &budget), KIRINO_OK);
  config.video_budget = budget;
  CHECK_EQ(kirino_decoder_create(&track, &config, &decoder, &failure), KIRINO_LIMIT);
  CHECK(!decoder && !failure.input_consumed);
  CHECK_EQ(failure.reason, KIRINO_DECODE_RESOURCE_LIMIT);
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.workspace_bytes, 0u);
  kirino_video_budget_release(budget);
}

static void rejected_metadata(const HEVCFixture &fixture) {
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(nullptr, &budget), KIRINO_OK);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_budget = budget;
  KirinoDecoder *decoder = nullptr;
  KirinoDecodeFailure failure{};
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &decoder, &failure), KIRINO_UNSUPPORTED);
  CHECK(!decoder);
  CHECK_EQ(failure.reason, KIRINO_DECODE_PROFILE_UNSUPPORTED);
  CHECK(!failure.input_consumed);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
  kirino_video_budget_release(budget);
}

static void native_allocation_refusal(const HEVCFixture &fixture) {
  KirinoDecodeConfig config{};
  config.epoch = 7;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  auto *hooks = const_cast<AVVideoStorageHooks *>(raw->context->video_storage);
  static decltype(hooks->reserve) actual_reserve;
  static bool refused;
  actual_reserve = hooks->reserve;
  refused = false;
  hooks->reserve = [](void *opaque, const AVVideoStorageRequest *request, AVBufferRef **out) {
    if (!refused) {
      refused = true;
      *out = nullptr;
      return AVERROR(ENOMEM);
    }
    return actual_reserve(opaque, request, out);
  };
  auto result = kirino_decoder_send(raw, fixture.packets.front().get());
  if (result == KIRINO_OK) {
    KirinoFrame *frame = nullptr;
    result = kirino_decoder_receive(raw, &frame);
    CHECK(!frame);
  }
  auto failure = kirino_decoder_failure(raw);
  std::cerr << "native allocation refusal status=" << result << " reason=" << failure.reason
            << " consumed=" << failure.input_consumed << '\n';
  CHECK(refused);
  CHECK_EQ(result, KIRINO_NO_MEMORY);
  CHECK_EQ(failure.reason, KIRINO_DECODE_ALLOCATION_FAILED);
  CHECK(failure.input_consumed);
  hooks->reserve = actual_reserve;
  kirino_decoder_reset(raw, 7);
  size_t frames = 0;
  auto receive = [&] {
    for (;;) {
      KirinoFrame *frame = nullptr;
      auto status = kirino_decoder_receive(raw, &frame);
      if (status == KIRINO_AGAIN || status == KIRINO_END)
        return;
      CHECK_EQ(status, KIRINO_OK);
      CHECK(frame && kirino_frame_view(frame)->source_pts.valid);
      ++frames;
      kirino_frame_release(frame);
    }
  };
  for (const auto &packet : fixture.packets) {
    CHECK_EQ(kirino_decoder_send(raw, packet.get()), KIRINO_OK);
    receive();
  }
  CHECK_EQ(kirino_decoder_drain(raw), KIRINO_OK);
  receive();
  CHECK_EQ(frames, 3u);
}

// A track whose configuration revision changes without a discontinuity keeps
// its codec references and pending output; only the revision label moves on.
static void continuation(const HEVCFixture &fixture) {
  KirinoDecodeConfig config{};
  config.epoch = 7;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  CHECK_EQ(kirino_decoder_send(raw, fixture.packets.front().get()), KIRINO_OK);
  KirinoFrame *early = nullptr;
  CHECK_EQ(kirino_decoder_receive(raw, &early), KIRINO_AGAIN);

  auto next = fixture.track;
  next.configuration_revision = 2;
  for (auto changed : {&KirinoTrackView::time_base_den, &KirinoTrackView::time_base_num}) {
    auto other = next;
    other.*changed += 1;
    CHECK_EQ(kirino_decoder_continue(raw, &other), KIRINO_INVALID_DATA);
  }
  auto other = next;
  other.codec = KIRINO_CODEC_H264;
  CHECK_EQ(kirino_decoder_continue(raw, &other), KIRINO_INVALID_DATA);
  other = next;
  other.id.value += 1;
  CHECK_EQ(kirino_decoder_continue(raw, &other), KIRINO_INVALID_DATA);
  other = next;
  other.configuration_revision = 0;
  CHECK_EQ(kirino_decoder_continue(raw, &other), KIRINO_INVALID_DATA);
  CHECK_EQ(kirino_decoder_send(raw, fixture.packets[1].get()), KIRINO_OK);

  CHECK_EQ(kirino_decoder_continue(raw, &next), KIRINO_OK);
  CHECK_EQ(kirino_decoder_send(raw, fixture.packets[2].get()), KIRINO_INVALID_DATA);
  std::vector<std::unique_ptr<KirinoPacket>> later;
  for (size_t i = 2; i < fixture.packets.size(); ++i) {
    auto &packet = *later.emplace_back(std::make_unique<KirinoPacket>());
    packet.native = av_packet_clone(fixture.packets[i]->native);
    CHECK(packet.native);
    packet.view = fixture.packets[i]->view;
    packet.view.configuration_revision = 2;
  }
  std::vector<int64_t> pts;
  auto receive = [&] {
    for (;;) {
      KirinoFrame *frame = nullptr;
      auto status = kirino_decoder_receive(raw, &frame);
      if (status == KIRINO_AGAIN || status == KIRINO_END)
        return;
      CHECK_EQ(status, KIRINO_OK);
      const auto &v = *kirino_frame_view(frame);
      CHECK_EQ(v.epoch, 7u);
      CHECK_EQ(v.pts.epoch, 7u);
      pts.push_back(av_rescale_q(v.source_pts.value, {1, v.source_pts.timescale}, {1, 60000}));
      kirino_frame_release(frame);
    }
  };
  for (const auto &packet : later) {
    CHECK_EQ(kirino_decoder_send(raw, packet.get()), KIRINO_OK);
    receive();
  }
  CHECK_EQ(kirino_decoder_drain(raw), KIRINO_OK);
  receive();
  CHECK_EQ(pts.size(), fixture.packets.size());
  for (size_t i = 1; i < pts.size(); ++i)
    CHECK_EQ(pts[i] - pts[i - 1], 1001);
  std::cout << "HEVC continuation kept " << pts.size() << " frames across a revision\n";
}

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3)
    return 2;
  HEVCFixture fixture(argv[1]);
  if (argc == 3 && std::string(argv[2]) == "continue") {
    continuation(fixture);
    return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "allocation") {
    native_allocation_refusal(fixture);
    return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "create") {
    create_pressure(fixture);
    return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "reject") {
    rejected_metadata(fixture);
    return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "sei") {
    sei_pressure(fixture);
    return 0;
  }
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> images(
      budget, kirino_video_budget_release);
  auto path = argc == 3 ? KIRINO_DECODE_REQUIRE_HARDWARE : KIRINO_DECODE_SOFTWARE;
  auto held = fixture.frames(budget, path);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 3u);
  CHECK_GT(usage.image_bytes, 0u);
  CHECK_EQ(usage.workspace_bytes, retained_sei_bytes(held));
  auto replacement = fixture.frames(budget, path);
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 6u);
  for (const auto &frame : held) {
    const auto &v = *kirino_frame_view(frame.get());
    if (!v.hardware)
      CHECK_GT(v.planes[0].data[0], 0);
  }
  held.clear();
  replacement.clear();
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
  std::cout << "HEVC frames=6, retained replacement and release passed; peak=" << usage.peak_bytes
            << '\n';
  if (path == KIRINO_DECODE_SOFTWARE) {
    create_pressure(fixture);
    native_allocation_refusal(fixture);
    pressure(fixture);
    metadata_pressure(fixture, 3000);
    metadata_pressure(fixture, 30000);
    sei_pressure(fixture);
  }
}
