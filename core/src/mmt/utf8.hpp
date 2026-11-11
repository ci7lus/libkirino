// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <string_view>

namespace kirino::mmt {
inline size_t invalid_utf8(std::string_view value) {
  size_t invalid = value.starts_with("\xef\xbb\xbf") ? 1 : 0;
  for (size_t i = 0; i < value.size();) {
    const auto first = uint8_t(value[i]);
    if (first < 0x80) {
      ++i;
      continue;
    }
    const size_t length = first >= 0xc2 && first <= 0xdf   ? 2
                          : first >= 0xe0 && first <= 0xef ? 3
                          : first >= 0xf0 && first <= 0xf4 ? 4
                                                           : 0;
    bool valid = length && length <= value.size() - i;
    for (size_t n = 1; valid && n < length; ++n)
      valid = (uint8_t(value[i + n]) & 0xc0) == 0x80;
    if (valid) {
      const auto second = uint8_t(value[i + 1]);
      valid = !(first == 0xe0 && second < 0xa0) && !(first == 0xed && second >= 0xa0) &&
              !(first == 0xf0 && second < 0x90) && !(first == 0xf4 && second >= 0x90);
    }
    if (valid)
      i += length;
    else {
      ++invalid;
      ++i;
    }
  }
  return invalid;
}
} // namespace kirino::mmt
