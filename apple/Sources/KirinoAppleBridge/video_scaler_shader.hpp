// SPDX-License-Identifier: MPL-2.0
#pragma once
inline constexpr const char *kirino_video_scale_shader = R"metal(
#include <metal_stdlib>
using namespace metal;
struct ScaleParameters {
  float2 inputSize, outputSize, sourcePhase;
  float packingScale, maximumCode;
  uint chroma;
};
kernel void scale_yuv(texture2d<float, access::sample> source [[texture(0)]],
                      texture2d<float, access::write> output [[texture(1)]],
                      constant ScaleParameters &p [[buffer(0)]],
                      uint2 pos [[thread_position_in_grid]]) {
  if (pos.x >= output.get_width() || pos.y >= output.get_height()) return;
  constexpr sampler linearSampler(coord::normalized, address::clamp_to_edge, filter::linear);
  float2 inputIndex;
  if (p.chroma) {
    float2 luma = (float2(pos) * 2.0f + 1.0f) * p.inputSize / p.outputSize - 0.5f;
    inputIndex = (luma - p.sourcePhase) / 2.0f;
  } else {
    inputIndex = (float2(pos) + 0.5f) * p.inputSize / p.outputSize - 0.5f;
  }
  float2 uv = (inputIndex + 0.5f) / float2(source.get_width(), source.get_height());
  float4 code = clamp(round(source.sample(linearSampler, uv) * p.packingScale),
                      0.0f, p.maximumCode);
  output.write(code / p.packingScale, pos);
}
)metal";
