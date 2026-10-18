// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
#include <array>
struct AVStream;
extern "C" {
#include <libavcodec/codec_par.h>
}

namespace kirino::catalog {
std::array<int64_t, 17> stream_shape(const AVStream &);
void enrich(KirinoMediaTrackView &, const AVCodecParameters &, KirinoMetadataEvidence);
} // namespace kirino::catalog
