// SPDX-License-Identifier: MPL-2.0
#include "arib_gaiji_table.hpp"
#include "detail/section_crc.hpp"
#include "detail/table_parser.hpp"
#include "si_work.hpp"

#include <algorithm>
#include <cstring>
#include <string>

#if __has_include(<iconv.h>)
#include <iconv.h>
#define KIRINO_HAS_ICONV 1
#else
#define KIRINO_HAS_ICONV 0
#endif
#include <limits>
#include <new>
#include <utility>

namespace kirino::si {
namespace {

std::uint8_t u8(std::byte v) noexcept { return std::to_integer<std::uint8_t>(v); }

std::uint16_t u16(const std::byte *p) noexcept {
  return static_cast<std::uint16_t>((u8(p[0]) << 8u) | u8(p[1]));
}

bool bcd(std::uint8_t v, std::uint8_t &out) noexcept {
  const auto hi = static_cast<std::uint8_t>(v >> 4u);
  const auto lo = static_cast<std::uint8_t>(v & 0x0fu);
  if (hi > 9 || lo > 9)
    return false;
  out = static_cast<std::uint8_t>(hi * 10u + lo);
  return true;
}

bool all_ff(const std::byte *p, std::size_t n) noexcept {
  for (std::size_t i = 0; i < n; ++i)
    if (u8(p[i]) != 0xffu)
      return false;
  return true;
}

bool copy_bytes(std::vector<std::byte> &out, const std::byte *p, std::size_t n, std::size_t cap) {
  if (n > cap)
    return false;
  out.assign(p, p + n);
  return true;
}

namespace {

enum class AribSet : std::uint8_t {
  kanji1,
  kanji2,
  ascii,
  hiragana,
  katakana,
  additional,
  drcs0,
  drcs1,
  drcs2,
  drcs3,
  drcs4,
  drcs5,
  drcs6,
  drcs7,
  drcs8,
  drcs9,
  drcs10,
  drcs11,
  drcs12,
  drcs13,
  drcs14,
  drcs15,
  macro,
  unknown
};

static bool is_drcs(AribSet set) noexcept {
  const auto value = static_cast<std::uint8_t>(set);
  return value >= static_cast<std::uint8_t>(AribSet::drcs0) &&
         value <= static_cast<std::uint8_t>(AribSet::drcs15);
}

static bool append_utf8(std::vector<std::byte> &out, std::uint32_t cp, std::size_t cap) noexcept {
  std::array<std::byte, 4> encoded{};
  std::size_t n = 0;
  if (cp <= 0x7f) {
    encoded[0] = std::byte{static_cast<unsigned char>(cp)};
    n = 1;
  } else if (cp <= 0x7ff) {
    encoded[0] = std::byte{static_cast<unsigned char>(0xc0 | (cp >> 6))};
    encoded[1] = std::byte{static_cast<unsigned char>(0x80 | (cp & 0x3f))};
    n = 2;
  } else if (cp <= 0xffff) {
    encoded[0] = std::byte{static_cast<unsigned char>(0xe0 | (cp >> 12))};
    encoded[1] = std::byte{static_cast<unsigned char>(0x80 | ((cp >> 6) & 0x3f))};
    encoded[2] = std::byte{static_cast<unsigned char>(0x80 | (cp & 0x3f))};
    n = 3;
  } else if (cp <= 0x10ffff) {
    encoded[0] = std::byte{static_cast<unsigned char>(0xf0 | (cp >> 18))};
    encoded[1] = std::byte{static_cast<unsigned char>(0x80 | ((cp >> 12) & 0x3f))};
    encoded[2] = std::byte{static_cast<unsigned char>(0x80 | ((cp >> 6) & 0x3f))};
    encoded[3] = std::byte{static_cast<unsigned char>(0x80 | (cp & 0x3f))};
    n = 4;
  } else
    return false;
  if (n > cap || out.size() > cap - n)
    return false;
  out.insert(out.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(n));
  return true;
}

static std::uint32_t hira_codepoint(std::uint8_t value) noexcept {
  // ARIB STD-B24 Table 7-7, indexed by the 7-bit row/cell value.
  static constexpr std::uint32_t table[] = {
      0x3041, 0x3042, 0x3043, 0x3044, 0x3045, 0x3046, 0x3047, 0x3048, 0x3049, 0x304a, 0x304b,
      0x304c, 0x304d, 0x304e, 0x304f, 0x3050, 0x3051, 0x3052, 0x3053, 0x3054, 0x3055, 0x3056,
      0x3057, 0x3058, 0x3059, 0x305a, 0x305b, 0x305c, 0x305d, 0x305e, 0x305f, 0x3060, 0x3061,
      0x3062, 0x3063, 0x3064, 0x3065, 0x3066, 0x3067, 0x3068, 0x3069, 0x306a, 0x306b, 0x306c,
      0x306d, 0x306e, 0x306f, 0x3070, 0x3071, 0x3072, 0x3073, 0x3074, 0x3075, 0x3076, 0x3077,
      0x3078, 0x3079, 0x307a, 0x307b, 0x307c, 0x307d, 0x307e, 0x307f, 0x3080, 0x3081, 0x3082,
      0x3083, 0x3084, 0x3085, 0x3086, 0x3087, 0x3088, 0x3089, 0x308a, 0x308b, 0x308c, 0x308d,
      0x308e, 0x308f, 0x3090, 0x3091, 0x3092, 0x3093, 0x0000, 0x0000, 0x0000, 0x309d, 0x309e,
      0x30fc, 0x3002, 0x300c, 0x300d, 0x3001, 0x30fb};
  const auto index = static_cast<std::size_t>(value - 0x21);
  return index < std::size(table) ? table[index] : 0;
}

static std::uint32_t kata_codepoint(std::uint8_t value) noexcept {
  // ARIB STD-B24 Table 7-6, indexed by the 7-bit row/cell value.
  static constexpr std::uint32_t table[] = {
      0x30a1, 0x30a2, 0x30a3, 0x30a4, 0x30a5, 0x30a6, 0x30a7, 0x30a8, 0x30a9, 0x30aa, 0x30ab,
      0x30ac, 0x30ad, 0x30ae, 0x30af, 0x30b0, 0x30b1, 0x30b2, 0x30b3, 0x30b4, 0x30b5, 0x30b6,
      0x30b7, 0x30b8, 0x30b9, 0x30ba, 0x30bb, 0x30bc, 0x30bd, 0x30be, 0x30bf, 0x30c0, 0x30c1,
      0x30c2, 0x30c3, 0x30c4, 0x30c5, 0x30c6, 0x30c7, 0x30c8, 0x30c9, 0x30ca, 0x30cb, 0x30cc,
      0x30cd, 0x30ce, 0x30cf, 0x30d0, 0x30d1, 0x30d2, 0x30d3, 0x30d4, 0x30d5, 0x30d6, 0x30d7,
      0x30d8, 0x30d9, 0x30da, 0x30db, 0x30dc, 0x30dd, 0x30de, 0x30df, 0x30e0, 0x30e1, 0x30e2,
      0x30e3, 0x30e4, 0x30e5, 0x30e6, 0x30e7, 0x30e8, 0x30e9, 0x30ea, 0x30eb, 0x30ec, 0x30ed,
      0x30ee, 0x30ef, 0x30f0, 0x30f1, 0x30f2, 0x30f3, 0x30f4, 0x30f5, 0x30f6, 0x30fd, 0x30fe,
      0x30fc, 0x3002, 0x300c, 0x300d, 0x3001, 0x30fb};
  const auto index = static_cast<std::size_t>(value - 0x21);
  return index < std::size(table) ? table[index] : 0;
}

static std::optional<std::uint32_t> additional_symbol(std::uint8_t first,
                                                      std::uint8_t second) noexcept {
  // ARIB STD-B24 Table 7-19 / the fixed MIT reference table.  Entries are
  // Unicode scalars (including supplementary and PUA scalars), never an
  // ASCII bracketed presentation string.
  const auto scalar = detail::arib_gaiji_lookup(first, second);
  return scalar == 0 ? std::nullopt : std::optional<std::uint32_t>{scalar};
}

static std::optional<std::uint32_t> one_byte_codepoint(AribSet set, std::uint8_t value,
                                                       bool medium_size) noexcept {
  switch (set) {
  case AribSet::ascii:
    if (value < 0x21 || value > 0x7e)
      return std::nullopt;
    // ARIB's alphanumeric set follows JIS X 0201: 0x5c is YEN SIGN.
    // Preserve JIS X 0201's OVER LINE cell as U+203E/U+FFE3 according to
    // the requested presentation width (B24 Table 7-5).
    if (medium_size) {
      if (value == 0x5c)
        return std::optional<std::uint32_t>{0x00a5u};
      if (value == 0x7e)
        return std::optional<std::uint32_t>{0x203eu};
      return std::optional<std::uint32_t>{value};
    }
    // The default NSZ state is one standard (full-width) character cell.
    // Use the Unicode compatibility forms so the decoded value preserves
    // the source's presentation width rather than collapsing it to ASCII.
    if (value == 0x5c)
      return std::optional<std::uint32_t>{0xffe5u};
    if (value == 0x7e)
      return std::optional<std::uint32_t>{0xffe3u};
    return std::optional<std::uint32_t>{static_cast<std::uint32_t>(value) + 0xfee0u};
  case AribSet::hiragana: {
    const auto cp = hira_codepoint(value);
    return cp ? std::optional<std::uint32_t>{cp} : std::nullopt;
  }
  case AribSet::katakana: {
    const auto cp = kata_codepoint(value);
    return cp ? std::optional<std::uint32_t>{cp} : std::nullopt;
  }
  default:
    return std::nullopt;
  }
}

static std::optional<std::string> iconv_jis(std::uint8_t first, std::uint8_t second,
                                            AribSet set) noexcept {
#if KIRINO_HAS_ICONV
  iconv_t cd = iconv_open("UTF-8", "EUC-JIS-2004");
  if (cd == reinterpret_cast<iconv_t>(-1))
    return std::nullopt;
  char input[3]{};
  std::size_t input_len = 0;
  if (set == AribSet::kanji1) {
    input[0] = static_cast<char>(first | 0x80);
    input[1] = static_cast<char>(second | 0x80);
    input_len = 2;
  } else {
    input[0] = static_cast<char>(0x8f);
    input[1] = static_cast<char>(first | 0x80);
    input[2] = static_cast<char>(second | 0x80);
    input_len = 3;
  }
  char output[8]{};
  char *in = input;
  char *out = output;
  std::size_t in_left = input_len, out_left = sizeof(output);
  const auto result = iconv(cd, &in, &in_left, &out, &out_left);
  iconv_close(cd);
  if (result == static_cast<std::size_t>(-1) || in_left != 0)
    return std::nullopt;
  return std::string(output, sizeof(output) - out_left);
#else
  (void)first;
  (void)second;
  (void)set;
  return std::nullopt;
#endif
}

static std::optional<std::uint32_t> kanji1_medium_codepoint(std::uint8_t first,
                                                            std::uint8_t second) noexcept {
  // TR-B14 permits MSZ for the alphanumeric cells in Kanji set 1 row 3.
  // B24 table 7-4(1)(2) defines the whole 3rd row as the MSZ-eligible
  // two-byte English/symbol set; use the same width mapping as 1-byte
  // alphanumeric cells, including YEN SIGN and OVER LINE.
  if (first == 0x23 && second >= 0x21 && second <= 0x7e)
    return one_byte_codepoint(AribSet::ascii, second, true);
  // The first Kanji cell is the full-width space and is also MSZ-eligible.
  if (first == 0x21 && second == 0x21)
    return 0x20u;
  return std::nullopt;
}

} // namespace

constexpr unsigned kMaxAribFallbackDepth = 8;

AribString decode_arib_impl(std::span<const std::byte> bytes, std::size_t max_utf8_bytes,
                            unsigned fallback_depth = 0) noexcept {
  kirino::analysis::count_work(kirino::analysis::Work::text_decode);
  AribString value;
  try {
    value.raw.assign(bytes.begin(), bytes.end());
    if (fallback_depth >= kMaxAribFallbackDepth) {
      value.decode_status = TextDecodeStatus::unsupported;
      return value;
    }
    if (bytes.empty()) {
      value.decode_status = TextDecodeStatus::decoded;
      return value;
    }
    AribSet sets[4]{AribSet::kanji1, AribSet::ascii, AribSet::hiragana, AribSet::katakana};
    std::uint8_t gl = 0, gr = 2;
    std::size_t pos = 0;
    bool presentation_loss = false;
    bool fallback_pending = false;
    bool macro_capture = false;
    bool medium_size = false; // NSZ (standard/full-width) is the initial state.
    const auto fail = [&](TextDecodeStatus status) {
      if (status == TextDecodeStatus::malformed || status == TextDecodeStatus::unsupported)
        ++value.invalid_count;
      value.utf8.clear();
      value.decode_status = status;
      return value;
    };
    const auto decode_set = [&](AribSet set, std::uint8_t first,
                                bool right) -> std::optional<TextDecodeStatus> {
      if (set == AribSet::ascii || set == AribSet::hiragana || set == AribSet::katakana) {
        const auto cp = one_byte_codepoint(set, first, medium_size);
        if (!cp)
          return TextDecodeStatus::unsupported;
        if (!append_utf8(value.utf8, *cp, max_utf8_bytes))
          return TextDecodeStatus::capacity_exceeded;
        return std::nullopt;
      }
      std::uint8_t raw_second = 0;
      if (set == AribSet::kanji1 || set == AribSet::kanji2 || set == AribSet::additional ||
          set == AribSet::drcs0) {
        if (pos >= bytes.size())
          return TextDecodeStatus::malformed;
        raw_second = std::to_integer<std::uint8_t>(bytes[pos++]);
        if (right ? (raw_second < 0xa1 || raw_second > 0xfe)
                  : (raw_second < 0x21 || raw_second > 0x7e))
          return TextDecodeStatus::malformed;
      }
      const auto second = static_cast<std::uint8_t>(raw_second & 0x7f);
      if (set == AribSet::additional) {
        const auto cp = additional_symbol(first, second);
        if (!cp)
          return TextDecodeStatus::unsupported;
        if (!append_utf8(value.utf8, *cp, max_utf8_bytes))
          return TextDecodeStatus::capacity_exceeded;
        return std::nullopt;
      }
      if (is_drcs(set)) {
        // DRCS is a glyph defined outside this text decoder. Consume
        // the code without inventing Unicode; an immediately
        // following XCS block may supply a displayable fallback.
        fallback_pending = true;
        presentation_loss = true;
        ++value.invalid_count;
        return std::nullopt;
      }
      if (set == AribSet::macro) {
        // Macro calls are intentionally not expanded. Their graphic
        // code is consumed and remains available through raw bytes.
        presentation_loss = true;
        ++value.invalid_count;
        return std::nullopt;
      }
      if (set != AribSet::kanji1 && set != AribSet::kanji2)
        return TextDecodeStatus::unsupported;
      if (medium_size && set == AribSet::kanji1) {
        if (const auto cp = kanji1_medium_codepoint(first, second)) {
          if (!append_utf8(value.utf8, *cp, max_utf8_bytes))
            return TextDecodeStatus::capacity_exceeded;
          return std::nullopt;
        }
      }
      const auto converted = iconv_jis(first, second, set);
      if (!converted) {
        fallback_pending = true;
        presentation_loss = true;
        ++value.invalid_count;
        return std::nullopt;
      }
      if (converted->size() > max_utf8_bytes ||
          value.utf8.size() > max_utf8_bytes - converted->size())
        return TextDecodeStatus::capacity_exceeded;
      for (const auto ch : *converted)
        value.utf8.push_back(std::byte{static_cast<unsigned char>(ch)});
      return std::nullopt;
    };
    const auto designate_two_byte = [](std::uint8_t f) -> std::optional<AribSet> {
      if (f == 0x39)
        return AribSet::kanji1;
      if (f == 0x3a)
        return AribSet::kanji2;
      if (f == 0x3b)
        return AribSet::additional;
      if (f == 0x40)
        return AribSet::drcs0;
      return std::nullopt;
    };
    const auto designate_one_byte = [](std::uint8_t f) -> std::optional<AribSet> {
      if (f == 0x4a)
        return AribSet::ascii;
      if (f == 0x30)
        return AribSet::hiragana;
      if (f == 0x31)
        return AribSet::katakana;
      if (f == 0x70)
        return AribSet::macro;
      if (f >= 0x41 && f <= 0x4f)
        return static_cast<AribSet>(static_cast<std::uint8_t>(AribSet::drcs1) + (f - 0x41));
      return std::nullopt;
    };
    const auto append_fallback =
        [&](std::span<const std::byte> fallback) -> std::optional<TextDecodeStatus> {
      if (fallback.size() > 64u * 1024u)
        return TextDecodeStatus::capacity_exceeded;
      const auto decoded = decode_arib_impl(fallback, max_utf8_bytes, fallback_depth + 1);
      if (decoded.decode_status == TextDecodeStatus::capacity_exceeded ||
          decoded.utf8.size() > max_utf8_bytes ||
          value.utf8.size() > max_utf8_bytes - decoded.utf8.size())
        return TextDecodeStatus::capacity_exceeded;
      if (decoded.decode_status == TextDecodeStatus::decoded ||
          decoded.decode_status == TextDecodeStatus::decoded_with_fallback) {
        value.utf8.insert(value.utf8.end(), decoded.utf8.begin(), decoded.utf8.end());
      } else {
        presentation_loss = true;
        ++value.invalid_count;
      }
      return std::nullopt;
    };
    const auto consume_macro_control = [&]() -> std::optional<TextDecodeStatus> {
      if (pos >= bytes.size())
        return TextDecodeStatus::malformed;
      const auto parameter = std::to_integer<std::uint8_t>(bytes[pos++]);
      if (parameter < 0x40 || parameter > 0x4f)
        return TextDecodeStatus::unsupported;
      presentation_loss = true;
      ++value.invalid_count;
      if (parameter == 0x40 || parameter == 0x41) {
        if (pos >= bytes.size())
          return TextDecodeStatus::malformed;
        const auto macro_code = std::to_integer<std::uint8_t>(bytes[pos++]);
        if (macro_code < 0x21 || macro_code > 0x7e)
          return TextDecodeStatus::unsupported;
        macro_capture = true;
      } else if (parameter == 0x4f) {
        macro_capture = false;
      }
      return std::nullopt;
    };
    while (pos < bytes.size()) {
      const auto b = std::to_integer<std::uint8_t>(bytes[pos++]);
      if (macro_capture) {
        if (b == 0x95) {
          if (const auto error = consume_macro_control())
            return fail(*error);
        }
        continue;
      }
      // XCS is only a fallback for the immediately preceding
      // unrenderable character. Any intervening text/control ends that
      // association, while the XCS control itself remains eligible.
      if (b != 0x9b)
        fallback_pending = false;
      if (b == 0x20) {
        const auto space = medium_size ? 0x20u : 0x3000u;
        if (!append_utf8(value.utf8, space, max_utf8_bytes))
          return fail(TextDecodeStatus::capacity_exceeded);
        continue;
      }
      if (b == 0x0f) {
        gl = 0;
        continue;
      } // LS0
      if (b == 0x0e) {
        gl = 1;
        continue;
      } // LS1
      if (b == 0x19) { // SS2
        if (pos >= bytes.size())
          return fail(TextDecodeStatus::malformed);
        const auto first = std::to_integer<std::uint8_t>(bytes[pos++]);
        if (first < 0x21 || first > 0x7e)
          return fail(TextDecodeStatus::unsupported);
        if (const auto error = decode_set(sets[2], first, false))
          return fail(*error);
        continue;
      }
      if (b == 0x1d) { // SS3
        if (pos >= bytes.size())
          return fail(TextDecodeStatus::malformed);
        const auto first = std::to_integer<std::uint8_t>(bytes[pos++]);
        if (first < 0x21 || first > 0x7e)
          return fail(TextDecodeStatus::unsupported);
        if (const auto error = decode_set(sets[3], first, false))
          return fail(*error);
        continue;
      }
      if (b == 0x1b) {
        if (pos >= bytes.size())
          return fail(TextDecodeStatus::malformed);
        const auto a = std::to_integer<std::uint8_t>(bytes[pos++]);
        if (a == 0x5b)
          return fail(TextDecodeStatus::unsupported); // 7-bit CSI
        if (a == 0x6e) {
          gl = 2;
          continue;
        }
        if (a == 0x6f) {
          gl = 3;
          continue;
        }
        if (a == 0x7e) {
          gr = 1;
          continue;
        }
        if (a == 0x7d) {
          gr = 2;
          continue;
        }
        if (a == 0x7c) {
          gr = 3;
          continue;
        }
        std::size_t target = 0;
        if (a == 0x24) {
          if (pos >= bytes.size())
            return fail(TextDecodeStatus::malformed);
          const auto c = std::to_integer<std::uint8_t>(bytes[pos++]);
          // ESC $ F designates G0. The 0x20 intermediate selects
          // the DRCS designation form for G0..G3.
          if (c >= 0x29 && c <= 0x2b) {
            target = static_cast<std::size_t>(c - 0x28);
            if (pos >= bytes.size())
              return fail(TextDecodeStatus::malformed);
            auto f = std::to_integer<std::uint8_t>(bytes[pos++]);
            if (f == 0x20) {
              if (pos >= bytes.size())
                return fail(TextDecodeStatus::unsupported);
              f = std::to_integer<std::uint8_t>(bytes[pos++]);
            }
            const auto set = designate_two_byte(f);
            if (!set)
              return fail(TextDecodeStatus::unsupported);
            sets[target] = *set;
          } else if (c == 0x28) {
            if (pos >= bytes.size() || std::to_integer<std::uint8_t>(bytes[pos++]) != 0x20)
              return fail(TextDecodeStatus::unsupported);
            if (pos >= bytes.size())
              return fail(TextDecodeStatus::unsupported);
            const auto f = std::to_integer<std::uint8_t>(bytes[pos++]);
            const auto set = designate_two_byte(f);
            if (!set)
              return fail(TextDecodeStatus::unsupported);
            sets[0] = *set;
          } else {
            const auto set = designate_two_byte(c);
            if (!set)
              return fail(TextDecodeStatus::unsupported);
            sets[0] = *set;
          }
          continue;
        } else if (a == 0x28)
          target = 0;
        else if (a == 0x29)
          target = 1;
        else if (a == 0x2a)
          target = 2;
        else if (a == 0x2b)
          target = 3;
        else
          return fail(TextDecodeStatus::unsupported);
        if (pos >= bytes.size())
          return fail(TextDecodeStatus::malformed);
        auto f = std::to_integer<std::uint8_t>(bytes[pos++]);
        bool drcs_one_byte = false;
        if (f == 0x20) {
          if (pos >= bytes.size())
            return fail(TextDecodeStatus::unsupported);
          f = std::to_integer<std::uint8_t>(bytes[pos++]);
          drcs_one_byte = true;
        }
        const auto set = drcs_one_byte
                             ? (f >= 0x41 && f <= 0x4f
                                    ? std::optional<AribSet>{static_cast<AribSet>(
                                          static_cast<std::uint8_t>(AribSet::drcs1) + (f - 0x41))}
                                    : std::nullopt)
                             : designate_one_byte(f);
        if (!set)
          return fail(TextDecodeStatus::unsupported);
        sets[target] = *set;
        continue;
      }
      if (b == 0x0d) {
        if (!append_utf8(value.utf8, '\n', max_utf8_bytes))
          return fail(TextDecodeStatus::capacity_exceeded);
        continue; // APR (TR-B14 line break)
      }
      if (b == 0x89 || b == 0x8a) {
        // MSZ/NSZ are presentation controls. Keep them in raw,
        // strip them from UTF-8, and preserve their width for
        // subsequent alphanumeric and space characters.
        medium_size = b == 0x89;
        presentation_loss = true;
        ++value.invalid_count;
        continue;
      }
      if (b == 0x95) {
        if (const auto error = consume_macro_control())
          return fail(*error);
        continue;
      }
      if (b == 0x9b) {
        if (pos + 3u > bytes.size())
          return fail(TextDecodeStatus::malformed);
        const auto parameter = std::to_integer<std::uint8_t>(bytes[pos++]);
        const auto intermediate = std::to_integer<std::uint8_t>(bytes[pos++]);
        const auto final = std::to_integer<std::uint8_t>(bytes[pos++]);
        if ((parameter != 0x30 && parameter != 0x31) || intermediate != 0x20 || final != 0x66)
          return fail(TextDecodeStatus::unsupported);
        if (parameter == 0x31) {
          fallback_pending = false;
          continue;
        }
        const auto fallback_start = pos;
        std::size_t fallback_end = bytes.size();
        bool terminated = false;
        for (std::size_t candidate = pos; candidate + 4u <= bytes.size(); ++candidate) {
          if (bytes[candidate] == std::byte{0x9b} && bytes[candidate + 1] == std::byte{0x31} &&
              bytes[candidate + 2] == std::byte{0x20} && bytes[candidate + 3] == std::byte{0x66}) {
            fallback_end = candidate;
            pos = candidate + 4u;
            terminated = true;
            break;
          }
        }
        if (!terminated)
          return fail(TextDecodeStatus::malformed);
        if (fallback_pending) {
          if (const auto error =
                  append_fallback(bytes.subspan(fallback_start, fallback_end - fallback_start)))
            return fail(*error);
        }
        fallback_pending = false;
        presentation_loss = true;
        ++value.invalid_count;
        continue;
      }
      if (b < 0x20)
        return fail(TextDecodeStatus::unsupported);
      const bool right = b >= 0xa0;
      const auto set_index = right ? gr : gl;
      const auto set = sets[set_index];
      const auto c = b & 0x7f;
      if (c < 0x21 || c > 0x7e)
        return fail(TextDecodeStatus::unsupported);
      if (right && (b < 0xa1 || b > 0xfe))
        return fail(TextDecodeStatus::unsupported);
      if (const auto error = decode_set(set, c, right))
        return fail(*error);
    }
    if (macro_capture)
      return fail(TextDecodeStatus::malformed);
    value.decode_status =
        presentation_loss ? TextDecodeStatus::decoded_with_fallback : TextDecodeStatus::decoded;
    return value;
  } catch (const std::bad_alloc &) {
    value.utf8.clear();
    value.decode_status = TextDecodeStatus::capacity_exceeded;
    return value;
  } catch (...) {
    value.utf8.clear();
    value.decode_status = TextDecodeStatus::malformed;
    return value;
  }
}

AribString arib(const std::byte *p, std::size_t n, std::size_t max_utf8_bytes = 64u * 1024u) {
  auto value = decode_arib_impl(std::span<const std::byte>(p, n), max_utf8_bytes);
  return value;
}

class SelectorBits final {
public:
  explicit SelectorBits(std::span<const std::byte> bytes) : bytes_(bytes) {}

