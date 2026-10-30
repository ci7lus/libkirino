// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "timing/timestamp_domain.hpp"
#include <iostream>
#include <limits>
using namespace kirino::time;

int main() {
  try {
    constexpr int64_t wrap = int64_t{1} << 33;
    TimestampNormalizer normalizer({{1, 90000}, 33});
    TimestampOutput out;
    CHECK(normalizer.valid());
    CHECK_EQ(normalizer.normalize({wrap - 900, wrap - 1800, 3000, false}, out),
             NormalizeStatus::ok);
    CHECK(out.pts_ticks);
    CHECK_EQ(*out.pts_ticks, wrap - 900);
    CHECK_EQ(normalizer.normalize({900, 0, 3000, false}, out), NormalizeStatus::ok);
    CHECK_EQ(*out.pts_ticks, wrap + 900);
    CHECK_EQ(*out.dts_ticks, wrap);
    CHECK_EQ(*out.duration_ticks, 3000);
    normalizer.reset();
    for (auto [pts, dts] : {std::pair<int64_t, int64_t>{9000, 0}, {3000, 3000}, {6000, 6000}}) {
      CHECK_EQ(normalizer.normalize({pts, dts, 3000, false}, out), NormalizeStatus::ok);
      CHECK_EQ(*out.pts_ticks, pts);
      CHECK_EQ(*out.dts_ticks, dts);
    }
    // FFmpeg may already have unwrapped or signed timestamps; do not wrap
    // twice.
    normalizer.reset();
    CHECK_EQ(normalizer.normalize({wrap + 6000, wrap + 3000, 3000, false}, out),
             NormalizeStatus::ok);
    CHECK_EQ(*out.pts_ticks, wrap + 6000);
    normalizer.reset();
    CHECK_EQ(normalizer.normalize({-3000, -6000, 3000, false}, out), NormalizeStatus::ok);
    CHECK_EQ(*out.pts_ticks, -3000);
    TimestampNormalizer exact({{1001, 30000}, std::nullopt});
    CHECK_EQ(exact.normalize({1, 1, 1, false}, out), NormalizeStatus::ok);
    CHECK_EQ(*out.pts_ticks, 1);
    CHECK_EQ(*out.pts_us, 33367);
    int64_t unchanged = 123;
    CHECK(!rescale_to_microseconds(std::numeric_limits<int64_t>::max(), {1, 1}, unchanged));
    CHECK_EQ(unchanged, 123);
    int order = 7;
    const auto maximum = std::numeric_limits<uint64_t>::max();
    CHECK(compare_fractions(maximum - 1, maximum, maximum - 2, maximum - 1, order));
    CHECK_EQ(order, 1);
    CHECK(compare_fractions(maximum - 2, maximum - 1, maximum - 1, maximum, order));
    CHECK_EQ(order, -1);
    CHECK(compare_fractions(maximum, maximum, 1, 1, order));
    CHECK_EQ(order, 0);
    CHECK(compare_fractions(0, maximum, 0, 1, order));
    CHECK_EQ(order, 0);
    CHECK(!compare_fractions(1, 0, 1, 1, order));
    CHECK_EQ(order, 0);
    CHECK(!compare_fractions(1, 1, 1, 0, order));
    CHECK_EQ(order, 0);
    std::cout << "PASS wrap_and_reorder and exact source ticks\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
