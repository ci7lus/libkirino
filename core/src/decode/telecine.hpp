// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace kirino::telecine {
// Equal-sized 8-bit 4:2:0 pictures. Width is in bytes, so an interleaved
// chroma plane has the same width as luma. Padding never participates.
struct Plane {
  const uint8_t *data;
  int stride, width, height;
};

struct Picture {
  std::array<Plane, 3> planes;
  size_t count;
};

enum class Phase { none, two_three, three_two };

struct Field {
  double difference = 0;
  bool local_motion = false;
};

using Difference = std::array<Field, 2>;

// Compare fields of the same parity once per new input. A small animated
// overlay can be invisible in the mean even when its edge moves every field.
inline Difference compare(const Picture &a, const Picture &b, bool bottom_first) {
  Difference result{};
  for (size_t i = 0; i < a.count; ++i) {
    const auto &p = a.planes[i], &q = b.planes[i];
    for (int parity = 0; parity < 2; ++parity) {
      auto &field = result[parity ^ bottom_first];
      uint64_t sum = 0;
      for (int y = parity; y < p.height; y += 2) {
        auto left = p.data + y * p.stride;
        auto right = q.data + y * q.stride;
        for (int x = 0; x < p.width; x += 16) {
          unsigned edges = 0;
          for (int k = x; k < std::min(x + 16, p.width); ++k) {
            int delta = std::abs(left[k] - right[k]);
            sum += delta;
            edges += delta > 48;
          }
          field.local_motion |= edges >= 4;
        }
      }
      auto mean = double(sum) / (p.width * (p.height / 2));
      field.difference = std::max(field.difference, mean);
    }
  }
  return result;
}

// AA BB BC CD DD repeats temporal fields 4 and 9. AA AB BC CC DD
// repeats 2 and 7. Require evidence of motion in all other comparisons.
inline Phase phase(const std::array<Difference, 4> &differences, Phase expected) {
  for (auto candidate : {Phase::two_three, Phase::three_two}) {
    const size_t first = candidate == Phase::two_three ? 2 : 0;
    double repeat = 0, distinct = 255;
    for (size_t i = 0; i < 8; ++i) {
      const auto &field = differences[i / 2][i % 2];
      if (i == first || i == first + 5)
        repeat = std::max(repeat, field.local_motion ? 255.0 : field.difference);
      else
        distinct = std::min(distinct, field.difference);
    }
    // Slow motion can nearly disappear in the picture-wide mean. Only lower
    // the noise margin for the same phase on consecutive complete cycles.
    const double margin = candidate == expected ? 0.1 : 0.5;
    if (repeat <= 8 && distinct > 2 * repeat + margin)
      return candidate;
  }
  return Phase::none;
}

// Held drawings leave most fields still, which hides a phase from the test
// above but does not contradict one that is already known. Only the repeated
// fields must stay the same: any motion there belongs to another cadence.
enum class Support { none, still, motion };

inline Support support(const std::array<Difference, 4> &differences, Phase known) {
  if (known == Phase::none)
    return Support::none;
  const size_t first = known == Phase::two_three ? 2 : 0;
  double repeat = 0, moved = 0;
  bool local_motion = false;
  for (size_t i = 0; i < 8; ++i) {
    const auto &field = differences[i / 2][i % 2];
    if (i == first || i == first + 5) {
      if (field.local_motion)
        return Support::none;
      repeat = std::max(repeat, field.difference);
    } else {
      moved = std::max(moved, field.difference);
      local_motion |= field.local_motion;
    }
  }
  if (repeat > 8 || repeat > moved / 2 + 0.5)
    return Support::none;
  return local_motion || moved > 2 * repeat + 0.5 ? Support::motion : Support::still;
}

// Whether drawings change only between the pictures of a known phase. Both
// parities then see each change alike, so no input or weave mixes two drawings.
inline bool changes_between_pictures(const std::array<Difference, 4> &differences, Phase known) {
  auto alike = [&](size_t i) {
    const auto [low, high] = std::minmax(differences[i / 2][i % 2].difference,
                                         differences[(i + 1) / 2][(i + 1) % 2].difference);
    return high <= 1.5 * low + 0.5;
  };
  switch (known) {
  case Phase::two_three:
    return alike(0) && alike(3) && alike(5);
  case Phase::three_two:
    return alike(1) && alike(3) && alike(6);
  case Phase::none:
    return false;
  }
}

// Three pictures have both original fields in one input. Only the middle
// split picture needs the later field of a and the earlier field of b.
inline size_t inputs(Phase pattern, size_t output) {
  return (pattern == Phase::two_three ? output == 2 : output == 1) ? 2 : 1;
}

inline const uint8_t *row(const Picture &a, const Picture &b, bool bottom_first, size_t plane,
                          int y) {
  const auto &p = ((y % 2 == bottom_first) ? b : a).planes[plane];
  return p.data + y * p.stride;
}

enum class Fields { both, earlier, later };

