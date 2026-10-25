// SPDX-License-Identifier: MPL-2.0
// Validation-only client of FFmpeg's public demux/decode API.
extern "C" {
#include <aribcaption/aribcaption.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}
#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(int result, const char *operation) {
  if (result < 0)
    throw std::runtime_error(std::string(operation) + ": " + std::to_string(result));
}

struct FormatDeleter {
  void operator()(AVFormatContext *p) const { avformat_close_input(&p); }
};

struct CodecDeleter {
  void operator()(AVCodecContext *p) const { avcodec_free_context(&p); }
};

struct FrameDeleter {
  void operator()(AVFrame *p) const { av_frame_free(&p); }
};

struct PacketDeleter {
  void operator()(AVPacket *p) const { av_packet_free(&p); }
};

struct BufferDeleter {
  void operator()(AVBufferRef *p) const { av_buffer_unref(&p); }
};

using Codec = std::unique_ptr<AVCodecContext, CodecDeleter>;
using Buffer = std::unique_ptr<AVBufferRef, BufferDeleter>;

AVPixelFormat hardware_format(AVCodecContext *, const AVPixelFormat *formats) {
  for (auto p = formats; *p != AV_PIX_FMT_NONE; ++p)
    if (*p == AV_PIX_FMT_VIDEOTOOLBOX)
      return *p;
  return AV_PIX_FMT_NONE; // explicit HW request must never silently use software
}

struct Decoder {
  Codec context;
  std::uint64_t frames = 0, samples = 0, errors = 0;
  std::uint64_t hashes[2] = {14695981039346656037ULL, 14695981039346656037ULL};
  std::vector<std::array<std::uint64_t, 2>> audio_frame_hashes;
  std::string layout;
  int channels = 0;
  bool hardware_seen = false;
  bool dual_option = false;

  void receive() {
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    if (!frame)
      throw std::bad_alloc();
    for (;;) {
      int rc = avcodec_receive_frame(context.get(), frame.get());
      if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
        return;
      if (rc == AVERROR_INVALIDDATA) {
        ++errors;
        continue;
      }
      require(rc, "receive");
      ++frames;
      if (context->codec_type == AVMEDIA_TYPE_VIDEO) {
        hardware_seen |= frame->format == AV_PIX_FMT_VIDEOTOOLBOX;
      } else {
        samples += frame->nb_samples;
        char description[256]{};
        require(av_channel_layout_describe(&frame->ch_layout, description, sizeof(description)),
                "layout");
        layout = description;
        channels = frame->ch_layout.nb_channels;
        auto format = static_cast<AVSampleFormat>(frame->format);
        if (!av_sample_fmt_is_planar(format))
          throw std::runtime_error("probe expects planar AAC PCM");
        const auto bytes = frame->nb_samples * av_get_bytes_per_sample(format);
        std::array<std::uint64_t, 2> frame_hashes{14695981039346656037ULL, 14695981039346656037ULL};
        for (int ch = 0; ch < std::min(channels, 2); ++ch) {
          for (int n = 0; n < bytes; ++n) {
            hashes[ch] ^= frame->extended_data[ch][n];
            hashes[ch] *= 1099511628211ULL;
            frame_hashes[ch] ^= frame->extended_data[ch][n];
            frame_hashes[ch] *= 1099511628211ULL;
          }
        }
        audio_frame_hashes.push_back(frame_hashes);
      }
      av_frame_unref(frame.get());
    }
  }

  void send(const AVPacket *packet) {
    int rc = avcodec_send_packet(context.get(), packet);
    if (rc == AVERROR(EAGAIN)) {
      receive();
      rc = avcodec_send_packet(context.get(), packet);
    }
    if (rc == AVERROR_INVALIDDATA) {
      ++errors;
      return;
    }
    require(rc, "send");
    receive();
  }
};

Decoder open(AVFormatContext *format, int stream, bool hw, const std::string &mono) {
  const auto *parameters = format->streams[stream]->codecpar;
  const auto *codec = avcodec_find_decoder(parameters->codec_id);
  if (!codec)
    throw std::runtime_error("decoder unavailable");
  Decoder decoder;
  decoder.context.reset(avcodec_alloc_context3(codec));
  if (!decoder.context)
    throw std::bad_alloc();
  require(avcodec_parameters_to_context(decoder.context.get(), parameters), "parameters");
  if (hw) {
    AVBufferRef *device = nullptr;
    require(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0),
            "HW device");
    decoder.context->hw_device_ctx = device;
    decoder.context->get_format = hardware_format;
  }
  if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
    decoder.dual_option =
        av_opt_find(decoder.context->priv_data, "dual_mono_mode", nullptr, 0, 0) != nullptr;
    if (mono != "auto")
      require(av_opt_set(decoder.context->priv_data, "dual_mono_mode", mono.c_str(), 0),
              "dual mono option");
  }
  require(avcodec_open2(decoder.context.get(), codec, nullptr), "open decoder");
  return decoder;
}
} // namespace