  bool read(unsigned count, std::uint32_t &value) noexcept {
    if (count > 32 || bit_ > bytes_.size() * 8u || count > bytes_.size() * 8u - bit_)
      return false;
    value = 0;
    for (unsigned i = 0; i < count; ++i) {
      const auto byte = u8(bytes_[bit_ / 8u]);
      value = (value << 1u) | ((byte >> (7u - (bit_ % 8u))) & 1u);
      ++bit_;
    }
    return true;
  }

  bool byte(std::uint8_t &value) noexcept {
    std::uint32_t v = 0;
    if (!read(8, v))
      return false;
    value = static_cast<std::uint8_t>(v);
    return true;
  }

  std::size_t offset() const noexcept { return (bit_ + 7u) / 8u; }

  std::size_t remaining() const noexcept {
    return bytes_.size() - std::min(offset(), bytes_.size());
  }

private:
  std::span<const std::byte> bytes_;
  std::size_t bit_ = 0;
};

static bool selector_u32(std::span<const std::byte> bytes, std::size_t &pos,
                         std::uint32_t &value) noexcept {
  if (pos > bytes.size() || bytes.size() - pos < 4u)
    return false;
  value = (static_cast<std::uint32_t>(u8(bytes[pos])) << 24u) |
          (static_cast<std::uint32_t>(u8(bytes[pos + 1])) << 16u) |
          (static_cast<std::uint32_t>(u8(bytes[pos + 2])) << 8u) |
          static_cast<std::uint32_t>(u8(bytes[pos + 3]));
  pos += 4;
  return true;
}

static bool selector_u16(std::span<const std::byte> bytes, std::size_t &pos,
                         std::uint16_t &value) noexcept {
  if (pos > bytes.size() || bytes.size() - pos < 2u)
    return false;
  value = static_cast<std::uint16_t>((u8(bytes[pos]) << 8u) | u8(bytes[pos + 1]));
  pos += 2;
  return true;
}

static bool selector_byte(std::span<const std::byte> bytes, std::size_t &pos,
                          std::uint8_t &value) noexcept {
  if (pos >= bytes.size())
    return false;
  value = u8(bytes[pos++]);
  return true;
}

static bool parse_carousel(std::span<const std::byte> bytes, std::size_t start, bool stored,
                           bool has_tail, DataContentSelectorInfo &out) noexcept {
  std::size_t pos = start;
  std::uint8_t count = 0;
  if (!selector_byte(bytes, pos, count))
    return false;
  // A selector is one descriptor field and is at most 255 bytes. This
  // additional bound avoids pathological allocations on malformed input.
  if (count > 32u)
    out.issue_flags |= data_content_selector_issue_carousel_overflow;
  const auto limit = std::min<std::size_t>(count, 32u);
  for (std::size_t i = 0; i < limit; ++i) {
    if (stored) {
      DataStoredCarousel c;
      std::uint8_t flags = 0;
      if (!selector_byte(bytes, pos, c.component_tag) || !selector_byte(bytes, pos, flags))
        return false;
      c.num_data_event_flag = (flags & 0x80u) != 0;
      c.num_modules_flag = (flags & 0x40u) != 0;
      c.num_resources_flag = (flags & 0x20u) != 0;
      c.compressed_component_size_flag = (flags & 0x10u) != 0;
      c.component_size_flag = (flags & 0x08u) != 0;
      c.default_transaction_id_flag = (flags & 0x04u) != 0;
      c.default_timeout_dii_flag = (flags & 0x02u) != 0;
      c.default_leak_rate_flag = (flags & 0x01u) != 0;
      std::uint16_t u16_value = 0;
      std::uint32_t u32_value = 0;
      if (c.num_data_event_flag && !selector_u16(bytes, pos, u16_value))
        return false;
      if (c.num_data_event_flag)
        c.num_data_event = u16_value;
      if (c.num_modules_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.num_modules_flag)
        c.num_modules = u32_value;
      if (c.num_resources_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.num_resources_flag)
        c.num_resources = u32_value;
      if (c.compressed_component_size_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.compressed_component_size_flag)
        c.compressed_component_size = u32_value;
      if (c.component_size_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.component_size_flag)
        c.component_size = u32_value;
      if (c.default_transaction_id_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.default_transaction_id_flag)
        c.transaction_id = u32_value;
      if (c.default_timeout_dii_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.default_timeout_dii_flag)
        c.timeout_value_dii = u32_value;
      if (c.default_leak_rate_flag) {
        if (!selector_u32(bytes, pos, u32_value))
          return false;
        c.leak_rate = u32_value >> 2u;
        if ((u32_value & 3u) != 0)
          out.issue_flags |= data_content_selector_issue_reserved;
      }
      out.stored_carousels.push_back(std::move(c));
    } else {
      DataCarousel c;
      std::uint8_t flags = 0;
      if (!selector_byte(bytes, pos, c.component_tag) || !selector_byte(bytes, pos, flags))
        return false;
      c.event_section_flag = (flags & 0x80u) != 0;
      c.component_size_flag = (flags & 0x08u) != 0;
      c.default_transaction_id_flag = (flags & 0x04u) != 0;
      c.default_timeout_dii_flag = (flags & 0x02u) != 0;
      c.default_leak_rate_flag = (flags & 0x01u) != 0;
      if ((flags & 0x70u) != 0)
        out.issue_flags |= data_content_selector_issue_reserved;
      std::uint32_t u32_value = 0;
      if (c.component_size_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.component_size_flag)
        c.component_size = u32_value;
      if (c.default_transaction_id_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.default_transaction_id_flag)
        c.transaction_id = u32_value;
      if (c.default_timeout_dii_flag && !selector_u32(bytes, pos, u32_value))
        return false;
      if (c.default_timeout_dii_flag)
        c.timeout_value_dii = u32_value;
      if (c.default_leak_rate_flag) {
        if (!selector_u32(bytes, pos, u32_value))
          return false;
        c.leak_rate = u32_value >> 2u;
        if ((u32_value & 3u) != 0)
          out.issue_flags |= data_content_selector_issue_reserved;
      }
      out.carousels.push_back(std::move(c));
    }
  }
  if (count > limit)
    return false;
  // Only the non-stored (transmission_format=00) syntax has the trailing
  // on-demand/file-storable flags. Stored-carousel (format=01) ends after
  // its loop; treating the next byte as a tail would shift valid data into
  // a false trailing/duplicate interpretation.
  if (has_tail) {
    std::uint8_t tail = 0;
    if (!selector_byte(bytes, pos, tail))
      return false;
    out.ondemand_retrieval_flag = (tail & 0x80u) != 0;
    out.file_storable_flag = (tail & 0x40u) != 0;
    if ((tail & 0x3fu) != 0)
      out.issue_flags |= data_content_selector_issue_reserved;
  }
  if (pos < bytes.size()) {
    out.trailing_bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());
    out.issue_flags |= data_content_selector_issue_trailing;
  }
  return true;
}

static std::optional<DataContentSelectorInfo>
parse_data_content_selector(std::uint16_t data_component_id,
                            std::span<const std::byte> bytes) noexcept {
  // STD-B24 assigns 0x0007 (BS/CS) and 0x000b (terrestrial) to BML/B-XML.
  // Other coding methods retain selector bytes but are intentionally opaque.
  if (data_component_id != 0x0007 && data_component_id != 0x000b)
    return std::nullopt;
  DataContentSelectorInfo out;
  out.raw.assign(bytes.begin(), bytes.end());
  SelectorBits bits(bytes);
  std::uint32_t v = 0;
  if (!bits.read(2, v)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  out.transmission_format = static_cast<std::uint8_t>(v);
  auto read_flag = [&](bool &to) {
    std::uint32_t x = 0;
    if (!bits.read(1, x))
      return false;
    to = x != 0;
    return true;
  };
  if (!bits.read(1, v)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  if (v != 0)
    out.issue_flags |= data_content_selector_issue_reserved;
  if (!read_flag(out.auto_start_flag)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  if (!bits.read(4, v)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  out.document_resolution = static_cast<std::uint8_t>(v);
  if (out.document_resolution >= 7 && out.document_resolution <= 14)
    out.issue_flags |= data_content_selector_issue_invalid_value;
  if (!read_flag(out.use_xml) || !read_flag(out.default_version_flag) ||
      !read_flag(out.independent_flag) || !read_flag(out.content_id_flag) ||
      !read_flag(out.associated_contents_flag)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  if (!bits.read(1, v)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  if (v != 0)
    out.issue_flags |= data_content_selector_issue_reserved;
  if (!read_flag(out.style_for_tv_flag) || !read_flag(out.update_flag)) {
    out.issue_flags |= data_content_selector_issue_truncated;
    return out;
  }
  for (auto &c : out.language) {
    std::uint8_t language_byte = 0;
    if (!bits.byte(language_byte)) {
      out.issue_flags |= data_content_selector_issue_truncated;
      return out;
    }
    c = static_cast<char>(language_byte);
  }
  std::size_t pos = bits.offset();
  if (out.content_id_flag) {
    std::uint32_t id = 0;
    std::uint16_t version = 0;
    if (!selector_u32(bytes, pos, id) || !selector_u16(bytes, pos, version)) {
      out.issue_flags |= data_content_selector_issue_truncated;
      return out;
    }
    out.content_id = id;
    out.content_version = version;
  }
  if (!out.default_version_flag) {
    std::uint16_t major = 0, minor = 0;
    if (!selector_u16(bytes, pos, major) || !selector_u16(bytes, pos, minor)) {
      out.issue_flags |= data_content_selector_issue_truncated;
      return out;
    }
    out.bml_major_version = major;
    out.bml_minor_version = minor;
    if (out.use_xml) {
      if (!selector_u16(bytes, pos, major) || !selector_u16(bytes, pos, minor)) {
        out.issue_flags |= data_content_selector_issue_truncated;
        return out;
      }
      out.bxml_major_version = major;
      out.bxml_minor_version = minor;
    }
  }
  if (out.transmission_format == 0 || out.transmission_format == 1) {
    const auto carousel_start = pos;
    DataContentSelectorInfo nonstored = out;
    DataContentSelectorInfo stored = out;
    // C.2 defines format 00 as non-stored carousel and format 01 as
    // stored-carousel. The wire format has no independent discriminator,
    // so this explicit transmission_format value is the disambiguator.
    const bool nonstored_ok = out.transmission_format == 0 &&
                              parse_carousel(bytes, carousel_start, false, true, nonstored);
    const bool stored_ok =
        out.transmission_format == 1 && parse_carousel(bytes, carousel_start, true, false, stored);
    if (!nonstored_ok && !stored_ok) {
      out.issue_flags |= data_content_selector_issue_truncated;
      out.parsed = false;
      return out;
    }
    // Preserve the selected Annex-C interpretation. A future format must
    // not be guessed from payload shape.
    if (nonstored_ok)
      out.carousels = std::move(nonstored.carousels);
    if (stored_ok)
      out.stored_carousels = std::move(stored.stored_carousels);
    if (nonstored_ok)
      out.trailing_bytes = std::move(nonstored.trailing_bytes);
    if (stored_ok)
      out.trailing_bytes = std::move(stored.trailing_bytes);
    out.ondemand_retrieval_flag =
        nonstored_ok ? nonstored.ondemand_retrieval_flag : stored.ondemand_retrieval_flag;
    out.file_storable_flag =
        nonstored_ok ? nonstored.file_storable_flag : stored.file_storable_flag;
    if (nonstored_ok)
      out.issue_flags |= nonstored.issue_flags;
    if (stored_ok)
      out.issue_flags |= stored.issue_flags;
  } else {
    out.issue_flags |= data_content_selector_issue_invalid_value;
    if (pos < bytes.size()) {
      out.trailing_bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());
      out.issue_flags |= data_content_selector_issue_trailing;
    }
  }
  out.parsed = (out.issue_flags & data_content_selector_issue_truncated) == 0;
  return out;
}

bool parse_descriptor(Descriptor &d, const std::byte *p, std::size_t n, const ParseCaps &caps,
                      ParseStatus &failure) {
  failure = ParseStatus::malformed;
  d.support = SupportStatus::supported;
  if (!copy_bytes(d.payload, p, n, caps.max_descriptor_payload_bytes)) {
    failure = ParseStatus::capacity_exceeded;
    return false;
  }
  auto text_field = [&](std::optional<AribString> &to, const std::byte *q, std::size_t len) {
    if (len > caps.max_arib_bytes) {
      failure = ParseStatus::capacity_exceeded;
      return false;
    }
    to = arib(q, len, caps.max_decoded_arib_bytes);
    d.arib_bytes += len;
    return true;
  };
  const auto malformed = [&]() noexcept {
    d.support = SupportStatus::malformed;
    return true;
  };
  switch (d.tag) {
  case 0x4d: { // short_event_descriptor
    if (n < 5)
      return malformed();
    std::array<char, 3> lang{static_cast<char>(u8(p[0])), static_cast<char>(u8(p[1])),
                             static_cast<char>(u8(p[2]))};
    d.language = lang;
    const auto name_len = static_cast<std::size_t>(u8(p[3]));
    if (4u + name_len + 1u > n)
      return malformed();
    if (name_len > caps.max_arib_bytes) {
      failure = ParseStatus::capacity_exceeded;
      return false;
    }
    d.event_name = arib(p + 4, name_len, caps.max_decoded_arib_bytes);
    d.arib_bytes += name_len;
    const auto text_len = static_cast<std::size_t>(u8(p[4u + name_len]));
    if (5u + name_len + text_len != n)
      return malformed();
    return text_field(d.text, p + 5u + name_len, text_len);
  }
  case 0x4e: { // extended_event_descriptor
    if (n < 6)
      return malformed();
    d.descriptor_number = static_cast<std::uint8_t>(u8(p[0]) >> 4u);
    d.last_descriptor_number = static_cast<std::uint8_t>(u8(p[0]) & 0x0fu);
    if (*d.descriptor_number > *d.last_descriptor_number)
      return malformed();
    d.language = std::array<char, 3>{static_cast<char>(u8(p[1])), static_cast<char>(u8(p[2])),
                                     static_cast<char>(u8(p[3]))};
    const auto item_len = static_cast<std::size_t>(u8(p[4]));
    if (5u + item_len + 1u > n)
      return malformed();
    std::size_t pos = 5;
    const auto end_items = pos + item_len;
    while (pos < end_items) {
      const auto description_len = static_cast<std::size_t>(u8(p[pos++]));
      if (description_len > end_items - pos)
        return malformed();
      if (description_len > caps.max_arib_bytes) {
        failure = ParseStatus::capacity_exceeded;
        return false;
      }
      d.arib_bytes += description_len;
      const auto description_pos = pos;
      pos += description_len;
      if (pos >= end_items)
        return malformed();
      const auto value_len = static_cast<std::size_t>(u8(p[pos++]));
      if (value_len > caps.max_arib_bytes) {
        failure = ParseStatus::capacity_exceeded;
        return false;
      }
      if (value_len > end_items - pos)
        return malformed();
      d.arib_bytes += value_len;
      ExtendedItem item{arib(p + description_pos, description_len, caps.max_decoded_arib_bytes),
                        arib(p + pos, value_len, caps.max_decoded_arib_bytes)};
      d.extended_items.push_back(std::move(item));
      pos += value_len;
    }
    if (pos != end_items)
      return malformed();
    const auto text_len = static_cast<std::size_t>(u8(p[pos++]));
    if (text_len != n - pos)
      return malformed();
    if (text_len > caps.max_arib_bytes) {
      failure = ParseStatus::capacity_exceeded;
      return false;
    }
    if (!text_field(d.extended_text, p + pos, text_len))
      return false;
    return true;
  }
  case 0x50: // component_descriptor
    if (n < 6)
      return malformed();
    d.stream_content = static_cast<std::uint8_t>(u8(p[0]) & 0x0fu);
    d.component_type = u8(p[1]);
    d.component_tag = u8(p[2]);
    d.language = std::array<char, 3>{static_cast<char>(u8(p[3])), static_cast<char>(u8(p[4])),
                                     static_cast<char>(u8(p[5]))};
    if (*d.stream_content != 1) {
      d.support = SupportStatus::malformed;
      return true;
    }
    return text_field(d.text, p + 6, n - 6);
  case 0x54: // content_descriptor
    if (n == 0 || (n % 2) != 0)
      return malformed();
    if (n > 14)
      return malformed();
    for (std::size_t i = 0; i < n; i += 2) {
      d.content_entries.push_back(ContentEntry{static_cast<std::uint8_t>(u8(p[i]) >> 4u),
                                               static_cast<std::uint8_t>(u8(p[i]) & 0x0fu),
                                               static_cast<std::uint8_t>(u8(p[i + 1]) >> 4u),
                                               static_cast<std::uint8_t>(u8(p[i + 1]) & 0x0fu)});
    }
    return true;
  case 0x55: { // parental_rating_descriptor
    if (n == 0 || (n % 4u) != 0)
      return malformed();
    for (std::size_t pos = 0; pos < n; pos += 4) {
      ParentalRatingEntry entry;
      entry.country_code = {static_cast<char>(u8(p[pos])), static_cast<char>(u8(p[pos + 1])),
                            static_cast<char>(u8(p[pos + 2]))};
      entry.raw_rating = u8(p[pos + 3]);
      if (entry.raw_rating == 0) {
        entry.meaning = ParentalRatingMeaning::undefined;
      } else if (entry.raw_rating <= 0x11) {
        entry.meaning = ParentalRatingMeaning::minimum_age;
        entry.minimum_age = static_cast<std::uint8_t>(entry.raw_rating + 3);
      } else {
        entry.meaning = ParentalRatingMeaning::operator_defined;
      }
      d.parental_ratings.push_back(entry);
    }
    const auto &first = d.parental_ratings.front();
    d.rating_country = first.country_code;
    d.parental_rating = first.raw_rating;
    return true;
  }
  case 0xcb: { // CA_contract_info_descriptor
    if (n < 5)
      return malformed();
    CAContractInfo info;
    info.ca_system_id = u16(p);
    info.ca_unit_id = static_cast<std::uint8_t>(u8(p[2]) >> 4u);
    const auto component_count = static_cast<std::size_t>(u8(p[2]) & 0x0fu);
    std::size_t pos = 3;
    if (component_count > n - pos)
      return malformed();
    info.component_tags.reserve(component_count);
    for (std::size_t i = 0; i < component_count; ++i)
      info.component_tags.push_back(u8(p[pos++]));
    if (pos >= n)
      return malformed();
    const auto verification_length = static_cast<std::size_t>(u8(p[pos++]));
    if (verification_length > n - pos)
      return malformed();
    info.contract_verification.assign(p + pos, p + pos + verification_length);
    pos += verification_length;
    if (pos >= n)
      return malformed();
    info.fee_name_length = u8(p[pos++]);
    if (info.fee_name_length != n - pos)
      return malformed();
    if (!text_field(info.fee_name, p + pos, info.fee_name_length))
      return false;
    d.ca_contract_info = std::move(info);
    return true;
  }
  case 0xd9: { // component_group_descriptor
    if (n < 1)
      return malformed();
    ComponentGroupInfo info;
    const auto header = u8(p[0]);
    info.group_type = static_cast<std::uint8_t>(header >> 5u);
    info.total_bit_rate_flag = (header & 0x10u) != 0;
    const auto group_count = static_cast<std::size_t>(header & 0x0fu);
    std::size_t pos = 1;
    info.groups.reserve(group_count);
    for (std::size_t i = 0; i < group_count; ++i) {
      if (pos >= n)
        return malformed();
      ComponentGroup group;
      const auto group_header = u8(p[pos++]);
      group.component_group_id = static_cast<std::uint8_t>(group_header >> 4u);
      const auto ca_count = static_cast<std::size_t>(group_header & 0x0fu);
      group.ca_units.reserve(ca_count);
      for (std::size_t j = 0; j < ca_count; ++j) {
        if (pos >= n)
          return malformed();
        ComponentGroupCAUnit unit;
        const auto unit_header = u8(p[pos++]);
        unit.ca_unit_id = static_cast<std::uint8_t>(unit_header >> 4u);
        const auto component_count = static_cast<std::size_t>(unit_header & 0x0fu);
        if (component_count > n - pos)
          return malformed();
        unit.component_tags.reserve(component_count);
        for (std::size_t k = 0; k < component_count; ++k)
          unit.component_tags.push_back(u8(p[pos++]));
        group.ca_units.push_back(std::move(unit));
      }
      if (info.total_bit_rate_flag) {
        if (pos >= n)
          return malformed();
        group.total_bit_rate = u8(p[pos++]);
      }
      if (pos >= n)
        return malformed();
      const auto text_length = static_cast<std::size_t>(u8(p[pos++]));
      if (text_length > n - pos)
        return malformed();
      if (!text_field(group.text, p + pos, text_length))
        return false;
      pos += text_length;
      info.groups.push_back(std::move(group));
    }
    if (pos != n)
      return malformed();
    d.component_group_info = std::move(info);
    return true;
  }
  case 0xc1: { // digital_copy_control_descriptor (ARIB STD-B10)
    if (n < 1)
      return malformed();
    const auto control = u8(p[0]);
    d.digital_recording_control_data = static_cast<std::uint8_t>(control >> 6u);
    d.maximum_rate_flag = (control & 0x20u) != 0;
    d.component_control_flag = (control & 0x10u) != 0;
    d.copy_control_type = static_cast<std::uint8_t>((control >> 2u) & 0x03u);
    d.aps = static_cast<std::uint8_t>(control & 0x03u);
    std::size_t pos = 1;
    if (*d.maximum_rate_flag) {
      if (pos >= n)
        return malformed();
      d.maximum_rate = u8(p[pos++]);
    }
    if (*d.component_control_flag) {
      if (pos >= n)
        return malformed();
      const auto length = static_cast<std::size_t>(u8(p[pos++]));
      if (length != n - pos)
        return malformed();
      const auto end = pos + length;
      while (pos < end) {
        if (end - pos < 2)
          return malformed();
        const auto tag = u8(p[pos++]);
        const auto bits = u8(p[pos++]);
        DccComponent component;
        component.component_tag = tag;
        component.control_data = bits;
        component.digital_recording_control_data = static_cast<std::uint8_t>(bits >> 6u);
        component.maximum_rate_flag = (bits & 0x20u) != 0;
        component.copy_control_type = static_cast<std::uint8_t>((bits >> 2u) & 0x03u);
        component.aps = static_cast<std::uint8_t>(bits & 0x03u);
        std::optional<std::uint8_t> rate;
        if ((bits & 0x20u) != 0) {
          if (pos >= end)
            return malformed();
          rate = u8(p[pos++]);
        }
        component.maximum_rate = rate;
        d.dcc_components.push_back(std::move(component));
      }
    } else if (pos != n) {
      return malformed();
    }
    return true;
  }
  case 0xc4: { // audio_component_descriptor
    if (n < 9)
      return malformed();
    d.stream_content = static_cast<std::uint8_t>(u8(p[0]) & 0x0fu);
    d.component_type = u8(p[1]);
    d.component_tag = u8(p[2]);
    d.stream_type = u8(p[3]);
    d.simulcast_group_tag = u8(p[4]);
    if (*d.stream_content != 2 || *d.stream_type != 0x0f) {
      d.support = SupportStatus::malformed;
      return true;
    }
    d.es_multi_lingual_flag = (u8(p[5]) & 0x80u) != 0;
    d.main_component_flag = (u8(p[5]) & 0x40u) != 0;
    d.quality_indicator = static_cast<std::uint8_t>((u8(p[5]) >> 4u) & 0x03u);
    d.sampling_rate = static_cast<std::uint8_t>((u8(p[5]) >> 1u) & 0x07u);
    d.language = std::array<char, 3>{static_cast<char>(u8(p[6])), static_cast<char>(u8(p[7])),
                                     static_cast<char>(u8(p[8]))};
    std::size_t text_pos = 9;
    if (*d.es_multi_lingual_flag) {
      if (n < 12)
        return malformed();
      d.second_language = std::array<char, 3>{
          static_cast<char>(u8(p[9])), static_cast<char>(u8(p[10])), static_cast<char>(u8(p[11]))};
      text_pos = 12;
    }
    return text_field(d.text, p + text_pos, n - text_pos);
  }
  case 0xd5: { // series_descriptor, ARIB STD-B10
    if (n < 8)
      return malformed();
    d.series_id = u16(p);
    d.repeat_label = static_cast<std::uint8_t>(u8(p[2]) >> 4u);
    d.program_pattern = static_cast<std::uint8_t>((u8(p[2]) >> 1u) & 0x07u);
    d.expire_date_valid = (u8(p[2]) & 1u) != 0;
    std::array<std::byte, 2> expire{};
    std::copy_n(p + 3, 2, expire.begin());
    d.expire_date = expire;
    d.episode_number = static_cast<std::uint16_t>((u8(p[5]) << 4u) | (u8(p[6]) >> 4u));
    d.last_episode_number = static_cast<std::uint16_t>(((u8(p[6]) & 0x0fu) << 8u) | u8(p[7]));
    const auto name_pos = static_cast<std::size_t>(8);
    if (name_pos >= n)
      return true;
    return text_field(d.series_name, p + name_pos, n - name_pos);
  }
  case 0xd6: { // event_group_descriptor
    if (n < 1)
      return malformed();
    const auto header = u8(p[0]);
    d.event_group_type = static_cast<std::uint8_t>(header >> 4u);
    const auto count = static_cast<std::size_t>(header & 0x0fu);
    std::size_t pos = 1;
    if (count > (n - pos) / 4)
      return malformed();
    for (std::size_t i = 0; i < count; ++i, pos += 4)
      d.event_group_references.push_back(
          EventGroupReference{u16(p + pos), u16(p + pos + 2), std::nullopt, std::nullopt});
    if (*d.event_group_type == 4 || *d.event_group_type == 5) {
      if ((n - pos) % 8 != 0)
        return malformed();
      while (pos < n) {
        d.event_group_references.push_back(EventGroupReference{u16(p + pos + 4), u16(p + pos + 6),
                                                               u16(p + pos), u16(p + pos + 2)});
        pos += 8;
      }
      return true;
    }
    // Other group types may carry profile-private bytes after the local
    // references. Keep those bytes in payload without guessing semantics.
    return true;
  }
  case 0xc7: { // data_content_descriptor (ARIB STD-B10, Table 6-48)
    // Every length is part of the descriptor's bounded payload. Parse
    // into a local value and publish it only after the payload is fully
    // consumed, so malformed descriptors retain raw evidence without
    // exposing a partial typed object.
    if (n < 9)
      return malformed();
    DataContentInfo info;
    info.data_component_id = u16(p);
    info.entry_component = u8(p[2]);
    info.selector_length = u8(p[3]);
    std::size_t pos = 4;
    if (info.selector_length > n - pos)
      return malformed();
    info.selector_bytes.assign(p + pos, p + pos + info.selector_length);
    pos += info.selector_length;
    if (pos >= n)
      return malformed();
    info.num_of_component_ref = u8(p[pos++]);
    if (info.num_of_component_ref > n - pos)
      return malformed();
    info.component_refs.reserve(info.num_of_component_ref);
    for (std::size_t i = 0; i < info.num_of_component_ref; ++i)
      info.component_refs.push_back(u8(p[pos++]));
    if (n - pos < 4)
      return malformed();
    info.language = {static_cast<char>(u8(p[pos])), static_cast<char>(u8(p[pos + 1])),
                     static_cast<char>(u8(p[pos + 2]))};
    pos += 3;
    info.text_length = u8(p[pos++]);
    if (info.text_length != n - pos)
      return malformed();
    std::optional<AribString> text;
    if (!text_field(text, p + pos, info.text_length))
      return false;
    info.text = std::move(*text);
    if (!info.selector_bytes.empty()) {
      info.selector_info = parse_data_content_selector(
          info.data_component_id,
          std::span<const std::byte>{info.selector_bytes.data(), info.selector_bytes.size()});
    }
    d.data_content_info = std::move(info);
    return true;
  }
  case 0x42: // stuffing: explicit unsupported until profile applicability is
             // known
  case 0xc5: // hyperlink: LDT/profile context is outside this adapter
  case 0xde: // content_availability: PMT/profile context is outside this
             // adapter
    d.support = SupportStatus::unsupported;
    return true;
  case 0xdc: { // LDT linkage descriptor; resolution is intentionally out of
               // scope
    if (n < 6 || ((n - 6u) % 4u) != 0)
      return malformed();
    LdtLinkageInfo info;
    info.original_service_id = u16(p);
    info.transport_stream_id = u16(p + 2);
    info.original_network_id = u16(p + 4);
    const auto count = (n - 6u) / 4u;
    info.entries.reserve(count);
    for (std::size_t pos = 6; pos < n; pos += 4) {
      const auto flags = u8(p[pos + 2]);
      info.entries.push_back(LdtLinkageEntry{u16(p + pos), static_cast<std::uint8_t>(flags >> 4u),
                                             static_cast<std::uint8_t>(flags & 0x0fu),
                                             u8(p[pos + 3])});
    }
    d.ldt_linkage_info = std::move(info);
    return true;
  }
  default:
    d.support = SupportStatus::unknown;
    return true;
  }
}

std::size_t arib_size(const Descriptor &d) noexcept {
  if (d.arib_bytes != 0)
    return d.arib_bytes;
  std::size_t total = 0;
  const auto add = [&total](const std::optional<AribString> &value) noexcept {
    if (value && total <= SIZE_MAX - value->raw.size())
      total += value->raw.size();
  };
  add(d.text);
  add(d.event_name);
  add(d.extended_text);
  add(d.series_name);
  for (const auto &item : d.extended_items) {
    if (total <= SIZE_MAX - item.description.raw.size())
      total += item.description.raw.size();
    if (total <= SIZE_MAX - item.value.raw.size())
      total += item.value.raw.size();
  }
  return total;
}

static bool same_language(const std::array<char, 3> &lhs, const std::array<char, 3> &rhs) noexcept {
  return lhs == rhs;
}

static void aggregate_extended_event(Event &event, std::size_t max_decoded_arib_bytes,
                                     EitProfile profile) {
  const bool profile_language_neutral =
      profile == EitProfile::bs_tr_b15_v69 || profile == EitProfile::broadband_cs_tr_b15_v69;
  std::vector<std::size_t> indices;
  for (std::size_t i = 0; i < event.descriptors.size(); ++i)
    if (event.descriptors[i].tag == 0x4e)
      indices.push_back(i);
  if (indices.empty())
    return;

  std::vector<ExtendedEventGroup> groups;
  const auto mark_malformed_group = [&groups,
                                     profile_language_neutral](const Descriptor &descriptor) {
    if (descriptor.language) {
      auto group = std::find_if(groups.begin(), groups.end(), [&](const auto &candidate) {
        return profile_language_neutral || same_language(candidate.language, *descriptor.language);
      });
      if (group == groups.end()) {
        ExtendedEventGroup created;
        created.language = *descriptor.language;
        groups.push_back(std::move(created));
        group = std::prev(groups.end());
      }
      group->profile_conformant = false;
      group->issue_flags |= extended_issue_malformed_item;
    } else {
      ExtendedEventGroup created;
      created.profile_conformant = false;
      created.issue_flags = extended_issue_malformed_item;
      groups.push_back(std::move(created));
    }
  };
  for (const auto descriptor_index : indices) {
    const auto &descriptor = event.descriptors[descriptor_index];
    if (descriptor.support != SupportStatus::supported || !descriptor.language ||
        descriptor.extended_items.size() != 1) {
      mark_malformed_group(descriptor);
      continue;
    }
    const auto language = *descriptor.language;
    auto group = std::find_if(groups.begin(), groups.end(), [&](const auto &candidate) {
      return profile_language_neutral || same_language(candidate.language, language);
    });
    if (group == groups.end()) {
      ExtendedEventGroup created;
      created.language = language;
      created.declared_last_descriptor_number = descriptor.last_descriptor_number.value_or(0);
      groups.push_back(std::move(created));
      group = std::prev(groups.end());
    }
    if (group->declared_last_descriptor_number != descriptor.last_descriptor_number.value_or(0)) {
      group->issue_flags |= extended_issue_inconsistent_last;
      group->profile_conformant = false;
    }
    const auto number = descriptor.descriptor_number.value_or(0);
    auto duplicate = std::find_if(group->items.begin(), group->items.end(), [&](const auto &item) {
      return item.first_descriptor_number == number;
    });
    const auto &source_item = descriptor.extended_items.front();
    if (duplicate != group->items.end()) {
      if (duplicate->description.raw == source_item.description.raw &&
          duplicate->value.raw == source_item.value.raw) {
        group->issue_flags |= extended_issue_duplicate;
      } else {
        group->issue_flags |= extended_issue_conflicting_duplicate;
        // A conflicting payload has no unambiguous aggregate. Keep
        // raw evidence, but never expose the first payload as if it
        // were the event's decoded value.
        for (auto &item : group->items) {
          item.joined_value.utf8.clear();
          item.joined_value.decode_status = TextDecodeStatus::unsupported;
        }
      }
      group->profile_conformant = false;
      continue;
    }
    ExtendedEventItem item;
    item.language = language;
    item.first_descriptor_number = number;
    // This is the range consumed by one logical item.  The descriptor's
    // last_descriptor_number is retained at group level; it must not make
    // a first fragment look as though it already consumed its successor.
    item.last_descriptor_number = number;
    item.description = source_item.description;
    item.value = source_item.value;
    item.joined_value = source_item.value;
    item.complete = !source_item.description.raw.empty();
    group->items.push_back(std::move(item));
  }
  for (auto &group : groups) {
    if (group.items.empty()) {
      group.issue_flags |= extended_issue_malformed_item;
      group.profile_conformant = false;
      continue;
    }
    std::vector<ExtendedEventItem> sorted = group.items;
    std::array<bool, 16> seen{};
    for (const auto &item : group.items) {
      if (item.first_descriptor_number <= group.declared_last_descriptor_number &&
          item.first_descriptor_number < seen.size())
        seen[item.first_descriptor_number] = true;
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto &lhs, const auto &rhs) {
      return lhs.first_descriptor_number < rhs.first_descriptor_number;
    });
    if (!std::equal(sorted.begin(), sorted.end(), group.items.begin(),
                    [](const auto &lhs, const auto &rhs) {
                      return lhs.first_descriptor_number == rhs.first_descriptor_number;
                    })) {
      group.issue_flags |= extended_issue_reordered;
      group.profile_conformant = false;
    }
    group.items = std::move(sorted);
    const bool ambiguous_duplicate =
        (group.issue_flags & extended_issue_conflicting_duplicate) != 0;
    for (std::size_t i = 0; i < group.items.size(); ++i) {
      auto &item = group.items[i];
      if (item.description.raw.empty() && (i == 0 || group.items[i - 1].description.raw.empty() ||
                                           group.items[i - 1].last_descriptor_number >
                                               group.items[i - 1].first_descriptor_number)) {
        group.issue_flags |= extended_issue_malformed_item;
        group.profile_conformant = false;
        continue;
      }
      if (!ambiguous_duplicate && i + 1 < group.items.size() &&
          group.items[i + 1].description.raw.empty()) {
        auto &continuation = group.items[i + 1];
        if (continuation.first_descriptor_number != item.first_descriptor_number + 1 ||
            item.last_descriptor_number != item.first_descriptor_number ||
            item.value.raw.size() > 255 || continuation.value.raw.size() > 255 ||
            item.value.raw.size() > 510 - continuation.value.raw.size()) {
          group.issue_flags |= extended_issue_capacity | extended_issue_malformed_item;
          group.profile_conformant = false;
          continue;
        }
        std::vector<std::byte> joined_raw = item.value.raw;
        joined_raw.insert(joined_raw.end(), continuation.value.raw.begin(),
                          continuation.value.raw.end());
        item.joined_value = decode_arib_impl(joined_raw, max_decoded_arib_bytes);
        item.value = item.joined_value;
        item.last_descriptor_number = continuation.first_descriptor_number;
        item.complete = true;
        group.items.erase(group.items.begin() + static_cast<std::ptrdiff_t>(i + 1));
      }
    }
    if (ambiguous_duplicate) {
      // Conflicting fragments leave the logical value ambiguous. Do not
      // let a later continuation resurrect a decoded joined value.
      for (auto &item : group.items) {
        item.joined_value.utf8.clear();
        item.joined_value.decode_status = TextDecodeStatus::unsupported;
        item.complete = false;
      }
    }
    for (const auto &item : group.items) {
      if (item.first_descriptor_number > group.declared_last_descriptor_number) {
        group.issue_flags |= extended_issue_inconsistent_last;
        group.profile_conformant = false;
      }
    }
    for (std::uint16_t number = 0; number <= group.declared_last_descriptor_number; ++number) {
      if (number >= seen.size() || !seen[number]) {
        group.issue_flags |= extended_issue_missing;
        group.profile_conformant = false;
      }
    }
    group.complete = group.issue_flags == extended_issue_none &&
                     std::all_of(group.items.begin(), group.items.end(),
                                 [](const auto &item) { return item.complete; });
  }
  if (groups.size() > 1) {
    for (auto &group : groups) {
      group.issue_flags |= extended_issue_mixed_language;
      group.profile_conformant = false;
      group.complete = false;
    }
  }
  event.extended_event_groups = std::move(groups);
}

bool parse_time(ParsedTime &out, const std::byte *p) noexcept {
  if (all_ff(p, 5))
    return true;
  std::uint8_t h, m, s;
  if (!bcd(u8(p[2]), h) || !bcd(u8(p[3]), m) || !bcd(u8(p[4]), s) || h > 23 || m > 59 || s > 59)
    return false;
  const auto mjd = static_cast<long long>((u8(p[0]) << 8u) | u8(p[1]));
  // Integer Gregorian conversion from Modified Julian Day. Keeping this
  // local avoids a wall-clock/time-zone dependency and never fabricates a
  // date for the all-FF undefined representation handled above.
  long long l = mjd + 2400001 + 68569;
  const long long n = 4 * l / 146097;
  l -= (146097 * n + 3) / 4;
  const long long i = 4000 * (l + 1) / 1461001;
  l = l - 1461 * i / 4 + 31;
  const long long j = 80 * l / 2447;
  const int day = static_cast<int>(l - 2447 * j / 80);
  l = j / 11;
  const int month = static_cast<int>(j + 2 - 12 * l);
  const int year = static_cast<int>(100 * (n - 49) + i + l);
  if (year < 1900 || year > 2200 || month < 1 || month > 12 || day < 1 || day > 31)
    return false;
  out.state = TimeState::valid;
  out.year = static_cast<std::uint16_t>(year);
  out.month = static_cast<std::uint8_t>(month);
  out.day = static_cast<std::uint8_t>(day);
  out.hour = h;
  out.minute = m;
  out.second = s;
  return true;
}

bool equal_crc(std::span<const std::byte> section) noexcept {
  return kirino::broadcast::section_crc_valid(section);
}

EitTableKind table_kind(std::uint8_t table) noexcept {
  if (table == 0x4e || table == 0x4f)
    return EitTableKind::present_following;
  return (table >= 0x50 && table <= 0x57) || (table >= 0x60 && table <= 0x67)
             ? EitTableKind::schedule_basic
             : EitTableKind::schedule_extended;
}

EitTableScope table_scope(std::uint8_t table) noexcept {
  return table == 0x4f || (table >= 0x60 && table <= 0x6f) ? EitTableScope::other
                                                           : EitTableScope::actual;
}

void apply_profile(EitSnapshot &snapshot, EitProfile profile,
                   EitDistributionScope distribution_scope) noexcept {
  snapshot.profile = profile;
  snapshot.distribution_scope = distribution_scope;
  snapshot.table_kind = table_kind(snapshot.table_id);
  snapshot.table_scope = table_scope(snapshot.table_id);
  snapshot.horizon_state = EitHorizonState::unknown;
  snapshot.profile_issue_flags = eit_profile_issue_none;
  if (profile == EitProfile::structural) {
    snapshot.profile_conformance = ProfileConformance::not_checked;
    for (auto &event : snapshot.events)
      event.effective_running_status = event.running_status;
    return;
  }
  snapshot.profile_conformance = ProfileConformance::conformant;
  const auto warn = [&snapshot](std::uint32_t issue) noexcept {
    snapshot.profile_issue_flags |= issue;
    snapshot.profile_conformance = ProfileConformance::warning;
  };
  const auto warn_descriptor = [&warn](Descriptor &descriptor, std::uint32_t issue) noexcept {
    descriptor.profile_issue_flags |= issue;
    descriptor.profile_conformance = ProfileConformance::warning;
    warn(issue);
  };
  const bool tr_b15 =
      profile == EitProfile::bs_tr_b15_v69 || profile == EitProfile::broadband_cs_tr_b15_v69;
  if (snapshot.table_kind == EitTableKind::present_following &&
      (snapshot.section_number > 1 || snapshot.last_section_number != 1 ||
       snapshot.segment_last_section_number != 1))
    warn(eit_profile_issue_present_following_range);
  if (!snapshot.current_next)
    warn(eit_profile_issue_current_next);
  for (auto &event : snapshot.events) {
    event.effective_running_status = event.running_status;
    if (profile == EitProfile::bs_tr_b15_v69 || profile == EitProfile::broadband_cs_tr_b15_v69) {
      event.effective_running_status = 0;
      if (event.running_status != 0)
        warn(eit_profile_issue_running_status);
    }
    const bool start_unknown = event.start_time.state == TimeState::unknown;
    const bool duration_unknown = event.duration_state == TimeState::unknown;
    if ((snapshot.table_kind == EitTableKind::schedule_basic ||
         snapshot.table_kind == EitTableKind::schedule_extended) &&
        (start_unknown || duration_unknown))
      warn(eit_profile_issue_time);
    if (snapshot.table_kind == EitTableKind::present_following && snapshot.section_number == 0 &&
        start_unknown)
      warn(eit_profile_issue_time);
    if (snapshot.table_kind == EitTableKind::present_following && snapshot.section_number == 1 &&
        snapshot.table_id == 0x4f && start_unknown && duration_unknown) {
      if (profile == EitProfile::bs_tr_b15_v69)
        warn(eit_profile_issue_context_unknown);
      else if (profile == EitProfile::broadband_cs_tr_b15_v69)
        warn(eit_profile_issue_time);
    }
    if (tr_b15) {
      const auto ldt_count = static_cast<std::size_t>(
          std::count_if(event.descriptors.begin(), event.descriptors.end(),
                        [](const auto &descriptor) { return descriptor.tag == 0xdc; }));
      const auto extended_descriptor_count = static_cast<std::size_t>(
          std::count_if(event.descriptors.begin(), event.descriptors.end(),
                        [](const auto &descriptor) { return descriptor.tag == 0x4e; }));
      const auto data_content_count = static_cast<std::size_t>(
          std::count_if(event.descriptors.begin(), event.descriptors.end(),
                        [](const auto &descriptor) { return descriptor.tag == 0xc7; }));
      if (data_content_count > 32) {
        warn(eit_profile_issue_data_content_count);
        for (auto &descriptor : event.descriptors) {
          if (descriptor.tag == 0xc7) {
            descriptor.profile_issue_flags |= eit_profile_issue_data_content_count;
            descriptor.profile_conformance = ProfileConformance::warning;
          }
        }
      }
      for (auto &descriptor : event.descriptors) {
        if (descriptor.tag == 0xdc && descriptor.ldt_linkage_info &&
            descriptor.support == SupportStatus::supported) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          bool linkage_warning = false;
          bool context_warning = false;
          if (profile == EitProfile::bs_tr_b15_v69) {
            linkage_warning = true;
          } else if (snapshot.table_kind != EitTableKind::schedule_basic) {
            linkage_warning = true;
          } else {
            const auto &info = *descriptor.ldt_linkage_info;
            linkage_warning = ldt_count != 1 || info.entries.size() != 1 ||
                              info.entries.front().description_type != 0x03 ||
                              info.transport_stream_id != snapshot.transport_stream_id ||
                              info.original_network_id != snapshot.original_network_id;
            if (distribution_scope == EitDistributionScope::local)
              linkage_warning = true;
            if (distribution_scope == EitDistributionScope::unknown)
              context_warning = true;
          }
          if (linkage_warning)
            warn_descriptor(descriptor, eit_profile_issue_ldt_linkage);
          if (context_warning)
            warn_descriptor(descriptor, eit_profile_issue_context_unknown);
        } else if (descriptor.support == SupportStatus::supported &&
                   (descriptor.tag == 0x4d || descriptor.tag == 0x50 || descriptor.tag == 0xc4 ||
                    descriptor.tag == 0xd5)) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          bool invalid = false;
          if (descriptor.tag == 0x4d) {
            invalid = (descriptor.event_name && descriptor.event_name->raw.size() > 80) ||
                      (descriptor.text && descriptor.text->raw.size() > 160);
          } else if (descriptor.tag == 0x50) {
            invalid = descriptor.text && descriptor.text->raw.size() > 16;
          } else if (descriptor.tag == 0xd5) {
            invalid = descriptor.series_name && descriptor.series_name->raw.size() > 40;
          } else if (descriptor.text) {
            const auto &raw = descriptor.text->raw;
            if (descriptor.component_type == std::optional<std::uint8_t>{0x02}) {
              if (raw.empty()) {
                // An omitted dual-mono name is the descriptor's
                // default-name form and is conformant.
                invalid = false;
              } else {
                std::size_t separators = 0;
                std::size_t separator_pos = 0;
                for (std::size_t i = 0; i < raw.size(); ++i) {
                  if (raw[i] == std::byte{0x0d}) {
                    ++separators;
                    separator_pos = i;
                  }
                }
                invalid = raw.size() > 33 || separators != 1 ||
                          (separators == 1 &&
                           (separator_pos == 0 || separator_pos + 1 == raw.size() ||
                            separator_pos > 16 || raw.size() - separator_pos - 1 > 16));
              }
            } else {
              invalid = raw.size() > 16;
            }
          }
          if (invalid)
            warn_descriptor(descriptor, eit_profile_issue_text_field_length);
        } else if (descriptor.tag == 0x55 && descriptor.support == SupportStatus::supported) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          const bool first_valid = !descriptor.parental_ratings.empty() &&
                                   descriptor.parental_ratings.front().country_code ==
                                       std::array<char, 3>{'J', 'P', 'N'};
          if (!first_valid || descriptor.parental_ratings.size() > 1) {
            warn(eit_profile_issue_parental_rating);
            descriptor.profile_issue_flags |= eit_profile_issue_parental_rating;
            descriptor.profile_conformance = ProfileConformance::warning;
            if (first_valid) {
              descriptor.parental_ratings.front().effective_valid = true;
              descriptor.effective_parental_rating = descriptor.parental_ratings.front();
            } else {
              descriptor.effective_parental_rating.reset();
              descriptor.parental_ratings.front().effective_valid = false;
            }
            for (std::size_t i = 1; i < descriptor.parental_ratings.size(); ++i)
              descriptor.parental_ratings[i].effective_valid = false;
          } else {
            descriptor.parental_ratings.front().effective_valid = true;
            descriptor.effective_parental_rating = descriptor.parental_ratings.front();
          }
        } else if (descriptor.tag == 0xcb && descriptor.ca_contract_info &&
                   descriptor.support == SupportStatus::supported) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          if (descriptor.ca_contract_info->component_tags.size() > 12 ||
              descriptor.ca_contract_info->contract_verification.size() > 172 ||
              descriptor.ca_contract_info->fee_name_length != 0 ||
              descriptor.ca_contract_info->ca_unit_id == 0 ||
              descriptor.ca_contract_info->component_tags.empty() ||
              descriptor.payload.size() > 209) {
            warn(eit_profile_issue_ca_contract);
            descriptor.profile_issue_flags |= eit_profile_issue_ca_contract;
            descriptor.profile_conformance = ProfileConformance::warning;
          }
        } else if (descriptor.tag == 0xd9 && descriptor.component_group_info &&
                   descriptor.support == SupportStatus::supported) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          const auto &info = *descriptor.component_group_info;
          bool invalid = info.group_type != 0;
          if (!invalid && info.groups.size() > 3)
            invalid = true;
          for (const auto &group : info.groups) {
            if (group.ca_units.size() > 9)
              invalid = true;
            for (const auto &unit : group.ca_units)
              if (unit.component_tags.size() > 12)
                invalid = true;
            if (group.text && group.text->raw.size() > 16)
              invalid = true;
          }
          if (invalid) {
            warn(eit_profile_issue_component_group);
            descriptor.profile_issue_flags |= eit_profile_issue_component_group;
            descriptor.profile_conformance = ProfileConformance::warning;
          }
        } else if (descriptor.tag == 0xc7 && descriptor.data_content_info &&
                   descriptor.support == SupportStatus::supported) {
          const bool count_warning =
              (descriptor.profile_issue_flags & eit_profile_issue_data_content_count) != 0;
          if (count_warning)
            descriptor.profile_conformance = ProfileConformance::warning;
          const auto &info = *descriptor.data_content_info;
          bool invalid_fields = false;
          if (info.data_component_id == 0x0008) {
            invalid_fields = info.num_of_component_ref != 0 ||
                             info.language != std::array<char, 3>{'j', 'p', 'n'} ||
                             info.text_length > 16;
          } else {
            const auto bml_id = profile == EitProfile::bs_tr_b15_v69 ? 0x0007u : 0x000bu;
            if (info.data_component_id == bml_id) {
              invalid_fields =
                  info.language != std::array<char, 3>{'j', 'p', 'n'} || info.text_length > 80;
            }
          }
          // 0x0009 is reserved for a descriptor not permitted in
          // an EIT event under TR-B15, independent of its fields.
          if (info.data_component_id == 0x0009)
            invalid_fields = true;
          if (info.selector_info &&
              info.selector_info->issue_flags != data_content_selector_issue_none)
            invalid_fields = true;
          if (invalid_fields)
            warn_descriptor(descriptor, eit_profile_issue_data_content_fields);
          if (snapshot.table_kind == EitTableKind::schedule_extended)
            warn_descriptor(descriptor, eit_profile_issue_data_content_placement);
        } else if (descriptor.tag == 0x4e && descriptor.support == SupportStatus::supported) {
          descriptor.profile_conformance = ProfileConformance::conformant;
          bool invalid = extended_descriptor_count > 16;
          if (!descriptor.language || *descriptor.language != std::array<char, 3>{'j', 'p', 'n'})
            invalid = true;
          if (descriptor.extended_items.size() != 1)
            invalid = true;
          for (const auto &item : descriptor.extended_items) {
            if (item.description.raw.size() > 16 || item.value.raw.size() > 200)
              invalid = true;
          }
          if (descriptor.extended_text && !descriptor.extended_text->raw.empty())
            invalid = true;
          if (snapshot.table_kind == EitTableKind::schedule_basic)
            invalid = true;
          if (snapshot.table_kind == EitTableKind::present_following)
            warn(eit_profile_issue_context_unknown);
          if (invalid) {
            warn(eit_profile_issue_extended_event);
            descriptor.profile_issue_flags |= eit_profile_issue_extended_event;
            descriptor.profile_conformance = ProfileConformance::warning;
          }
        }
      }
      for (auto &group : event.extended_event_groups) {
        bool invalid = group.issue_flags != extended_issue_none;
        for (const auto &item : group.items) {
          if (item.last_descriptor_number > item.first_descriptor_number &&
              item.joined_value.raw.size() <= 200)
            invalid = true;
          if (item.joined_value.raw.size() > 400)
            invalid = true;
        }
        for (const auto &descriptor : event.descriptors) {
          if (descriptor.tag == 0x4e && descriptor.language &&
              (tr_b15 || *descriptor.language == group.language) &&
              (descriptor.profile_issue_flags & eit_profile_issue_extended_event) != 0)
            invalid = true;
        }
        if (invalid) {
          warn(eit_profile_issue_extended_event);
          group.profile_conformant = false;
          for (auto &descriptor : event.descriptors) {
            if (descriptor.tag == 0x4e && descriptor.language &&
                (tr_b15 || *descriptor.language == group.language)) {
              descriptor.profile_issue_flags |= eit_profile_issue_extended_event;
              descriptor.profile_conformance = ProfileConformance::warning;
            }
          }
        }
      }
    }
    if (profile == EitProfile::terrestrial_tr_b14) {
      // STD-B10 Table J-1 reserves these data-component IDs for other
      // descriptor contexts.  Keep the structural object and raw
      // payload, but report their use in an EIT event as a warning.
      for (auto &descriptor : event.descriptors) {
        if (descriptor.tag != 0xc7 || !descriptor.data_content_info ||
            descriptor.support != SupportStatus::supported)
          continue;
        const auto id = descriptor.data_content_info->data_component_id;
        if (id == 0x000d || id == 0x0012 ||
            (descriptor.data_content_info->selector_info &&
             descriptor.data_content_info->selector_info->issue_flags !=
                 data_content_selector_issue_none))
          warn_descriptor(descriptor, eit_profile_issue_data_content_fields);
      }
    }
  }
}

} // namespace

