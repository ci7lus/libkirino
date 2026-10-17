// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino_deinterlace.h"
#include <memory>

namespace kd {
class Backend {
public:
  virtual ~Backend() = default;
  virtual KDStatus send(const KDFrame &) = 0;
  virtual KDStatus receive(CVPixelBufferRef *) = 0;
  virtual KDStatus drain() = 0;
};

std::unique_ptr<Backend> make_backend();
} // namespace kd
