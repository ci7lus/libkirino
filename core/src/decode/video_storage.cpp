// SPDX-License-Identifier: MPL-2.0
#include "decoder_internal.hpp"
extern "C" {
#include <libavutil/imgutils.h>
}
#include <algorithm>
#include <climits>
#include <memory>

using namespace kirino::decode;

namespace {
using ImageLease = std::shared_ptr<VideoLease>;

ImageLease take_image(const AVFrame *frame) {
  if (!frame || !frame->opaque_ref || frame->opaque_ref->size < sizeof(PacketTime))
    return {};
  auto &packet = *reinterpret_cast<PacketTime *>(frame->opaque_ref->data);
  return std::move(packet.image);
}

ImageLease claim_image(KirinoDecoder &decoder, const AVFrame *frame) {
  auto lease = take_image(frame);
  if (!lease)
    lease = std::make_shared<VideoLease>(decoder.images, VideoStorage::image,
                                         decoder.config.max_frame_bytes, 1);
  return lease;
}

AVBufferRef *lease_buffer(ImageLease lease) {
  auto owner = std::make_unique<ImageLease>(std::move(lease));
  auto buffer = av_buffer_create(
      reinterpret_cast<uint8_t *>(owner.get()), sizeof(ImageLease),
      [](void *, uint8_t *data) { delete reinterpret_cast<ImageLease *>(data); }, nullptr, 0);
  if (buffer)
    owner.release();
  return buffer;
}

int reserve_storage(void *opaque, const AVVideoStorageRequest *request, AVBufferRef **out) {
  auto &decoder = *static_cast<KirinoDecoder *>(opaque);
  *out = nullptr;
  try {
    ImageLease lease;
    if (request->kind == AV_VIDEO_STORAGE_IMAGE) {
      lease = claim_image(decoder, request->frame);
      auto width = std::max(request->width, decoder.context->coded_width);
      auto height = std::max(request->height, decoder.context->coded_height);
      if (width < 1 || height < 1 || width > 7680 || height > 4320 ||
          video_image_bound(width, height) > lease->bytes())
        return decoder.resource_failure(AVERROR(ENOBUFS));
    } else {
      if (request->width && (request->width > 7680 || request->height > 4320 ||
                             request->width < 1 || request->height < 1 ||
                             (request->kind == AV_VIDEO_STORAGE_WORKSPACE &&
                              ((request->profile != AV_PROFILE_HEVC_MAIN &&
                                request->profile != AV_PROFILE_HEVC_MAIN_10) ||
                               (request->depth != 8 && request->depth != 10) ||
                               request->chroma_format != 1 || request->layers != 1))))
        return decoder.resource_failure(AVERROR(ENOTSUP), KIRINO_DECODE_PROFILE_UNSUPPORTED);
      size_t bytes = request->bytes;
      lease = std::make_shared<VideoLease>(decoder.images, VideoStorage::workspace, bytes);
    }
    *out = lease_buffer(std::move(lease));
    return *out ? 0 : decoder.resource_failure(AVERROR(ENOMEM));
  } catch (const Error &e) {
    return decoder.resource_failure(e.status == KIRINO_LIMIT ? AVERROR(ENOBUFS) : AVERROR(ENOMEM));
  } catch (const std::bad_alloc &) {
    return decoder.resource_failure(AVERROR(ENOMEM));
  }
}

int image_size(void *opaque, AVBufferRef *owner, size_t bytes) {
  auto &decoder = *static_cast<KirinoDecoder *>(opaque);
  if (!owner || owner->size != sizeof(ImageLease) || !bytes)
    return decoder.resource_failure(AVERROR(EINVAL));
  auto &lease = *reinterpret_cast<ImageLease *>(owner->data);
  if (bytes > lease->bytes() || !lease->resize(bytes))
    return decoder.resource_failure(AVERROR(ENOBUFS));
  return 0;
}

int software_buffer(AVCodecContext *context, AVFrame *frame, int) {
  auto &decoder = *static_cast<KirinoDecoder *>(context->opaque);
  try {
    auto lease = claim_image(decoder, frame);
    if (frame->width < 1 || frame->width > 7680 || frame->height < 1 || frame->height > 4320)
      return decoder.resource_failure(AVERROR(ENOTSUP), KIRINO_DECODE_PROFILE_UNSUPPORTED);
    int width = frame->width, height = frame->height, alignments[AV_NUM_DATA_POINTERS]{};
    avcodec_align_dimensions2(context, &width, &height, alignments);
    auto alignment = std::max(64, *std::max_element(std::begin(alignments), std::end(alignments)));
    if (width > INT_MAX - alignment * 2)
      return decoder.resource_failure(AVERROR(ENOBUFS));
    width = ((width + alignment * 2 - 1) / (alignment * 2)) * (alignment * 2);
    int strides[4]{};
    auto format = static_cast<AVPixelFormat>(frame->format);
    int result = av_image_fill_linesizes(strides, format, width);
    if (result < 0)
      return result;
    ptrdiff_t sizes_strides[4]{};
    for (size_t p = 0; p < 4; ++p)
      sizes_strides[p] = strides[p];
    size_t sizes[4]{}, offsets[4]{}, bytes = 0;
    result = av_image_fill_plane_sizes(sizes, format, height, sizes_strides);
    if (result < 0)
      return result;
    for (size_t p = 0; p < 4; ++p) {
      if (!sizes[p])
        continue;
      offsets[p] = bytes;
      if (sizes[p] > SIZE_MAX - bytes - size_t(alignment) - AV_INPUT_BUFFER_PADDING_SIZE)
        return decoder.resource_failure(AVERROR(ENOBUFS));
      bytes += sizes[p] + size_t(alignment) + AV_INPUT_BUFFER_PADDING_SIZE;
      bytes = (bytes + alignment - 1) / alignment * alignment;
    }
    if (bytes > lease->bytes() || !lease->resize(bytes))
      return decoder.resource_failure(AVERROR(ENOBUFS));
    auto owner = std::make_unique<ImageLease>(std::move(lease));
    auto *data = static_cast<uint8_t *>(av_mallocz(bytes));
    if (!data)
      return decoder.resource_failure(AVERROR(ENOMEM));
    frame->buf[0] = av_buffer_create(
        data, bytes,
        [](void *opaque, uint8_t *data) {
          av_free(data);
          delete static_cast<ImageLease *>(opaque);
        },
        owner.get(), 0);
    if (!frame->buf[0]) {
      av_free(data);
      return decoder.resource_failure(AVERROR(ENOMEM));
    }
    owner.release();
    for (size_t p = 0; p < 4; ++p) {
      frame->data[p] = sizes[p] ? data + offsets[p] : nullptr;
      frame->linesize[p] = strides[p];
    }
    frame->extended_data = frame->data;
    return 0;
  } catch (const Error &error) {
    return decoder.resource_failure(error.status == KIRINO_LIMIT ? AVERROR(ENOBUFS)
                                                                 : AVERROR(ENOMEM));
  } catch (const std::bad_alloc &) {
    return decoder.resource_failure(AVERROR(ENOMEM));
  }
}
} // namespace

