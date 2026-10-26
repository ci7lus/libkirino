/* SPDX-License-Identifier: MPL-2.0 */
#include "api/status_boundary.hpp"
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
  auto primary = kirino::api::boundary([]() -> KirinoStatus { throw std::bad_alloc(); });
  auto metadata =
      kirino::api::boundary([]() -> KirinoStatus { throw kirino::api::Error{KIRINO_LIMIT}; });
  KirinoAppleFailureDetail step{};
  assert(kirino_apple_record_step_failure(primary, metadata, &step) == KIRINO_NO_MEMORY);
  assert(step.primary_status == KIRINO_NO_MEMORY && step.metadata_status == KIRINO_LIMIT);
  metadata = kirino::api::boundary([]() -> KirinoStatus { throw std::bad_alloc(); });
  assert(kirino_apple_record_step_failure(KIRINO_IO_ERROR, metadata, &step) == KIRINO_IO_ERROR);
  assert(step.primary_status == KIRINO_IO_ERROR && step.metadata_status == KIRINO_NO_MEMORY);
  std::cout << "primary and metadata allocation exceptions preserved\n";
  std::cout << "frame allocation status " << status << " CVReturn " << failure.platform_code
            << "\n";
}
