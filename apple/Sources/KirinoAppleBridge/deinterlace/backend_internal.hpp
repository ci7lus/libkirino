// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino_deinterlace.h"
#include <memory>

namespace kd {
class Backend {
public:
  virtual ~Backend() = default;
  /* Outputs one accepted send of this order produces. The processor reserves
     * exactly this many intervals; any other emitted count is a failure. */
  virtual unsigned outputs(KDFieldOrder) const noexcept = 0;
  virtual KDStatus send(const KDFrame &) = 0;
  virtual KDStatus receive(CVPixelBufferRef *) = 0;
  virtual KDStatus drain() = 0;
};

/* Called only with a method kd_create accepted. */
std::unique_ptr<Backend> make_backend(const KDMethod &);
} // namespace kd