int KirinoDecoder::resource_failure(int native, KirinoDecodeReason reason) {
  if (native == AVERROR(ENOMEM))
    reason = KIRINO_DECODE_ALLOCATION_FAILED;
  failure = {reason, native, true};
  return native;
}

KirinoStatus KirinoDecoder::recover_storage_failure() {
  avcodec_flush_buffers(context);
  decoded_format.reset();
  next_pts = {};
  if (failure.reason == KIRINO_DECODE_RESOURCE_LIMIT)
    return KIRINO_LIMIT;
  if (failure.reason == KIRINO_DECODE_ALLOCATION_FAILED)
    return KIRINO_NO_MEMORY;
  return KIRINO_UNSUPPORTED;
}

void kirino::decode::configure_video_storage(KirinoDecoder &d) {
  d.context->opaque = &d;
  d.context->get_buffer2 = software_buffer;
  d.storage_hooks = {&d,
                     d.config.video_path == KIRINO_DECODE_REQUIRE_HARDWARE,
                     reserve_storage,
                     image_size,
                     [](void *p, int hardware) {
                       auto &decoder = *static_cast<KirinoDecoder *>(p);
                       decoder.hardware_session = hardware;
                       if (!hardware &&
                           decoder.config.video_path == KIRINO_DECODE_REQUIRE_HARDWARE &&
                           decoder.failure.reason == KIRINO_DECODE_REASON_NONE)
                         decoder.failure = {KIRINO_DECODE_HARDWARE_UNAVAILABLE, 0, true};
                     },
                     [](void *p) {
                       auto &decoder = *static_cast<KirinoDecoder *>(p);
                       if (decoder.failure.reason == KIRINO_DECODE_REASON_NONE)
                         decoder.resource_failure(AVERROR(ENOMEM));
                     }};
  d.context->video_storage = &d.storage_hooks;
}
