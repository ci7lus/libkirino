// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
extern "C" {
#include <libavcodec/codec_par.h>
}

namespace kirino::catalog {
void enrich(KirinoMediaTrackView &, const AVCodecParameters &, KirinoMetadataEvidence);
}
