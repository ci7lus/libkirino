// SPDX-License-Identifier: MPL-2.0
#include <metal_stdlib>
using namespace metal;

struct CaptionYUVParameters {
    float4 y;
    float4 cb;
    float4 cr;
    float4 offsets;
    float4 chromaSiting;
};

kernel void caption_luma(texture2d<float, access::read> source [[texture(0)]],
                         texture2d<float, access::read> overlay [[texture(1)]],
                         texture2d<float, access::write> destination [[texture(2)]],
                         constant CaptionYUVParameters &p [[buffer(0)]],
                         uint2 position [[thread_position_in_grid]]) {
    if (position.x >= destination.get_width() || position.y >= destination.get_height()) return;
    float4 caption = overlay.read(position);
    float original = source.read(position).r;
    if (caption.a == 0) {
        destination.write(float4(original), position);
        return;
    }
    float code = original * p.offsets.z * (1 - caption.a)
        + dot(caption.rgb, p.y.rgb) * p.y.a + p.offsets.x * caption.a;
    code = clamp(round(code), 0.0f, p.offsets.w);
    destination.write(float4(code / p.offsets.z), position);
}

kernel void caption_chroma(texture2d<float, access::read> source [[texture(0)]],
                           texture2d<float, access::read> overlay [[texture(1)]],
                           texture2d<float, access::write> destination [[texture(2)]],
                           constant CaptionYUVParameters &p [[buffer(0)]],
                           uint2 position [[thread_position_in_grid]]) {
    if (position.x >= destination.get_width() || position.y >= destination.get_height()) return;
    float4 caption = 0;
    const bool left = p.chromaSiting.x == 0;
    for (int y = 0; y < 2; ++y) {
        for (int x = left ? -1 : 0; x < 2; ++x) {
            int2 pixel = int2(position * 2) + int2(x, y);
            pixel = clamp(pixel, int2(0), int2(overlay.get_width() - 1, overlay.get_height() - 1));
            float weight = left ? (x == 0 ? 0.5f : 0.25f) : 0.5f;
            caption += overlay.read(uint2(pixel)) * weight * 0.5f;
        }
    }
    float2 original = source.read(position).rg;
    if (caption.a == 0) {
        destination.write(float4(original, 0, 0), position);
        return;
    }
    float2 chroma = float2(dot(caption.rgb, p.cb.rgb), dot(caption.rgb, p.cr.rgb));
    float2 code = original * p.offsets.z * (1 - caption.a)
        + chroma * p.cb.a + p.offsets.y * caption.a;
    code = clamp(round(code), 0.0f, p.offsets.w);
    destination.write(float4(code / p.offsets.z, 0, 0), position);
}
