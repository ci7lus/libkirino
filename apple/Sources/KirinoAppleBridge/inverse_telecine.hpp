// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "KirinoFrameBridge.h"
#include "decode/telecine.hpp"
#include <array>
#include <deque>
#include <memory>

namespace kirino::apple {
class InverseTelecine {
public:
  using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;

  struct Output {
    KirinoFrame *first;
    // Null selects normal processing. Equal pointers select a complete film frame.
    const KirinoFrame *last;
    CMTime pts, duration;
    size_t inputs;
    std::shared_ptr<const KirinoClockEvidence> clock;
  };

  // Feed only when no output is ready. Frames keep their decoder budget leases.
  void push(Frame, size_t max_bytes);
  void finish();

  bool ready() const { return remaining != 0; }

  bool empty() const { return frames.empty(); }

  Output front() const;
  void pop();

private:
  std::deque<Frame> frames;
  std::array<telecine::Difference, 4> differences{};
  std::array<std::shared_ptr<const KirinoClockEvidence>, 4> clocks;
  telecine::Phase expected = telecine::Phase::none;
  CMTime next = kCMTimeInvalid, start = kCMTimeInvalid;
  uint64_t epoch = 0, format = 0;
  size_t remaining = 0;
  bool restoring = false;

  enum class Cycle { invalid, fallback, restore };
  Cycle inspect(telecine::Phase) const;
  bool bind_clocks(telecine::Phase);
};

KirinoStatus copy_film(KirinoAppleVideoConverter *, const KirinoFrame &, const KirinoFrame &,
                       CVPixelBufferRef *, KirinoAppleFailureDetail *);
} // namespace kirino::apple