AribString decode_arib(std::span<const std::byte> bytes, std::size_t max_utf8_bytes) noexcept {
  return decode_arib_impl(bytes, max_utf8_bytes);
}

std::optional<DataContentInfo>
parse_data_content_descriptor(std::span<const std::byte> payload) noexcept {
  try {
    Descriptor parsed;
    parsed.tag = 0xc7;
    ParseStatus status;
    if (!parse_descriptor(parsed, payload.data(), payload.size(), {}, status))
      return std::nullopt;
    return std::move(parsed.data_content_info);
  } catch (...) {
    return std::nullopt;
  }
}

bool parse_audio_component(std::span<const std::byte> payload, Descriptor &out) noexcept {
  try {
    Descriptor parsed;
    parsed.tag = 0xc4;
    ParseStatus status;
    if (!parse_descriptor(parsed, payload.data(), payload.size(), {}, status) ||
        parsed.support != SupportStatus::supported)
      return false;
    out = std::move(parsed);
    return true;
  } catch (...) {
    return false;
  }
}

ParseResult parse_eit(std::span<const std::byte> section, ParseCaps caps, EitProfile profile,
                      EitDistributionScope distribution_scope) noexcept {
  kirino::analysis::count_work(kirino::analysis::Work::parse);
  try {
    if (section.size() < 3)
      return {ParseStatus::truncated, std::nullopt};
    const auto table = u8(section[0]);
    // The EIT wire layout is shared by the profile families supported by
    // this structural parser; profile applicability is reported below.
    if (table != 0x4e && table != 0x4f && (table < 0x50 || table > 0x6f))
      return {ParseStatus::invalid_table, std::nullopt};
    if ((u8(section[1]) & 0x80u) == 0)
      return {ParseStatus::invalid_syntax, std::nullopt};
    const auto section_length =
        static_cast<std::size_t>((u8(section[1]) & 0x0fu) << 8u | u8(section[2]));
    if (section_length < 15 || section_length > 4093)
      return {ParseStatus::invalid_section_length, std::nullopt};
    if (section_length > caps.max_raw_bytes || section_length + 3u > section.size()) {
      return {section_length + 3u > section.size() ? ParseStatus::truncated
                                                   : ParseStatus::capacity_exceeded,
              std::nullopt};
    }
    if (section_length + 3u != section.size())
      return {ParseStatus::invalid_section_length, std::nullopt};
    if (!equal_crc(section))
      return {ParseStatus::crc_mismatch, std::nullopt};
    EitSnapshot out;
    out.table_id = table;
    out.actual = table == 0x4e || (table >= 0x50 && table <= 0x5f);
    out.service_id = u16(section.data() + 3);
    out.version_number = static_cast<std::uint8_t>((u8(section[5]) >> 1u) & 0x1fu);
    out.current_next = (u8(section[5]) & 1u) != 0;
    out.section_number = u8(section[6]);
    out.last_section_number = u8(section[7]);
    out.present_following = table == 0x4e || table == 0x4f;
    out.transport_stream_id = u16(section.data() + 8);
    out.original_network_id = u16(section.data() + 10);
    out.segment_last_section_number = u8(section[12]);
    out.last_table_id = u8(section[13]);
    const bool present_following = table == 0x4e || table == 0x4f;
    const bool actual_table = table == 0x4e || (table >= 0x50 && table <= 0x5f);
    if ((actual_table && (out.last_table_id < table || out.last_table_id > 0x5f)) ||
        (!actual_table && (out.last_table_id < table || out.last_table_id > 0x6f)))
      return {ParseStatus::invalid_syntax, std::nullopt};
    if (present_following) {
      if (out.last_table_id != table)
        return {ParseStatus::invalid_syntax, std::nullopt};
    } else {
      const auto base = static_cast<std::uint8_t>(out.section_number & 0xf8u);
      const auto segment_end = static_cast<std::uint8_t>(base + 7u);
      if (out.section_number > out.last_section_number ||
          out.section_number > out.segment_last_section_number ||
          out.segment_last_section_number < base || out.segment_last_section_number > segment_end ||
          out.segment_last_section_number > out.last_section_number ||
          (out.last_section_number < segment_end &&
           out.segment_last_section_number != out.last_section_number))
        return {ParseStatus::invalid_syntax, std::nullopt};
    }
    out.partial = true;
    out.complete = !out.partial;
    if (!copy_bytes(out.raw_section, section.data(), section.size(), caps.max_raw_bytes))
      return {ParseStatus::capacity_exceeded, std::nullopt};
    std::size_t pos = 14, descriptors_seen = 0;
    std::size_t descriptor_payload_bytes = 0, arib_bytes = 0;
    const auto end = section.size() - 4;
    while (pos < end) {
      if (out.events.size() >= caps.max_events)
        return {ParseStatus::capacity_exceeded, std::nullopt};
      if (end - pos < 12)
        return {ParseStatus::malformed, std::nullopt};
      Event event;
      event.event_id = u16(section.data() + pos);
      pos += 2;
      std::memcpy(event.raw_start_time.data(), section.data() + pos, 5);
      if (!parse_time(event.start_time, section.data() + pos))
        return {ParseStatus::malformed, std::nullopt};
      pos += 5;
      std::memcpy(event.raw_duration.data(), section.data() + pos, 3);
      if (all_ff(section.data() + pos, 3) && present_following) {
        event.duration_state = TimeState::unknown;
        event.duration_seconds = std::nullopt;
      } else if (all_ff(section.data() + pos, 3)) {
        event.duration_state = TimeState::unknown;
        event.duration_seconds = std::nullopt;
      } else {
        std::uint8_t h, m, s;
        if (!bcd(u8(section[pos]), h) || !bcd(u8(section[pos + 1]), m) ||
            !bcd(u8(section[pos + 2]), s) || m > 59 || s > 59 || h > 48 ||
            (h == 48 && (m != 0 || s != 0)))
          return {ParseStatus::malformed, std::nullopt};
        event.duration_state = TimeState::valid;
        event.duration_seconds = static_cast<std::uint32_t>(h) * 3600u + m * 60u + s;
      }
      pos += 3;
      const auto status = u8(section[pos++]);
      event.running_status = static_cast<std::uint8_t>(status >> 5u);
      event.free_ca_mode = (status & 0x10u) != 0;
      const auto descriptor_length =
          static_cast<std::size_t>((status & 0x0fu) << 8u | u8(section[pos++]));
      if (descriptor_length > end - pos)
        return {ParseStatus::malformed, std::nullopt};
      const auto descriptor_end = pos + descriptor_length;
      while (pos < descriptor_end) {
        if (descriptors_seen >= caps.max_descriptors)
          return {ParseStatus::capacity_exceeded, std::nullopt};
        if (descriptor_end - pos < 2)
          return {ParseStatus::malformed, std::nullopt};
        Descriptor descriptor;
        descriptor.tag = u8(section[pos++]);
        const auto len = static_cast<std::size_t>(u8(section[pos++]));
        if (len > descriptor_end - pos)
          return {ParseStatus::malformed, std::nullopt};
        if (len > caps.max_total_descriptor_payload_bytes ||
            descriptor_payload_bytes > caps.max_total_descriptor_payload_bytes - len)
          return {ParseStatus::capacity_exceeded, std::nullopt};
        ParseStatus descriptor_failure = ParseStatus::malformed;
        if (!parse_descriptor(descriptor, section.data() + pos, len, caps, descriptor_failure))
          return {descriptor_failure, std::nullopt};
        const auto descriptor_arib = arib_size(descriptor);
        if (descriptor_arib > caps.max_total_arib_bytes ||
            arib_bytes > caps.max_total_arib_bytes - descriptor_arib)
          return {ParseStatus::capacity_exceeded, std::nullopt};
        descriptor_payload_bytes += len;
        arib_bytes += descriptor_arib;
        event.descriptors.push_back(std::move(descriptor));
        ++descriptors_seen;
        pos += len;
      }
      aggregate_extended_event(event, caps.max_decoded_arib_bytes, profile);
      out.events.push_back(std::move(event));
    }
    if (pos != end)
      return {ParseStatus::malformed, std::nullopt};
    apply_profile(out, profile, distribution_scope);
    return {ParseStatus::ok, std::move(out)};
  } catch (...) {
    return {ParseStatus::out_of_memory, std::nullopt};
  }
}

