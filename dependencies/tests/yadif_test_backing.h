// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <CoreVideo/CoreVideo.h>

#define KIRINO_YADIF_TEST_BACKING CFSTR("kirino.yadif.test.backing")

#ifdef KIRINO_YADIF_VIDEOTOOLBOX_TEST_INJECTION
#include "libavfilter/metal/utils.h"

// Only the test filter sees these redirects. Keep the input pointer and all
// window comparisons intact, but let both CoreVideo operations see a new image.
static CVPixelBufferRef copy_test_backing(CVPixelBufferRef input) {
  CVPixelBufferRef backing =
      (CVPixelBufferRef)CVBufferCopyAttachment(input, KIRINO_YADIF_TEST_BACKING, NULL);
  return backing ? backing : CVPixelBufferRetain(input);
}

static inline IOSurfaceRef test_input_surface(CVPixelBufferRef input) {
  CVPixelBufferRef backing = copy_test_backing(input);
  IOSurfaceRef surface = CVPixelBufferGetIOSurface(backing);
  CVPixelBufferRelease(backing);
  return surface;
}

static inline CVMetalTextureRef test_input_texture(void *ctx, CVMetalTextureCacheRef cache,
                                                   CVPixelBufferRef input, int plane,
                                                   MTLPixelFormat format) {
  CVPixelBufferRef backing = copy_test_backing(input);
  CVMetalTextureRef texture = ff_metal_texture_from_pixbuf(ctx, cache, backing, plane, format);
  CVPixelBufferRelease(backing);
  return texture;
}

#define CVPixelBufferGetIOSurface test_input_surface
#define ff_metal_texture_from_pixbuf test_input_texture
#endif
