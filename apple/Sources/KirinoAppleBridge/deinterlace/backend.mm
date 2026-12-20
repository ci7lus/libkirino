// SPDX-License-Identifier: MPL-2.0
#include "backend_internal.hpp"
#include <stdexcept>

namespace kd {
CFDictionaryRef copy_signature(CVPixelBufferRef buffer) {
  auto values = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                          &kCFTypeDictionaryValueCallBacks);
  if (!values)
    throw std::bad_alloc();
  for (auto key : {kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
                   kCVImageBufferTransferFunctionKey, kCVImageBufferPixelAspectRatioKey,
                   kCVImageBufferCleanApertureKey, kCVImageBufferChromaLocationTopFieldKey,
                   kCVImageBufferChromaLocationBottomFieldKey}) {
    auto value = CVBufferCopyAttachment(buffer, key, nullptr);
    if (value) {
      CFDictionarySetValue(values, key, value);
      CFRelease(value);
    }
  }
  return values;
}

std::unique_ptr<Backend> make_backend(const KDMethod &method) {
  switch (method.algorithm) {
  case KD_ALGORITHM_YADIF:
    return make_yadif(method.rate);
  case KD_ALGORITHM_BWDIF:
    return make_bwdif(method.rate);
  }
  throw std::logic_error("unaccepted KD algorithm");
}
} // namespace kd
