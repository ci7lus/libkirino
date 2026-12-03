// SPDX-License-Identifier: MPL-2.0
#include "../../core/src/mmt/hevc_nal_bound.h"
#include "libavcodec/bsf.c"
#include "libavcodec/bsf/h265_metadata.c"
#include "libavutil/buffer_internal.h"
#include "libavutil/refstruct.c"
#include "libavutil/sha.c"
_Static_assert(sizeof(AVSHA) <= 256, "SHA");
_Static_assert(REFCOUNT_OFFSET <= 64, "refstruct");
_Static_assert(sizeof(H265RawHRDParameters) == 7672, "HRD");
_Static_assert(sizeof(H265RawVPS) == 68136, "VPS");
_Static_assert(sizeof(H265RawSPS) == 19520, "SPS");
_Static_assert(sizeof(H265RawPPS) == 7856, "PPS");
_Static_assert(sizeof(H265RawSlice) == 11808, "slice");
_Static_assert(sizeof(H2645NAL) <= KIRINO_HEVC_NAL_BYTES, "NAL");
_Static_assert(sizeof(CodedBitstreamUnit) <= 64, "unit");
_Static_assert(sizeof(AVBuffer) <= 48 && sizeof(AVBufferRef) <= 24, "buffer");
_Static_assert(2 * sizeof(CodedBitstreamContext) + 2 * sizeof(CodedBitstreamH265Context) +
                       sizeof(FFBSFContext) + sizeof(H265MetadataContext) +
                       2 * sizeof(AVCodecParameters) + 3 * sizeof(AVPacket) + sizeof(AVSHA) <=
                   4096,
               "fixed");
