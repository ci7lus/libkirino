// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <variant>

namespace kirino::selection {
struct Automatic {};

struct TSSid {
  uint16_t value;
};

struct Canonical {
  KirinoServiceID value;
};

using Intent = std::variant<Automatic, TSSid, Canonical>;

inline Intent parse(KirinoServiceSelector selection) {
  switch (selection.kind) {
  case KIRINO_SERVICE_AUTOMATIC:
    return Automatic{};
  case KIRINO_SERVICE_TS:
    if (selection.value.ts_service_id)
      return TSSid{selection.value.ts_service_id};
    break;
  case KIRINO_SERVICE_CANONICAL:
    if (selection.value.canonical.source.value && selection.value.canonical.value)
      return Canonical{selection.value.canonical};
    break;
  }
  throw api::Error{KIRINO_INVALID_DATA};
}
} // namespace kirino::selection
