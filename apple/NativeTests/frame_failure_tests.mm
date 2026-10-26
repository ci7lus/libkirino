/* SPDX-License-Identifier: MPL-2.0 */
#include "pixel_buffer.hpp"
#include <cassert>
#include <iostream>

int main() {
  CVPixelBufferRef pixel = nullptr;
  KirinoAppleFailureDetail failure{};
  auto status = kirino::apple::create_pixel_buffer(
      0, 0, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, &pixel, &failure);
  assert(status == KIRINO_NO_MEMORY);
  assert(pixel == nullptr);
  assert(failure.platform_valid);
  assert(failure.platform_domain == KIRINO_APPLE_PLATFORM_CORE_VIDEO);
  assert(failure.platform_code == kCVReturnInvalidArgument);
  assert(failure.primary_status == status);
  std::cout << "frame allocation status " << status << " CVReturn " << failure.platform_code
            << "\n";
}