SdtParseResult parse_sdt(std::span<const std::byte> section, ParseCaps caps,
                         EitProfile profile) noexcept {
  kirino::analysis::count_work(kirino::analysis::Work::parse);
  try {
    if (section.size() < 3)
      return {ParseStatus::truncated, std::nullopt};
    if (u8(section[0]) != 0x42 && u8(section[0]) != 0x46)
      return {ParseStatus::invalid_table, std::nullopt};
    if ((u8(section[1]) & 0x80u) == 0)
      return {ParseStatus::invalid_syntax, std::nullopt};
    const auto section_length =
        static_cast<std::size_t>((u8(section[1]) & 0x0fu) << 8u | u8(section[2]));
    if (section_length < 12 || section_length > 4093)
      return {ParseStatus::invalid_section_length, std::nullopt};
    if (section_length > caps.max_raw_bytes || section_length + 3u > section.size())
      return {section_length + 3u > section.size() ? ParseStatus::truncated
                                                   : ParseStatus::capacity_exceeded,
              std::nullopt};
    if (section_length + 3u != section.size())
      return {ParseStatus::invalid_section_length, std::nullopt};
    if (!equal_crc(section))
      return {ParseStatus::crc_mismatch, std::nullopt};
    if ((u8(section[10]) & 0xf0u) != 0xf0u)
      return {ParseStatus::invalid_syntax, std::nullopt};

    SdtSnapshot out;
    out.table_id = u8(section[0]);
    out.actual = out.table_id == 0x42;
    out.transport_stream_id = u16(section.data() + 3);
    out.version_number = static_cast<std::uint8_t>((u8(section[5]) >> 1u) & 0x1fu);
    out.current_next = (u8(section[5]) & 1u) != 0;
    out.section_number = u8(section[6]);
    out.last_section_number = u8(section[7]);
    out.original_network_id = u16(section.data() + 8);
    if (out.section_number > out.last_section_number)
      return {ParseStatus::invalid_syntax, std::nullopt};
    if (!copy_bytes(out.raw_section, section.data(), section.size(), caps.max_raw_bytes))
      return {ParseStatus::capacity_exceeded, std::nullopt};
    out.profile = profile;

    const auto end = section.size() - 4u;
    std::size_t pos = 11;
    std::size_t descriptor_count = 0;
    std::size_t descriptor_bytes = 0;
    std::size_t arib_bytes = 0;
    while (pos < end) {
      if (end - pos < 5u)
        return {ParseStatus::malformed, std::nullopt};
      if (out.services.size() >= caps.max_sdt_services)
        return {ParseStatus::capacity_exceeded, std::nullopt};
      SdtService service;
      service.service_id = u16(section.data() + pos);
      service.transport_stream_id = out.transport_stream_id;
      service.original_network_id = out.original_network_id;
      service.version_number = out.version_number;
      service.current_next = out.current_next;
      const auto flags = u8(section[pos + 2]);
      service.eit_schedule = (flags & 0x02u) != 0;
      service.eit_present_following = (flags & 0x01u) != 0;
      service.running_status = static_cast<std::uint8_t>(u8(section[pos + 3]) >> 5u);
      service.free_ca_mode = (u8(section[pos + 3]) & 0x10u) != 0;
      const auto descriptor_length =
          static_cast<std::size_t>((u8(section[pos + 3]) & 0x0fu) << 8u | u8(section[pos + 4]));
      pos += 5;
      if (descriptor_length > end - pos)
        return {ParseStatus::malformed, std::nullopt};
      const auto descriptor_end = pos + descriptor_length;
      while (pos < descriptor_end) {
        if (descriptor_end - pos < 2u)
          return {ParseStatus::malformed, std::nullopt};
        if (descriptor_count >= caps.max_sdt_descriptors)
          return {ParseStatus::capacity_exceeded, std::nullopt};
        const auto tag = u8(section[pos++]);
        const auto length = static_cast<std::size_t>(u8(section[pos++]));
        if (length > descriptor_end - pos)
          return {ParseStatus::malformed, std::nullopt};
        if (length > caps.max_sdt_descriptor_payload_bytes ||
            descriptor_bytes > caps.max_total_sdt_descriptor_payload_bytes ||
            length > caps.max_total_sdt_descriptor_payload_bytes - descriptor_bytes)
          return {ParseStatus::capacity_exceeded, std::nullopt};
        descriptor_bytes += length;
        if (tag == 0x48) {
          if (length < 3u)
            return {ParseStatus::malformed, std::nullopt};
          const auto provider_length = static_cast<std::size_t>(u8(section[pos + 1]));
          if (provider_length > length - 2u)
            return {ParseStatus::malformed, std::nullopt};
          const auto name_length_pos = pos + 2u + provider_length;
          if (name_length_pos >= pos + length)
            return {ParseStatus::malformed, std::nullopt};
          const auto name_length = static_cast<std::size_t>(u8(section[name_length_pos]));
          if (name_length != (pos + length) - name_length_pos - 1u)
            return {ParseStatus::malformed, std::nullopt};
          if (provider_length > caps.max_arib_bytes || name_length > caps.max_arib_bytes ||
              arib_bytes > caps.max_total_sdt_arib_bytes ||
              provider_length + name_length > caps.max_total_sdt_arib_bytes - arib_bytes)
            return {ParseStatus::capacity_exceeded, std::nullopt};
          service.service_type = u8(section[pos]);
          service.provider_name =
              arib(section.data() + pos + 2u, provider_length, caps.max_decoded_arib_bytes);
          service.service_name =
              arib(section.data() + name_length_pos + 1u, name_length, caps.max_decoded_arib_bytes);
          arib_bytes += provider_length + name_length;
        }
        pos += length;
        ++descriptor_count;
      }
      out.services.push_back(std::move(service));
    }
    if (pos != end)
      return {ParseStatus::malformed, std::nullopt};
    return {ParseStatus::ok, std::move(out)};
  } catch (const std::bad_alloc &) {
    return {ParseStatus::out_of_memory, std::nullopt};
  } catch (...) {
    return {ParseStatus::malformed, std::nullopt};
  }
}

} // namespace kirino::si
