// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <kirino/decode.h>
#include <memory>
extern "C" {
#include <libavutil/frame.h>
}

namespace kirino {
// Largest decoded channel count: ARIB STD-B32 22.2 audio.
inline constexpr size_t max_audio_channels = 24;
} // namespace kirino

struct KirinoFrame {
  std::atomic<unsigned> references{1};
  AVFrame *native = nullptr;
  KirinoFrameView view{};
  std::shared_ptr<const KirinoClockEvidence> clock;
  std::array<KirinoPlaneView, kirino::max_audio_channels> planes{};
  std::array<KirinoAudioChannel, kirino::max_audio_channels> channels{};
  KirinoAudioMix mix{}; // Audio frames: effective downmix after this block.

  ~KirinoFrame() { av_frame_free(&native); }
};

namespace kirino::apple {
inline const AVFrame *native_frame(const KirinoFrame *frame) noexcept {
  return frame ? frame->native : nullptr;
}
} // namespace kirino::apple
