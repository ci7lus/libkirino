// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/rational.h>
}

namespace kirino::catalog {
inline KirinoFrameRateMetadata frame_rate(AVRational rate, KirinoMetadataEvidence evidence) {
  if (rate.num <= 0 || rate.den <= 0)
    return {};
  int numerator = 0, denominator = 0;
  av_reduce(&numerator, &denominator, rate.num, rate.den, INT32_MAX);
  return {numerator, denominator, evidence};
}

inline KirinoCodecMetadata codec_metadata(AVCodecID codec, int profile, int level,
                                          KirinoMetadataEvidence evidence) {
  KirinoCodecMetadata result{};
  if (profile != AV_PROFILE_UNKNOWN) {
    result.profile_name = avcodec_profile_name(codec, profile);
    if (result.profile_name) {
      result.has_profile = true;
      result.profile_id = profile;
    }
  }
  if (level > 0) {
    switch (codec) {
    case AV_CODEC_ID_H264:
      if (level == 9)
        result.level_name = "1b";
      else {
        switch (level) {
        case 10:
        case 11:
        case 12:
        case 13:
        case 20:
        case 21:
        case 22:
        case 30:
        case 31:
        case 32:
        case 40:
        case 41:
        case 42:
        case 50:
        case 51:
        case 52:
        case 60:
        case 61:
        case 62:
          result.level_major = level / 10;
          result.level_minor = level % 10;
          break;
        default:
          break;
        }
      }
      result.has_level = result.level_name || result.level_major;
      break;
    case AV_CODEC_ID_HEVC:
      switch (level) {
      case 30:
      case 60:
      case 63:
      case 90:
      case 93:
      case 120:
      case 123:
      case 150:
      case 153:
      case 156:
      case 180:
      case 183:
      case 186:
        result.level_major = level / 30;
        result.level_minor = (level % 30) / 3;
        result.has_level = true;
        break;
      default:
        break;
      }
      break;
    case AV_CODEC_ID_MPEG2VIDEO:
      switch (level) {
      case 4:
        result.level_name = "High";
        break;
      case 6:
        result.level_name = "High 1440";
        break;
      case 8:
        result.level_name = "Main";
        break;
      case 10:
        result.level_name = "Low";
        break;
      }
      result.has_level = result.level_name != nullptr;
      break;
    default:
      break;
    }
    if (result.has_level)
      result.level_id = level;
  }
  if (result.has_profile || result.has_level)
    result.evidence = evidence;
  return result;
}
} // namespace kirino::catalog
