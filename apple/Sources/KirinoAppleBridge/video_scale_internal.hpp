// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "KirinoVideoScaler.h"

namespace kirino::apple {
inline CFStringRef const video_origin_key = CFSTR("org.libkirino.video-source-metadata");

struct VideoOriginRecord {
  uint32_t version;
  KirinoAppleVideoSourceMetadata source;
};
} // namespace kirino::apple
