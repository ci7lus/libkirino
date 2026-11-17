// SPDX-License-Identifier: MPL-2.0
#include "frame_factory.hpp"
#include "check.hpp"

KDFrame make_frame(size_t width, size_t height, CMTime pts, CMTime duration, KDFieldOrder order,
                   OSType format) {
  auto attributes = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
  auto surface = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, surface);
  CFDictionarySetValue(attributes, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
  CVPixelBufferRef buffer = nullptr;
  auto status = CVPixelBufferCreate(nullptr, width, height, format, attributes, &buffer);
  CFRelease(surface);
  CFRelease(attributes);
  CHECK_EQ(status, kCVReturnSuccess);
  CHECK_EQ(CVPixelBufferLockBaseAddress(buffer, 0), kCVReturnSuccess);
  for (size_t plane = 0; plane < 2; ++plane) {
    auto *data = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    auto rows = CVPixelBufferGetHeightOfPlane(buffer, plane);
    for (size_t y = 0; y < rows; ++y)
      for (size_t x = 0; x < width; ++x)
        data[y * stride + x] = plane ? 128 : static_cast<uint8_t>(16 + ((x + y + pts.value) % 200));
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey,
                        kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  return {buffer, pts, duration, 0, order};
}

std::vector<OwnedOutput> drain_outputs(KDProcessor *processor) {
  std::vector<OwnedOutput> outputs;
  for (size_t n = 0; n < 1000; ++n) {
    KDOutput *raw = nullptr;
    auto status = kd_receive(processor, &raw);
    if (status == KD_END)
      return outputs;
    CHECK_EQ(status, KD_OK);
    CHECK(raw);
    outputs.emplace_back(raw, kd_output_release);
  }
  throw std::runtime_error("output drain did not terminate");
}

std::vector<OwnedOutput> collect(const std::vector<KDFrame> &input, const KDConfig *config) {
  KDProcessor *raw = nullptr;
  CHECK_EQ(kd_create(config, &raw), KD_OK);
  std::unique_ptr<KDProcessor, decltype(&kd_destroy)> processor(raw, kd_destroy);
  for (auto &frame : input)
    CHECK_EQ(kd_send(raw, &frame), KD_OK);
  CHECK_EQ(kd_drain(raw), KD_OK);
  return drain_outputs(raw);
}

bool same_color_and_geometry(CVPixelBufferRef a, CVPixelBufferRef b) {
  if (CVPixelBufferGetWidth(a) != CVPixelBufferGetWidth(b) ||
      CVPixelBufferGetHeight(a) != CVPixelBufferGetHeight(b))
    return false;
  for (auto key : {kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
                   kCVImageBufferTransferFunctionKey, kCVImageBufferPixelAspectRatioKey,
                   kCVImageBufferCleanApertureKey, kCVImageBufferChromaLocationTopFieldKey,
                   kCVImageBufferChromaLocationBottomFieldKey}) {
    auto left = CVBufferCopyAttachment(a, key, nullptr),
         right = CVBufferCopyAttachment(b, key, nullptr);
    bool equal = (!left && !right) || (left && right && CFEqual(left, right));
    if (left)
      CFRelease(left);
    if (right)
      CFRelease(right);
    if (!equal)
      return false;
  }
  return true;
}
