// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "KirinoFrameBridge.h"
#include "decode/multichannel_audio.hpp"
#include <cmath>
#include <cstring>
#include <kirino/decode.h>
#include <vector>
extern "C" {
#include <libavutil/frame.h>
}

namespace kirino::apple {
// Converts one decoded frame through swresample with the explicit matrix of
// kirino::decode::downmix_matrix. out is packed float in the target order
// (FL FR FC LFE SL SR, or FL FR), clipped to full scale, nonfinite as zero.
KirinoStatus downmix_pcm(const AVFrame *, const KirinoFrameView &, const KirinoAudioMix &,
                         kirino::decode::MixTarget, std::vector<float> &out);
KirinoStatus copy_audio_sample(const KirinoFrame *, KirinoAppleAudioOutput,
                               const KirinoAudioMix *proven_mix, CMSampleBufferRef *,
                               KirinoAppleFailureDetail *);
} // namespace kirino::apple
