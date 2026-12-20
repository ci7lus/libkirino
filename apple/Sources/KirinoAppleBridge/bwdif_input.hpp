// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "KirinoFrameBridge.h"
#include <array>
#include <memory>

namespace kirino::decode {
struct VideoBudgetState;
}

namespace kirino::apple {
class BwdifInputs {
  struct Slot;
  std::array<std::shared_ptr<Slot>, 3> window{};

public:
  KirinoStatus copy(const KirinoFrame &, const std::shared_ptr<decode::VideoBudgetState> &,
                    CVPixelBufferRef *, KirinoAppleFailureDetail *);
};

// Internal worker inputs only. Public frame conversion always returns NV12 or P010.
KirinoStatus copy_bwdif_input(KirinoAppleVideoConverter *, const KirinoFrame *, CVPixelBufferRef *,
                              KirinoAppleFailureDetail *);
} // namespace kirino::apple
