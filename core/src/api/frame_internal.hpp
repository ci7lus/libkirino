// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <kirino/decode.h>
#include <memory>
extern "C" {
#include <libavutil/frame.h>
}

struct KirinoFrame {
  std::atomic<unsigned> references{1};
  AVFrame *native = nullptr;
  KirinoFrameView view{};
  std::shared_ptr<const KirinoClockEvidence> clock;
  std::array<KirinoPlaneView, 8> planes{};
  std::array<KirinoAudioChannel, 8> channels{};

  ~KirinoFrame() { av_frame_free(&native); }
};

namespace kirino::apple {
inline const AVFrame *native_frame(const KirinoFrame *frame) noexcept {
  return frame ? frame->native : nullptr;
}
} // namespace kirino::apple
