// SPDX-License-Identifier: MPL-2.0
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdint.h>
#include <stdio.h>

typedef struct {
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
} ClampInput;

typedef struct {
  int32_t x;
  int32_t y;
} ClampOutput;

typedef struct {
  ClampInput input;
  ClampOutput expected;
} ClampCase;

static const ClampCase cases[] = {
    {{-1, -1, 0, 3}, {0, 0}}, {{2, 2, 3, 0}, {0, 0}},   {{-7, -5, 4, 1}, {0, 0}},
    {{9, 8, 4, 1}, {3, 0}},   {{-3, -2, 4, 2}, {0, 0}}, {{8, -1, 4, 2}, {3, 1}},
    {{2, 3, 4, 2}, {2, 1}},   {{-1, -2, 3, 3}, {0, 0}}, {{4, -1, 3, 3}, {2, 1}},
    {{1, 4, 3, 3}, {1, 2}},   {{8, 7, 3, 3}, {2, 1}},   {{-1, 5, 1, 3}, {0, 1}},
};

int main(int argc, const char *argv[]) {
  if (argc != 3) {
    fprintf(stderr, "usage: coordinate_test <test.metallib> <production.metallib>\n");
    return 2;
  }

  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      fprintf(stderr, "Metal device unavailable\n");
      return 1;
    }

    NSURL *libraryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]]];
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:libraryURL error:&error];
    if (!library) {
      fprintf(stderr, "Metal library load failed: %s\n", error.localizedDescription.UTF8String);
      return 1;
    }
    NSURL *productionURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]];
    id<MTLLibrary> production = [device newLibraryWithURL:productionURL error:&error];
    if (!production || ![production.functionNames containsObject:@"deint"] ||
        [production.functionNames containsObject:@"kirino_yadif_test_clamp_coordinates"]) {
      fprintf(stderr, "production Metal library is invalid or exposes the test kernel\n");
      return 1;
    }
    puts("production Metal library has no test kernel");

    id<MTLFunction> function = [library newFunctionWithName:@"kirino_yadif_test_clamp_coordinates"];
    if (!function) {
      fprintf(stderr, "test kernel missing from Metal library\n");
      return 1;
    }

    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function
                                                                                 error:&error];
    if (!pipeline) {
      fprintf(stderr, "Metal test pipeline creation failed: %s\n",
              error.localizedDescription.UTF8String);
      return 1;
    }

    const NSUInteger count = sizeof(cases) / sizeof(cases[0]);
    ClampInput inputs[sizeof(cases) / sizeof(cases[0])];
    ClampOutput expected[sizeof(cases) / sizeof(cases[0])];
    for (NSUInteger index = 0; index < count; index++) {
      inputs[index] = cases[index].input;
      expected[index] = cases[index].expected;
    }

    id<MTLBuffer> inputBuffer = [device newBufferWithBytes:inputs
                                                    length:sizeof(inputs)
                                                   options:MTLResourceStorageModeShared];
    id<MTLBuffer> outputBuffer = [device newBufferWithLength:sizeof(ClampOutput) * count
                                                     options:MTLResourceStorageModeShared];
    if (!inputBuffer || !outputBuffer) {
      fprintf(stderr, "Metal test buffer allocation failed\n");
      return 1;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commandBuffer computeCommandEncoder];
    if (!queue || !commandBuffer || !encoder) {
      fprintf(stderr, "Metal test command resources unavailable\n");
      return 1;
    }

    uint32_t count32 = (uint32_t)count;
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:inputBuffer offset:0 atIndex:0];
    [encoder setBuffer:outputBuffer offset:0 atIndex:1];
    [encoder setBytes:&count32 length:sizeof(count32) atIndex:2];
    [encoder dispatchThreadgroups:MTLSizeMake((count + 7) / 8, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [encoder endEncoding];
    [commandBuffer commit];
    [commandBuffer waitUntilCompleted];
    if (commandBuffer.status != MTLCommandBufferStatusCompleted || commandBuffer.error) {
      fprintf(stderr, "Metal coordinate test command failed: %s\n",
              commandBuffer.error.localizedDescription.UTF8String ?: "no NSError");
      return 1;
    }

    const ClampOutput *actual = (const ClampOutput *)outputBuffer.contents;
    NSUInteger failures = 0;
    for (NSUInteger index = 0; index < count; index++) {
      if (actual[index].x != expected[index].x || actual[index].y != expected[index].y) {
        fprintf(stderr, "case %lu: got (%d,%d), expected (%d,%d)\n", (unsigned long)index,
                actual[index].x, actual[index].y, expected[index].x, expected[index].y);
        failures++;
      }
    }
    if (failures)
      return 1;

    printf("Metal YADIF coordinate helper: %lu explicit cases passed\n", (unsigned long)count);
  }
  return 0;
}
