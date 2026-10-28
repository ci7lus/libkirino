// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
using namespace kirino::analysis;

const TableState &kirino::analysis::pf_table(const Table &table) {
  if (table.pf)
    return *table.pf;
  return table;
}

KirinoSIState kirino::analysis::pf_table_state(const Table &table) {
  return table_state(pf_table(table));
}

bool kirino::analysis::accept_pf(Table &table, const Section &section, uint8_t version,
                                 uint8_t number, size_t max_events) {
  auto &pair = *table.pf;
  if (number > 1)
    return false;
  if (!pair.published.empty() && pair.published_version == version) {
    auto found = pair.published.find(number);
    if (found == pair.published.end() || found->second.raw() != section.raw())
      pair.invalid = pair.conflict = true;
    return false;
  }
  if (!pair.pending.empty() && pair.pending_version != version) {
    pair.pending.clear();
    pair.conflict = pair.invalid = false;
  }
  if (pair.pending.empty()) {
    pair.pending_version = version;
    pair.last = 1;
    pair.conflict = pair.invalid = false;
  }
  if (auto found = pair.pending.find(number); found != pair.pending.end()) {
    if (found->second.raw() != section.raw()) {
      pair.invalid = pair.conflict = true;
      return false;
    }
  } else {
    if (pair.pending.size() == 1 && !pair.conflict) {
      size_t total = section.events;
      if (total > max_events)
        throw Limit{};
      for (const auto &[n, part] : pair.pending) {
        (void)n;
        if (part.events > max_events - total)
          throw Limit{};
        total += part.events;
      }
    }
    pair.pending.emplace(number, section);
  }
  if (pair.pending.size() != 2 || pair.conflict)
    return false;
  pair.published = std::move(pair.pending);
  pair.pending.clear();
  pair.published_version = version;
  pair.invalid = false;
  return true;
}