int main(int argc, char **argv) {
  try {
    av_log_set_level(AV_LOG_ERROR);
    if (!avfilter_get_by_name("yadif_videotoolbox"))
      throw std::runtime_error("missing YADIF backend");
    auto *caption_context = aribcc_context_alloc();
    if (!caption_context)
      throw std::bad_alloc();
    aribcc_context_free(caption_context);
    std::string input, output, path = "software", mono = "auto";
    int max_packets = 20000;
    for (int i = 1; i < argc; i += 2) {
      if (i + 1 >= argc)
        throw std::runtime_error("missing argument value");
      std::string key = argv[i], value = argv[i + 1];
      if (key == "--input")
        input = value;
      else if (key == "--output")
        output = value;
      else if (key == "--video-path")
        path = value;
      else if (key == "--audio-mode")
        mono = value;
      else if (key == "--max-packets")
        max_packets = std::stoi(value);
      else
        throw std::runtime_error("unknown option");
    }
    if (input.empty() || output.empty() || max_packets <= 0 ||
        (path != "software" && path != "videotoolbox") ||
        (mono != "auto" && mono != "both" && mono != "main" && mono != "sub"))
      throw std::runtime_error("invalid probe arguments");
    AVFormatContext *raw = avformat_alloc_context();
    if (!raw)
      throw std::bad_alloc();
    raw->probesize = 1024 * 1024;
    raw->max_analyze_duration = 500000;
    raw->duration_probesize = 256 * 1024;
    raw->skip_estimate_duration_from_pts = 1;
    require(avformat_open_input(&raw, input.c_str(), nullptr, nullptr), "open input");
    std::unique_ptr<AVFormatContext, FormatDeleter> format(raw);
    require(avformat_find_stream_info(raw, nullptr), "stream info");
    int video_index = av_find_best_stream(raw, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    int audio_index = av_find_best_stream(raw, AVMEDIA_TYPE_AUDIO, -1, video_index, nullptr, 0);
    require(video_index, "video stream");
    require(audio_index, "audio stream");
    auto video = open(raw, video_index, path == "videotoolbox", mono);
    auto audio = open(raw, audio_index, false, mono);
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (!packet)
      throw std::bad_alloc();
    int packets = 0;
    bool eof = false;
    while (packets < max_packets) {
      int rc = av_read_frame(raw, packet.get());
      if (rc == AVERROR_EOF) {
        eof = true;
        break;
      }
      require(rc, "read");
      if (packet->stream_index == video_index)
        video.send(packet.get());
      if (packet->stream_index == audio_index)
        audio.send(packet.get());
      av_packet_unref(packet.get());
      ++packets;
    }
    video.send(nullptr);
    audio.send(nullptr);
    if (path == "videotoolbox" && !video.hardware_seen)
      throw std::runtime_error("no hardware video output");
    std::ofstream file(output, std::ios::trunc);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << "{\n  \"video_frames\": " << video.frames << ",\n  \"audio_samples\": " << audio.samples
         << ",\n  \"video_codec\": \"" << avcodec_get_name(video.context->codec_id)
         << "\",\n  \"audio_codec\": \"" << avcodec_get_name(audio.context->codec_id)
         << "\",\n  \"decode_path\": \"" << (video.hardware_seen ? "videotoolbox" : "software")
         << "\",\n  \"audio_layout\": \"" << audio.layout
         << "\",\n  \"audio_channels\": " << audio.channels
         << ",\n  \"dual_mono_supported\": " << (audio.dual_option ? "true" : "false")
         << ",\n  \"dual_mono_selection_verified\": false"
         << ",\n  \"audio_plane_hashes\": [\"" << std::hex << audio.hashes[0] << "\", \""
         << audio.hashes[1] << "\"]" << std::dec
         << ",\n  \"decode_errors\": " << (audio.errors + video.errors)
         << ",\n  \"reached_eof\": " << (eof ? "true" : "false");
    file << ",\n  \"audio_frame_hashes\": [";
    for (std::size_t i = 0; i < audio.audio_frame_hashes.size(); ++i) {
      if (i)
        file << ',';
      file << "[\"" << std::hex << audio.audio_frame_hashes[i][0] << "\",\""
           << audio.audio_frame_hashes[i][1] << "\"]" << std::dec;
    }
    file << "]\n}\n";
    file.close();
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "FAIL media_probe: " << error.what() << '\n';
    return 1;
  }
}
