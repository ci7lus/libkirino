// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "decode/telecine.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

using namespace kirino::telecine;

namespace {
constexpr int width = 80, height = 48;

struct Image {
  std::array<std::vector<uint8_t>, 3> storage;
  Picture picture{};

  void set(int first, int second, bool bottom, bool nv12) {
    picture.count = nv12 ? 2 : 3;
    for (size_t i = 0; i < picture.count; ++i) {
      auto w = i && !nv12 ? width / 2 : width;
      auto h = i ? height / 2 : height;
      auto stride = w + 17;
      auto &data = storage[i];
      data.resize(size_t(stride) * h, 255);
      for (int y = 0; y < h; ++y) {
        int id = (bool(y % 2) == bottom) ? first : second;
        for (int x = 0; x < w; ++x)
          data[size_t(y) * stride + x] = 16 + (id * 59 + x + i * 7) % 213;
      }
      picture.planes[i] = {data.data(), stride, w, h};
    }
  }
};

struct Cycle {
  std::array<Image, 5> frames;
  bool bottom;

  Cycle(std::array<int, 10> sequence, bool bff, bool nv12) : bottom(bff) {
    for (size_t i = 0; i < frames.size(); ++i)
      frames[i].set(sequence[2 * i], sequence[2 * i + 1], bottom, nv12);
  }

  std::array<Difference, 4> differences() const {
    std::array<Difference, 4> comparisons;
    for (size_t i = 0; i < comparisons.size(); ++i)
      comparisons[i] = compare(frames[i].picture, frames[i + 1].picture, bottom);
    return comparisons;
  }

  Phase detect(Phase expected = Phase::none) const { return phase(differences(), expected); }

