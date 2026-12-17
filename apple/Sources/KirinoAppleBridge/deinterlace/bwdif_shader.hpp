// SPDX-License-Identifier: MPL-2.0
#pragma once

namespace kd {
inline constexpr char bwdif_source[] = R"msl(
#include <metal_stdlib>
using namespace metal;

// Keep all interpolation and motion bounds in the original 8-bit code space.
// The vertical estimate uses 13 fractional bits. In areas with little temporal
// variation, combine the field's low frequencies with detail from its neighbors
// using 15 fractional bits. Round down only after combining the contributions.
template<typename Reader>
inline int interpolate(thread const Reader &image, int y, int height,
                       bool second, bool hasPrevious, bool hasNext) {
    if (y < 0 || y >= height) return 0;
    if (height == 1 || (!hasPrevious && !hasNext && !second)) return image.read(0, y);

    const int edge = min(y, height - 1 - y);
    const int above = y == 0 ? 1 : y - 1;
    const int below = y == height - 1 ? y - 1 : y + 1;
    const int top = image.read(0, above);
    const int bottom = image.read(0, below);
    const int sum = top + bottom;
    if (second ? !hasNext : !hasPrevious) {
        const int outerTop = y >= 3 ? image.read(0, y - 3) : bottom;
        const int outerBottom = y < height - 3 ? image.read(0, y + 3) : top;
        return clamp((4096 * sum + 981 * (sum - outerTop - outerBottom)) >> 13, 0, 255);
    }

    const int other = second ? 1 : -1;
    const int own = image.read(0, y);
    const int adjacent = image.read(other, y);
    const int change = abs(own - adjacent);
    const int mean = (own + adjacent) / 2;
    const int before = hasPrevious ? abs(image.read(-1, above) - top) + abs(image.read(-1, below) - bottom) : 0;
    const int after = hasNext ? abs(image.read(1, above) - top) + abs(image.read(1, below) - bottom) : 0;
    int radius = max(change, max(before, after)) / 2;
    if (radius == 0) return mean;

    int estimate = sum / 2;
    if (edge >= 2) {
        const int upper = image.read(0, y - 2) + image.read(other, y - 2);
        const int lower = image.read(0, y + 2) + image.read(other, y + 2);
        const int rise = max(top - upper / 2, bottom - lower / 2);
        const int fall = max(upper / 2 - top, lower / 2 - bottom);
        radius = max(radius, min(min(top, bottom) - mean, rise));
        radius = max(radius, min(mean - max(top, bottom), fall));
        if (edge >= 4) {
            const int detail = sum - image.read(0, y - 3) - image.read(0, y + 3);
            const int verticalChange = abs(top - bottom);
            if (change < verticalChange) {
                const int twice = 2 * (own + adjacent);
                const int nearContrast = twice - upper - lower;
                const int farContrast = twice - image.read(0, y - 4) - image.read(other, y - 4)
                                             - image.read(0, y + 4) - image.read(other, y + 4);
                estimate = (16384 * sum + 852 * detail + 3801 * nearContrast - 1016 * farContrast) >> 15;
            } else {
                estimate = (4096 * sum + 981 * detail) >> 13;
            }
        }
    }
    return clamp(estimate, max(0, mean - radius), min(255, mean + radius));
}

struct Window {
    texture2d<float, access::read> previous, current, next;
    uint x, channel;

    int read(int delta, int y) const {
        uint2 p(x, y);
        float4 sample = delta == 0 ? current.read(p)
                      : delta < 0 ? previous.read(p) : next.read(p);
        return int(sample[channel] * 255.0f + 0.5f);
    }
};

kernel void field_image(texture2d<float, access::read> previous [[texture(0)]],
                        texture2d<float, access::read> current [[texture(1)]],
                        texture2d<float, access::read> next [[texture(2)]],
                        texture2d<float, access::write> output [[texture(3)]],
                        constant uint4 &field [[buffer(0)]],
                        uint2 p [[thread_position_in_grid]]) {
    if (p.x >= output.get_width() || p.y >= output.get_height()) return;
    if ((p.y & 1u) == field.x) {
        output.write(current.read(p), p);
        return;
    }
    float4 result(0.0f);
    for (uint c = 0; c < field.w; ++c) {
        Window image{previous, current, next, p.x, c};
        int code = interpolate(image, int(p.y), int(output.get_height()),
                               field.y != 0, (field.z & 1u) != 0, (field.z & 2u) != 0);
        result[c] = float(code) / 255.0f;
    }
    output.write(result, p);
}

struct PlanarWindow {
    device const uchar *previous;
    device const uchar *current;
    device const uchar *next;
    uint offset, width;

    int read(int delta, int y) const {
        const uint i = offset + width * y;
        return int((delta == 0 ? current : delta < 0 ? previous : next)[i]);
    }
};

kernel void planar_field_image(device const uchar *previous [[buffer(1)]],
                               device const uchar *current [[buffer(2)]],
                               device const uchar *next [[buffer(3)]],
                               texture2d<float, access::write> output [[texture(3)]],
                               constant uint4 &field [[buffer(0)]],
                               uint2 p [[thread_position_in_grid]]) {
    const uint width = output.get_width(), height = output.get_height();
    if (p.x >= width || p.y >= height) return;
    float4 result(0.0f);
    for (uint c = 0; c < field.w; ++c) {
        // One luma plane followed by two quarter-sized chroma planes.
        const uint base = field.w == 1 ? 0 : (4 + c) * width * height;
        PlanarWindow image{previous, current, next, base + p.x, width};
        const int code = field.x == 2 || (p.y & 1u) == field.x
                       ? image.read(0, p.y)
                       : interpolate(image, int(p.y), int(height), field.y != 0,
                                     (field.z & 1u) != 0, (field.z & 2u) != 0);
        result[c] = float(code) / 255.0f;
    }
    output.write(result, p);
}
)msl";
} // namespace kd
