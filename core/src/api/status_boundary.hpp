// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/types.h"
#include <new>

namespace kirino::api {
struct Error {
  KirinoStatus status;
};

template <class F, class Cleanup> KirinoStatus boundary(F &&run, Cleanup &&cleanup) noexcept {
  KirinoStatus status = KIRINO_OK;
  static_assert(noexcept(cleanup(status)));
  try {
    return run();
  } catch (const Error &error) {
    status = error.status;
  } catch (const std::bad_alloc &) {
    status = KIRINO_NO_MEMORY;
  } catch (...) {
    status = KIRINO_INVALID_DATA;
  }
  cleanup(status);
  return status;
}

template <class F> KirinoStatus boundary(F &&run) noexcept {
  return boundary(static_cast<F &&>(run), [](KirinoStatus) noexcept {});
}
} // namespace kirino::api
