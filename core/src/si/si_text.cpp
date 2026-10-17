// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"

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

KirinoSITextView KirinoSISnapshot::text(std::span<const std::byte> raw) {
  auto &stored = texts.emplace_back();
  if (!raw.empty())
    stored.raw.assign(reinterpret_cast<const uint8_t *>(raw.data()),
                      reinterpret_cast<const uint8_t *>(raw.data()) + raw.size());
  auto decoded = kirino::analysis::decode_si_text(stored.raw.data(), stored.raw.size());
  stored.utf8 = std::move(decoded.utf8);
  return {stored.raw.data(),  stored.raw.size(), stored.utf8.data(),
          stored.utf8.size(), decoded.complete,  decoded.invalid_count};
}
