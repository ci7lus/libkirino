// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>

namespace kirino::analysis {
enum class Work {
  parse,
  text_decode,
  raw_copy,
  collection_build,
  index_build,
  assembly,
  clock_snapshot,
  clock_publication
};
#ifdef KIRINO_SI_TEST_WORK
struct WorkCounts {
  size_t parse = 0, text_decode = 0, raw_copy = 0, collection_build = 0, assembly = 0,
         clock_snapshot = 0, clock_publication = 0, index_build = 0;
};

inline thread_local WorkCounts work_counts;

inline void count_work(Work kind, size_t n = 1) {
  switch (kind) {
  case Work::index_build:
    work_counts.index_build += n;
    break;
  case Work::parse:
    work_counts.parse += n;
    break;
  case Work::text_decode:
    work_counts.text_decode += n;
    break;
  case Work::raw_copy:
    work_counts.raw_copy += n;
    break;
  case Work::collection_build:
    work_counts.collection_build += n;
    break;
  case Work::clock_snapshot:
    work_counts.clock_snapshot += n;
    break;
  case Work::clock_publication:
    work_counts.clock_publication += n;
    break;
  case Work::assembly:
    work_counts.assembly += n;
    break;
  }
}
#else
[[gnu::always_inline]] inline void count_work(Work, size_t = 1) {}
#endif
} // namespace kirino::analysis