  Support supports(Phase known) const { return support(differences(), known); }
};

void known_phase(bool bff, bool nv12) {
  struct Case {
    std::array<int, 10> fields;
    Support two_three, three_two;
  };

  constexpr auto none = Support::none, still = Support::still, motion = Support::motion;
  for (const auto &test : std::array<Case, 8>{{
           // Every picture differs, so only one phase fits.
           {{0, 0, 1, 1, 1, 2, 2, 3, 3, 3}, motion, none},
           {{0, 0, 0, 1, 1, 2, 2, 2, 3, 3}, none, motion},
           // Held drawings change at some of the picture boundaries.
           {{0, 0, 1, 1, 1, 1, 1, 1, 1, 1}, motion, none},
           {{0, 0, 0, 0, 0, 1, 1, 1, 1, 1}, motion, motion},
           {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, still, still},
           // Interlaced motion and 30 pictures per second fit neither.
           {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}, none, none},
           {{0, 0, 1, 1, 2, 2, 3, 3, 4, 4}, none, none},
           // A change inside a picture can miss the repeated fields.
           {{0, 0, 0, 0, 1, 1, 1, 1, 1, 1}, none, motion},
       }}) {
    Cycle cycle(test.fields, bff, nv12);
    CHECK(cycle.supports(Phase::two_three) == test.two_three);
    CHECK(cycle.supports(Phase::three_two) == test.three_two);
    CHECK(cycle.supports(Phase::none) == Support::none);
  }
  for (int change = 1; change < 10; ++change) {
    std::array<int, 10> fields{};
    std::fill(fields.begin() + change, fields.end(), 1);
    const auto differences = Cycle(fields, bff, nv12).differences();
    // The repeated fields catch a change that this comparison cannot see.
    auto accepts = [&](Phase known) {
      return support(differences, known) != none && changes_between_pictures(differences, known);
    };
    CHECK(accepts(Phase::two_three) == (change == 2 || change == 5 || change == 7));
    CHECK(accepts(Phase::three_two) == (change == 3 || change == 5 || change == 8));
    CHECK(!accepts(Phase::none));
  }
  // A fade in every field moves no edge, but the repeated fields change too.
  std::array<Difference, 4> fade;
  for (auto &comparison : fade)
    comparison = {Field{4}, Field{4}};
  CHECK(support(fade, Phase::two_three) == Support::none);
  CHECK(support(fade, Phase::three_two) == Support::none);
  // Compression noise is not motion. A small moving patch in a field that
  // should repeat is, although it barely changes the mean.
  Cycle held({0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, bff, nv12);
  auto &repeated = held.frames[2];
  for (size_t c = 0; c < repeated.picture.count; ++c) {
    size_t offset = bff ? repeated.picture.planes[c].stride : 0;
    repeated.storage[c][offset] ^= 3;
    CHECK(held.supports(Phase::two_three) == Support::still);
    for (int j = 0; j < 6; ++j)
      repeated.storage[c][offset + j] ^= 128;
    CHECK(held.supports(Phase::two_three) == Support::none);
    for (int j = 0; j < 6; ++j)
      repeated.storage[c][offset + j] ^= 128;
  }
}

void faint_combing(bool bff, bool nv12) {
  Image a, b;
  a.set(0, 0, bff, nv12);
  b.set(0, 0, bff, nv12);
  // Combining two locally flat but different levels creates fine stripes.
  // The same pattern in both sources is stationary picture detail.
  auto patch = [](Image &image, int even, int odd) {
    const auto &p = image.picture.planes[0];
    for (int y = 6; y < 18; ++y)
      std::fill_n(image.storage[0].data() + y * p.stride + 16, 8, y % 2 ? odd : even);
  };
  patch(a, 120, 120);
  patch(b, 130, 130);
  CHECK(clean(a.picture, b.picture, bff));
  CHECK(choose(a.picture, b.picture, bff) != Fields::both);
  CHECK(choose(b.picture, a.picture, bff) != Fields::both);
  patch(b, 122, 122);
  CHECK(choose(a.picture, b.picture, bff) == Fields::both);
  patch(a, 120, 130);
  patch(b, 120, 130);
  CHECK(choose(a.picture, b.picture, bff) == Fields::both);
}

void field_choice(bool bff, bool nv12) {
  Image a, b;
  a.set(0, 0, bff, nv12);
  b.set(0, 0, bff, nv12);
  const auto &p = a.picture.planes[0];
  const auto &q = b.picture.planes[0];
  for (int y = 0; y < height; ++y) {
    std::fill_n(a.storage[0].data() + y * p.stride, width, 118);
    std::fill_n(b.storage[0].data() + y * q.stride, width, 118);
  }
  // Neither edge of the damaged area lies on the detection grid.
  for (int y = 2; y < 18; ++y)
    std::fill_n(a.storage[0].data() + y * p.stride + 3, 16, 130);
  CHECK(choose(a.picture, b.picture, bff) == Fields::later);
  CHECK(choose(b.picture, a.picture, bff) == Fields::earlier);
  // A larger mismatch on the right edge must also participate.
  for (int y = 22; y < 34; ++y)
    std::fill_n(b.storage[0].data() + y * q.stride + width - 8, 8, 96);
  CHECK(choose(a.picture, b.picture, bff) == Fields::earlier);
  CHECK(choose(b.picture, a.picture, bff) == Fields::later);
  for (int y = 6; y < 18; ++y)
    std::fill_n(a.storage[0].data() + y * p.stride + 8, 8, 176);
  CHECK(!clean(a.picture, b.picture, bff));
}

void missing_lines() {
  const uint8_t pixels[] = {80, 30, 120, 230, 90, 70, 124, 28};
  const Plane p{pixels, 2, 2, 4};
  const uint8_t woven[] = {110, 50, 0, 110, 50, 0, 110, 50, 0, 110, 50, 0};
  const Plane q{woven, 3, 2, 4};
  std::array<uint8_t, 4> dst{};
  interpolate(p, q, 0, dst.data(), 2);
  CHECK(dst[0] == 120 && dst[2] == 230);
  interpolate(p, q, 1, dst.data() + 1, 2);
  CHECK(dst[0] == 120 && dst[1] == 90 && dst[2] == 230 && dst[3] == 50);
  interpolate(p, q, 3, dst.data(), 1);
  CHECK(dst[0] == 90 && dst[1] == 70);
  interpolate(p, p, 1, dst.data(), 1);
  CHECK(dst[0] == 120 && dst[1] == 230);
}

void exercise(bool bff, bool nv12) {
  faint_combing(bff, nv12);
  field_choice(bff, nv12);
  known_phase(bff, nv12);
  Cycle two({0, 0, 1, 1, 1, 2, 2, 3, 3, 3}, bff, nv12);
  Cycle three({0, 0, 0, 1, 1, 2, 2, 2, 3, 3}, bff, nv12);
  CHECK(two.detect() == Phase::two_three);
  CHECK(three.detect() == Phase::three_two);
  for (auto *cycle : {&two, &three}) {
    auto pattern = cycle->detect();
    size_t i = 0;
    for (size_t n = 0; n < 4; ++n) {
      const auto &a = cycle->frames[i].picture;
      auto consume = inputs(pattern, n);
      const auto &b = cycle->frames[i + consume - 1].picture;
      CHECK(clean(a, b, bff));
      for (size_t c = 0; c < a.count; ++c)
        for (int y = 0; y < a.planes[c].height; ++y)
          CHECK(row(a, b, bff, c, y)[0] == 16 + (n * 59 + c * 7) % 213);
      i += consume;
    }
    CHECK(i == 5);
  }
  CHECK(!clean(two.frames[0].picture, two.frames[1].picture, bff));
  for (auto seq : std::array<std::array<int, 10>, 4>{{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                                                      {0, 1, 2, 3, 4, 5, 6, 7, 8, 9},
                                                      {0, 0, 1, 1, 2, 2, 3, 3, 4, 4},
                                                      {0, 0, 1, 1, 1, 2, 2, 2, 3, 3}}})
    CHECK(Cycle(seq, bff, nv12).detect() == Phase::none);
  // Mild compression noise must not hide a repeat. A moving patch in either
  // luma or chroma must not be hidden by a small frame-wide mean.
  auto &repeated = two.frames[2];
  auto stride = repeated.picture.planes[0].stride;
  repeated.storage[0][bff ? stride : 0] += 3;
  CHECK(two.detect() == Phase::two_three);
  for (size_t c = 0; c < repeated.picture.count; ++c) {
    size_t offset = bff ? repeated.picture.planes[c].stride : 0;
    for (int j = 0; j < 6; ++j)
      repeated.storage[c][offset + j] ^= 128;
    CHECK(two.detect() == Phase::none);
    CHECK(two.detect(Phase::two_three) == Phase::none);
    for (int j = 0; j < 6; ++j)
      repeated.storage[c][offset + j] ^= 128;
  }
}
} // namespace

int main() {
  missing_lines();
  for (bool bottom : {false, true})
    for (bool nv12 : {false, true})
      exercise(bottom, nv12);
}
