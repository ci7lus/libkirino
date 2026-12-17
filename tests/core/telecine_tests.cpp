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

  Phase detect(Phase expected = Phase::none) const {
    std::array<Difference, 4> comparisons;
    for (size_t i = 0; i < comparisons.size(); ++i)
      comparisons[i] = compare(frames[i].picture, frames[i + 1].picture, bottom);
    return phase(comparisons, expected);
  }
};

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
  CHECK(striped(a.picture, b.picture, bff));
  CHECK(striped(b.picture, a.picture, bff));
  patch(b, 122, 122);
  CHECK(!striped(a.picture, b.picture, bff));
  patch(a, 120, 130);
  patch(b, 120, 130);
  CHECK(!striped(a.picture, b.picture, bff));
}

void exercise(bool bff, bool nv12) {
  faint_combing(bff, nv12);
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
  for (bool bottom : {false, true})
    for (bool nv12 : {false, true})
      exercise(bottom, nv12);
}
