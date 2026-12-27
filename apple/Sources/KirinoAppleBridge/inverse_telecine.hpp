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

  // The phase of the latest restored cycle outlives an interruption, because
  // cycles that lie a whole number of cycles away share it until an edit.
  struct {
    telecine::Phase phase = telecine::Phase::none;
    CMTime start = kCMTimeInvalid;
    uint64_t epoch = 0;
    // Cycles on this grid since the last contradiction, up to the number
    // that restores without waiting for continuous motion.
    unsigned agreed = 0;
  } known;

  static constexpr unsigned trusted = 3;
  size_t remaining = 0;
  bool restoring = false;

  void release();
  bool on_known_grid() const;
  bool agrees();
  bool intact(telecine::Phase) const;
  bool bind_clocks(telecine::Phase);
};

KirinoStatus copy_film(KirinoAppleVideoConverter *, const KirinoFrame &, const KirinoFrame &,
                       CVPixelBufferRef *, KirinoAppleFailureDetail *);
} // namespace kirino::apple
