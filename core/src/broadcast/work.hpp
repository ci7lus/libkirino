// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "si/si_work.hpp"

namespace kirino::broadcast {
struct BroadcastWorkScope {
  KirinoBroadcastWorkCounters &destination;
  kirino::analysis::WorkCounts before = kirino::analysis::work_counts;

  ~BroadcastWorkScope() {
    const auto &after = kirino::analysis::work_counts;
    destination.parse += after.parse - before.parse;
    destination.text_decode += after.text_decode - before.text_decode;
    destination.raw_copy += after.raw_copy - before.raw_copy;
    destination.collection_build += after.collection_build - before.collection_build;
    destination.index_build += after.index_build - before.index_build;
    destination.assembly += after.assembly - before.assembly;
    destination.clock_snapshot += after.clock_snapshot - before.clock_snapshot;
    destination.clock_publication += after.clock_publication - before.clock_publication;
    destination.module_metadata_copies +=
        after.module_metadata_copies - before.module_metadata_copies;
    destination.module_metadata_copy_bytes +=
        after.module_metadata_copy_bytes - before.module_metadata_copy_bytes;
    destination.resource_metadata_copies +=
        after.resource_metadata_copies - before.resource_metadata_copies;
    destination.resource_metadata_copy_bytes +=
        after.resource_metadata_copy_bytes - before.resource_metadata_copy_bytes;
    destination.resource_comparisons += after.resource_comparisons - before.resource_comparisons;
    destination.module_visits += after.module_visits - before.module_visits;
    destination.roster_visits += after.roster_visits - before.roster_visits;
    destination.change_visits += after.change_visits - before.change_visits;
    destination.cache_equal_items += after.cache_equal_items - before.cache_equal_items;
    destination.cache_equal_bytes += after.cache_equal_bytes - before.cache_equal_bytes;
    destination.assembly_copy_bytes += after.assembly_copy_bytes - before.assembly_copy_bytes;
    destination.ingress_copy_bytes += after.ingress_copy_bytes - before.ingress_copy_bytes;
    destination.body_copy_bytes += after.body_copy_bytes - before.body_copy_bytes;
    destination.full_reads += after.full_reads - before.full_reads;
    destination.resource_descriptor_builds +=
        after.resource_descriptor_builds - before.resource_descriptor_builds;
    destination.delta_reads += after.delta_reads - before.delta_reads;
  }
};
} // namespace kirino::broadcast
