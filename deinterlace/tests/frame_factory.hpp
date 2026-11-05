// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino_deinterlace.h"
#include <memory>
#include <vector>
using OwnedOutput = std::unique_ptr<KDOutput, decltype(&kd_output_release)>;
KDFrame make_frame(size_t width, size_t height, CMTime pts, CMTime duration, KDFieldOrder order,
                   OSType format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
std::vector<OwnedOutput> drain_outputs(KDProcessor *);
std::vector<OwnedOutput> collect(const std::vector<KDFrame> &, const KDConfig * = nullptr);
bool same_color_and_geometry(CVPixelBufferRef, CVPixelBufferRef);