// Find where the level mismatch ends, even when a block straddles an edge.
// Compare jumps within each field, never between lines of different parity.
// Bound the search to one more block and cap the influence of sharp edges.
inline int boundary_cost(const Plane &p, const Plane &q, bool bottom_first, int x, int y) {
  int cost = 0;
  auto squared = [](int delta) {
    int d = std::min(std::abs(delta), 32);
    return d * d;
  };
  auto trace = [&](int c, int r, int dx, int dy) {
    auto earlier = [&](int u, int v) { return p.data[(v + !bottom_first) * p.stride + u]; };
    auto later = [&](int u, int v) { return q.data[(v + bottom_first) * q.stride + u]; };
    int a = earlier(c, r), b = later(c, r);
    if (std::abs(a - b) < 8)
      return;
    for (int distance = 0; distance < 8; distance += dy ? 2 : 1) {
      c += dx;
      r += dy;
      if (c < 0 || c >= p.width || r < 0 || r + 1 >= p.height)
        break;
      int next_a = earlier(c, r), next_b = later(c, r);
      if ((a > b ? next_a - next_b : next_b - next_a) < 8) {
        cost += squared(a - next_a) - squared(b - next_b);
        break;
      }
      a = next_a;
      b = next_b;
    }
  };
  for (int r = y; r < y + 8; r += 2) {
    trace(x, r, -1, 0);
    trace(x + 7, r, 1, 0);
  }
  for (int c = x; c < x + 8; ++c) {
    trace(c, y, 0, -2);
    trace(c, y + 6, 0, 2);
  }
  return cost;
}

// A small mismatch between two fields can stripe an entire compression block
// without producing a single high-contrast edge. Combine the evidence from all
// affected blocks, breaking ties in presentation order.
inline Fields choose(const Picture &a, const Picture &b, bool bottom_first) {
  constexpr int block = 8;
  constexpr int required = block * block * 3 / 4;
  const auto &p = a.planes[0], &q = b.planes[0];
  bool striped = false;
  int64_t cost = 0;
  for (int y = 0; y + block <= p.height; y += block) {
    const int end = std::min(y + block, p.height - 2);
    for (int x = 0; x + block <= p.width; x += block) {
      std::array<int, 2> bright{};
      for (int r = std::max(y, 2); r < end; ++r) {
        if (std::max(bright[0], bright[1]) + (end - r) * block < required)
          break;
        auto top = row(a, b, bottom_first, 0, r - 2);
        auto above = row(a, b, bottom_first, 0, r - 1);
        auto center = row(a, b, bottom_first, 0, r);
        auto below = row(a, b, bottom_first, 0, r + 1);
        auto bottom = row(a, b, bottom_first, 0, r + 2);
        for (int c = x; c < x + block; ++c) {
          if (std::abs(p.data[r * p.stride + c] - q.data[r * q.stride + c]) < 8)
            continue;
          if (std::min({top[c], center[c], bottom[c]}) - std::max(above[c], below[c]) >= 10)
            ++bright[r % 2];
          else if (std::min(above[c], below[c]) - std::max({top[c], center[c], bottom[c]}) >= 10)
            ++bright[1 - r % 2];
        }
      }
      if (std::max(bright[0], bright[1]) >= required) {
        striped = true;
        cost += boundary_cost(p, q, bottom_first, x, y);
      }
    }
  }
  if (!striped)
    return Fields::both;
  return cost <= 0 ? Fields::earlier : Fields::later;
}

// Retain stationary detail. A single matching sample can occur by chance
// in a moving area, so compare its vertical neighbours as well.
inline void interpolate(const Plane &kept, const Plane &other, int y, uint8_t *dst, int step) {
  const int upper = y == 0 ? 1 : y - 1;
  const int lower = y + 1 == kept.height ? y - 1 : y + 1;
  auto above = kept.data + upper * kept.stride;
  auto below = kept.data + lower * kept.stride;
  auto current = kept.data + y * kept.stride;
  auto woven = other.data + y * other.stride;
  auto other_above = other.data + upper * other.stride;
  auto other_below = other.data + lower * other.stride;
  for (int x = 0; x < kept.width; ++x) {
    auto value = woven[x];
    if (current[x] != value || above[x] != other_above[x] || below[x] != other_below[x])
      value = std::clamp(value, std::min(above[x], below[x]), std::max(above[x], below[x]));
    dst[x * step] = value;
  }
}

// Reject a proposed weave with locally alternating bright/dark scanlines.
// Requiring the pattern on consecutive lines avoids rejecting a single edge.
inline bool clean(const Picture &a, const Picture &b, bool bottom_first) {
  for (size_t i = 0; i < a.count; ++i) {
    const auto &p = a.planes[i];
    for (int y = 1; y + 2 < p.height; ++y) {
      const auto *u = row(a, b, bottom_first, i, y - 1);
      const auto *v = row(a, b, bottom_first, i, y);
      const auto *w = row(a, b, bottom_first, i, y + 1);
      const auto *z = row(a, b, bottom_first, i, y + 2);
      int streak = 0;
      for (int x = 0; x < p.width; ++x) {
        int d = v[x] - w[x];
        if ((d > 32 && v[x] - u[x] > 32 && z[x] - w[x] > 32) ||
            (d < -32 && u[x] - v[x] > 32 && w[x] - z[x] > 32)) {
          if (++streak >= 4)
            return false;
        } else {
          streak = 0;
        }
      }
    }
  }
  return true;
}
} // namespace kirino::telecine
