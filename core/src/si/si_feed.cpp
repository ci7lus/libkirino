// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <limits>
using namespace kirino::analysis;

namespace {
template <class F> KirinoStatus boundary(TSState *a, F &&run) noexcept {
  return kirino::api::boundary(static_cast<F &&>(run), [a](KirinoStatus status) noexcept {
    a->terminal = status;
    a->finished = true;
    if (status == KIRINO_LIMIT) {
      a->framer.clear();
      a->assembler.reset();
      a->partial_kinds.clear();
    }
    a->refresh_state();
  });
}
} // namespace

KirinoStatus TSState::feed(const uint8_t *data, size_t size, uint64_t offset) {
  if ((!data && size) || size > std::numeric_limits<uint64_t>::max() - offset)
    return KIRINO_INVALID_DATA;
  if (program_authority) {
    auto status = program_authority->feed(data, size, offset);
    if (status != KIRINO_OK)
      return status;
  }
  if (finished)
    return terminal == KIRINO_OK ? KIRINO_END : terminal;
  if (!size)
    return KIRINO_OK;
  if (has_offset && next_offset != offset)
    return KIRINO_INVALID_DATA;
  return boundary(this, [&] {
    if (!has_offset) {
      kirino::timing::clock_attempt(*this, [&](auto &clock) { clock.first_offset(offset); });
      has_offset = true;
      next_offset = offset;
    }
    size_t n = 0;
    try {
      for (; n < size;) {
        bool finite = config.mode == KIRINO_ANALYSIS_FINITE;
        if (finite && input_bytes == config.max_input_bytes)
          throw kirino::analysis::Limit{};
        auto retained = retained_bytes();
        if (retained >= config.max_bytes)
          throw kirino::analysis::Limit{};
        size_t input_left =
            finite ? size_t(std::min<uint64_t>(config.max_input_bytes - input_bytes, SIZE_MAX))
                   : SIZE_MAX;
        size_t count =
            std::min({size - n, framer.input_capacity(), config.max_bytes - retained, input_left});
        input_bytes += std::min(uint64_t(count), UINT64_MAX - input_bytes);
        next_offset += count;
        n += count;
        feed_framing({data + n - count, count}, next_offset - count);
        enforce_limits();
      }
    } catch (const kirino::analysis::Limit &) {
      if (config.mode == KIRINO_ANALYSIS_FINITE)
        throw;
      discard_input(size - n);
    }
    return KIRINO_OK;
  });
}

KirinoStatus TSState::finish() {
  if (finished)
    return terminal;
  return boundary(this, [&] {
    pump(true);
    framer.clear();
    finished = true;
    refresh_state();
    return KIRINO_OK;
  });
}
