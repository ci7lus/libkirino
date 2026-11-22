// SPDX-License-Identifier: MPL-2.0
#include <metal_stdlib>
using namespace metal;

struct CaptionYUVParameters {
    float4 y;
    float4 cb;
    float4 cr;
    float4 offsets;
    float4 layout;
    float4 red;
    float4 green;
    float4 blue;
};

static float srgb_eotf(float v) {
    return v <= 0.04045f ? v / 12.92f : pow((v + 0.055f) / 1.055f, 2.4f);
}

static float srgb_oetf(float l) {
    return l <= 0.0031308f ? 12.92f * l : 1.055f * pow(l, 1.0f / 2.4f) - 0.055f;
}

static float hlg_oetf(float e) {
    const float a = 0.17883277f, b = 0.28466892f, c = 0.55991073f;
    return e <= 1.0f / 12.0f ? sqrt(3.0f * e) : a * log(12.0f * e - b) + c;
}

static float3 pq_inverse_eotf(float3 light) {
    const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 32.0f;
    const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 128.0f, c3 = 2392.0f / 128.0f;
    float3 lm = pow(light, m1);
    return pow((c1 + c2 * lm) / (1.0f + c3 * lm), m2);
}

// Caption texels are premultiplied sRGB. The result is premultiplied in the video's R'G'B'.
static float4 caption_signal(float4 caption, constant CaptionYUVParameters &p) {
    const uint transfer = uint(p.layout.w);
    if (transfer == 0 || caption.a == 0) return caption;
    float3 encoded = caption.rgb / caption.a;
    float3 light = float3(srgb_eotf(encoded.r), srgb_eotf(encoded.g), srgb_eotf(encoded.b));
    light = max(float3(dot(p.red.rgb, light), dot(p.green.rgb, light), dot(p.blue.rgb, light)), 0.0f);
    float3 signal;
    if (transfer == 3) {
        signal = pq_inverse_eotf(light * (203.0f / 10000.0f));
    } else if (transfer == 2) {
        // Caption white is the BT.2408 reference white, 203 of the 1000 cd/m² nominal peak
        // that the HLG image capture also uses. The BT.2100 inverse OOTF with γ = 1.2 is
        // scene = display · Yd^((1 − γ) / γ).
        float3 display = light * (203.0f / 1000.0f);
        float yd = dot(display, float3(0.2627f, 0.6780f, 0.0593f));
        float3 scene = yd > 0 ? display * pow(yd, -1.0f / 6.0f) : float3(0);
        signal = float3(hlg_oetf(scene.r), hlg_oetf(scene.g), hlg_oetf(scene.b));
    } else {
        signal = float3(srgb_oetf(light.r), srgb_oetf(light.g), srgb_oetf(light.b));
    }
    return float4(signal * caption.a, caption.a);
}

kernel void caption_luma(texture2d<float, access::read> source [[texture(0)]],
                         texture2d<float, access::read> overlay [[texture(1)]],
                         texture2d<float, access::write> destination [[texture(2)]],
                         constant CaptionYUVParameters &p [[buffer(0)]],
                         uint2 position [[thread_position_in_grid]]) {
    if (position.x >= destination.get_width() || position.y >= destination.get_height()) return;
    float4 caption = caption_signal(overlay.read(position), p);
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

// A sample sited between two luma pixels averages them; one sited on a luma pixel takes
// the [1 2 1] / 4 triangle around it.
static float chroma_tap(float phase, int offset) {
    if (phase == 0.5f) return offset == 0 || offset == 1 ? 0.5f : 0.0f;
    int distance = abs(offset - int(phase));
    return distance == 0 ? 0.5f : distance == 1 ? 0.25f : 0.0f;
}

kernel void caption_chroma(texture2d<float, access::read> source [[texture(0)]],
                           texture2d<float, access::read> overlay [[texture(1)]],
                           texture2d<float, access::write> destination [[texture(2)]],
                           constant CaptionYUVParameters &p [[buffer(0)]],
                           uint2 position [[thread_position_in_grid]]) {
    if (position.x >= destination.get_width() || position.y >= destination.get_height()) return;
    const int2 last = int2(overlay.get_width(), overlay.get_height()) - 1;
    float4 caption = 0;
    for (int y = -1; y <= 2; ++y) {
        float vertical = chroma_tap(p.layout.y, y);
        if (vertical == 0) continue;
        for (int x = -1; x <= 2; ++x) {
            float horizontal = chroma_tap(p.layout.x, x);
            if (horizontal == 0) continue;
            int2 pixel = clamp(int2(position * 2) + int2(x, y), int2(0), last);
            caption += caption_signal(overlay.read(uint2(pixel)), p) * horizontal * vertical;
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
