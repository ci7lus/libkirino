// SPDX-License-Identifier: MPL-2.0
#include <metal_stdlib>
using namespace metal;

struct CaptureSDRParameters {
    float4 coefficients;
    float4 range;
    float4 red, green, blue;
    float2 chromaPhase;
    uint pq;
};

// ITU-T H.273 Table 3, TransferCharacteristics 11.
static float xvYCC_inverse(float value) {
    const float a = 1.09929682680944f, b = 0.018053968510807f;
    float magnitude = abs(value);
    return magnitude < 4.5f * b ? value / 4.5f
        : copysign(pow((magnitude + a - 1.0f) / a, 1.0f / 0.45f), value);
}

// BT.2100 PQ EOTF, normalized to the BT.2408 reference white.
static float3 pq_eotf(float3 value) {
    const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 32.0f;
    const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 128.0f, c3 = 2392.0f / 128.0f;
    float3 p = pow(clamp(value, 0.0f, 1.0f), 1.0f / m2);
    return pow(max(p - c1, 0.0f) / (c2 - c3 * p), 1.0f / m1) * (10000.0f / 203.0f);
}

kernel void capture_sdr_color(texture2d<float, access::read> sourceY [[texture(0)]],
                              texture2d<float, access::sample> sourceUV [[texture(1)]],
                              texture2d<half, access::write> destination [[texture(2)]],
                              constant CaptureSDRParameters &p [[buffer(0)]],
                              constant int2 &origin [[buffer(1)]],
                              uint2 position [[thread_position_in_grid]]) {
    if (position.x >= destination.get_width() || position.y >= destination.get_height()) return;
    int2 last = int2(sourceY.get_width(), sourceY.get_height()) - 1;
    uint2 pixel = uint2(clamp(origin + int2(position), int2(0), last));
    constexpr sampler chroma(coord::pixel, address::clamp_to_edge, filter::linear);
    float2 chromaPosition = (float2(pixel) - p.chromaPhase) * 0.5f + 0.5f;
    float y = (sourceY.read(pixel).r * p.coefficients.w - p.range.x) / p.range.y;
    float2 uv = (sourceUV.sample(chroma, chromaPosition).rg * p.coefficients.w - p.range.z) / p.range.w;
    float r = y + 2.0f * (1.0f - p.coefficients.x) * uv.y;
    float b = y + 2.0f * (1.0f - p.coefficients.y) * uv.x;
    float g = (y - p.coefficients.x * r - p.coefficients.y * b) / p.coefficients.z;
    float3 linear = p.pq ? pq_eotf(float3(r, g, b))
        : float3(xvYCC_inverse(r), xvYCC_inverse(g), xvYCC_inverse(b));
    float3 rgb = float3(dot(p.red.rgb, linear), dot(p.green.rgb, linear), dot(p.blue.rgb, linear));
    if (p.pq) {
        float luminance = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        if (luminance > 0.8f) {
            float knee = luminance - 0.8f;
            rgb *= (0.8f + knee / (1.0f + knee / 0.2f)) / luminance;
        }
    }
    destination.write(half4(half3(rgb), 1), position);
}
