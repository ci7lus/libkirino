// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <kirino/broadcast.h>

namespace kirino::analysis {
enum class Work {
  parse,
  text_decode,
  raw_copy,
  collection_build,
  index_build,
  assembly,
  clock_snapshot,
  clock_publication,
  module_metadata_copies,
  module_metadata_copy_bytes,
  resource_metadata_copies,
  resource_metadata_copy_bytes,
  resource_comparisons,
  module_visits,
  roster_visits,
  change_visits,
  cache_equal_items,
  cache_equal_bytes,
  body_copy_bytes,
  assembly_copy_bytes,
  ingress_copy_bytes,
  full_reads,
  delta_reads,
  resource_descriptor_builds
};
using WorkCounts = KirinoBroadcastWorkCounters;
inline thread_local WorkCounts work_counts{};

inline void count_work(Work kind, size_t n = 1) {
  switch (kind) {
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
  case Work::index_build:
    work_counts.index_build += n;
    break;
  case Work::assembly:
    work_counts.assembly += n;
    break;
  case Work::clock_snapshot:
    work_counts.clock_snapshot += n;
    break;
  case Work::clock_publication:
    work_counts.clock_publication += n;
    break;
  case Work::module_metadata_copies:
    work_counts.module_metadata_copies += n;
    break;
  case Work::module_metadata_copy_bytes:
    work_counts.module_metadata_copy_bytes += n;
    break;
  case Work::resource_metadata_copies:
    work_counts.resource_metadata_copies += n;
    break;
  case Work::resource_metadata_copy_bytes:
    work_counts.resource_metadata_copy_bytes += n;
    break;
  case Work::resource_comparisons:
    work_counts.resource_comparisons += n;
    break;
  case Work::module_visits:
    work_counts.module_visits += n;
    break;
  case Work::roster_visits:
    work_counts.roster_visits += n;
    break;
  case Work::change_visits:
    work_counts.change_visits += n;
    break;
  case Work::cache_equal_items:
    work_counts.cache_equal_items += n;
    break;
  case Work::cache_equal_bytes:
    work_counts.cache_equal_bytes += n;
    break;
  case Work::assembly_copy_bytes:
    work_counts.assembly_copy_bytes += n;
    break;
  case Work::ingress_copy_bytes:
    work_counts.ingress_copy_bytes += n;
    break;
  case Work::body_copy_bytes:
    work_counts.body_copy_bytes += n;
    break;
  case Work::full_reads:
    work_counts.full_reads += n;
    break;
  case Work::resource_descriptor_builds:
    work_counts.resource_descriptor_builds += n;
    break;
  case Work::delta_reads:
    work_counts.delta_reads += n;
    break;
  }
}
} // namespace kirino::analysis
