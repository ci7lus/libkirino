// SPDX-License-Identifier: MPL-2.0
#include "si_fixture.hpp"
#include <string_view>
using namespace si_test;

static void check_text(Bytes raw, std::string_view utf8, bool complete, size_t invalid) {
  Input i;
  i.add(0, pat());
  i.add(0x100, pmt());
  i.add(0x11, sdt(0, raw));
  auto a = analysis();
  feed(a.get(), i);
  auto s = snapshot(a.get());
  CHECK_EQ(view(s).service_count, 1);
  const auto &t = view(s).services[0].name;
  CHECK_EQ(t.raw_size, raw.size());
  CHECK(std::equal(raw.begin(), raw.end(), t.raw));
  CHECK_EQ(std::string_view(t.utf8, t.utf8_size), utf8);
  CHECK_EQ(t.complete, complete);
  CHECK_EQ(t.invalid_count, invalid);
}

void text_tests() {
  check_text({0x46, 0x7c, 0x4b, 0x5c}, "日本", true, 0);
  check_text({0x1b, 0x28, 0x4a, 'A'}, "Ａ", true, 0);
  check_text({0x0e, 0x89, 'A'}, "A", false, 1);
  check_text({0xa2}, "あ", true, 0);
  check_text({0x1b, 0x24, 0x3b, 0x7a, 0x50}, "🅊", true, 0);
  check_text({0x1b}, "", false, 1);
  check_text({0x46}, "", false, 1);
  check_text({0x1b, 0x28, 0x20, 0x41, 0x21}, "", false, 1);
  check_text({0x1b, 0x28, 0x20, 0x41, 0x21, 0x22}, "", false, 2);
  check_text({}, "", true, 0);
}
