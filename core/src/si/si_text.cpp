// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
#include <algorithm>

namespace kirino::analysis {
std::span<const std::byte> bytes(std::span<const uint8_t> input) {
  return {reinterpret_cast<const std::byte *>(input.data()), input.size()};
}

SiTextResult decode_si_text(const uint8_t *input, size_t size) {
  auto value = si::decode_arib(bytes({input, size}), 65536);
  if (value.decode_status == si::TextDecodeStatus::capacity_exceeded)
    throw Limit{};
  SiTextResult result;
  if (!value.utf8.empty())
    result.utf8.assign(reinterpret_cast<const char *>(value.utf8.data()), value.utf8.size());
  result.complete = value.decode_status == si::TextDecodeStatus::decoded;
  result.invalid_count = value.invalid_count;
  if (!result.complete && !result.invalid_count)
    result.invalid_count = 1;
  return result;
}
} // namespace kirino::analysis

namespace kirino::analysis {
KirinoSITextView text_view(const kirino::si::AribString &text) {
  bool complete = text.decode_status == kirino::si::TextDecodeStatus::decoded;
  return {reinterpret_cast<const uint8_t *>(text.raw.data()),
          text.raw.size(),
          reinterpret_cast<const char *>(text.utf8.data()),
          text.utf8.size(),
          complete,
          complete ? text.invalid_count : std::max(size_t(1), text.invalid_count),
          KIRINO_SI_TEXT_ARIB};
}
} // namespace kirino::analysis
