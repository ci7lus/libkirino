// SPDX-License-Identifier: MPL-2.0
#include <metal_stdlib>
using namespace metal;

struct YUVCoding {
    float codeScale;
    float multiplier;
    float maximum;
    uint full;
};

struct HLGToSDRParameters {
    YUVCoding source;
    YUVCoding destination;
};

static float hlg_inverse_oetf(float e) {
    const float a = 0.17883277f, b = 0.28466892f, c = 0.55991073f;
    return e <= 0.5f ? e * e / 3.0f : (exp((e - c) / a) + b) / 12.0f;
}

static float srgb_oetf(float l) {
    return l <= 0.0031308f ? 12.92f * l : 1.055f * pow(l, 1.0f / 2.4f) - 0.055f;
}

// Working-space 1.0 is HLG 75% signal: the BT.2100 OOTF at a 1000 cd/m² nominal
// peak, divided by the 203 cd/m² reference white, which is also CoreImage's scale.
static float3 hlg_to_sdr(float3 signal) {
    float3 scene = float3(hlg_inverse_oetf(signal.r), hlg_inverse_oetf(signal.g),
                          hlg_inverse_oetf(signal.b));
    float ys = dot(scene, float3(0.2627f, 0.6780f, 0.0593f));
    float3 display = scene * (1000.0f / 203.0f) * pow(max(ys, 0.0f), 0.2f);
    const float3x3 bt2020to709 = float3x3(
        float3(1.6604910f, -0.1245505f, -0.0181508f),
        float3(-0.5876411f, 1.1328999f, -0.1005789f),
        float3(-0.0728499f, -0.0083494f, 1.1187297f));
    float3 rgb = bt2020to709 * display;
    float y = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
    if (y > 0.8f) {
        float knee = y - 0.8f;
        rgb *= (0.8f + knee / (1.0f + knee / 0.2f)) / y;
    }
    rgb = clamp(rgb, 0.0f, 1.0f);
    return float3(srgb_oetf(rgb.r), srgb_oetf(rgb.g), srgb_oetf(rgb.b));
}

kernel void hlg_to_sdr(texture2d<float, access::read> sourceY [[texture(0)]],
                       texture2d<float, access::read> sourceUV [[texture(1)]],
                       texture2d<float, access::write> destinationY [[texture(2)]],
                       texture2d<float, access::write> destinationUV [[texture(3)]],
                       constant HLGToSDRParameters &p [[buffer(0)]],
                       uint2 position [[thread_position_in_grid]]) {
    if (position.x >= sourceUV.get_width() || position.y >= sourceUV.get_height()) return;
    const YUVCoding in = p.source, out = p.destination;
    const float lumaOffset = in.full ? 0.0f : 16.0f * in.multiplier;
    const float lumaRange = in.full ? in.maximum : 219.0f * in.multiplier;
    const float chromaRange = in.full ? in.maximum : 224.0f * in.multiplier;
    const float outLumaOffset = out.full ? 0.0f : 16.0f * out.multiplier;
    const float outLumaRange = out.full ? out.maximum : 219.0f * out.multiplier;
    const float outChromaRange = out.full ? out.maximum : 224.0f * out.multiplier;
    float2 chroma =
        (sourceUV.read(position).rg * in.codeScale - 128.0f * in.multiplier) / chromaRange;
    float3 sum = 0;
    float count = 0;
    for (uint dy = 0; dy < 2; ++dy) {
        for (uint dx = 0; dx < 2; ++dx) {
            uint2 pixel = position * 2 + uint2(dx, dy);
            if (pixel.x >= sourceY.get_width() || pixel.y >= sourceY.get_height()) continue;
            float luma = (sourceY.read(pixel).r * in.codeScale - lumaOffset) / lumaRange;
            float r = luma + 2.0f * (1.0f - 0.2627f) * chroma.y;
            float b = luma + 2.0f * (1.0f - 0.0593f) * chroma.x;
            float g = (luma - 0.2627f * r - 0.0593f * b) / 0.6780f;
            float3 mapped = hlg_to_sdr(max(float3(r, g, b), 0.0f));
            float code =
                dot(mapped, float3(0.2126f, 0.7152f, 0.0722f)) * outLumaRange + outLumaOffset;
            destinationY.write(float4(clamp(round(code), 0.0f, out.maximum) / out.codeScale), pixel);
            sum += mapped;
            count += 1;
        }
    }
    float3 average = sum / count;
    float y = dot(average, float3(0.2126f, 0.7152f, 0.0722f));
    float2 difference = float2((average.b - y) / (2.0f * (1.0f - 0.0722f)),
                               (average.r - y) / (2.0f * (1.0f - 0.2126f)));
    float2 code = clamp(
        round(difference * outChromaRange + 128.0f * out.multiplier), 0.0f, out.maximum);
    destinationUV.write(float4(code / out.codeScale, 0, 0), position);
}
