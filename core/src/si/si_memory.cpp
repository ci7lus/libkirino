// SPDX-License-Identifier: MPL-2.0
#include "si_internal.hpp"
using namespace kirino::analysis;

namespace {
// Container capacity, including nested parser-owned copies, is charged once.
// Fixed structures/control blocks use conservative explicit reservations.
template <class T> size_t heap(const T &v) {
  size_t n = 0;
  if constexpr (requires {
                  v.capacity();
                  v.data();
                  typename T::value_type;
                }) {
    n += v.capacity() * sizeof(typename T::value_type);
    for (const auto &e : v)
      n += heap(e);
  } else if constexpr (requires {
                         v.has_value();
                         *v;
                       }) {
    if (v)
      n += heap(*v);
  } else {
#define FIELD(name)                                                                                \
  if constexpr (requires { v.name; })                                                              \
  n += heap(v.name)
    FIELD(raw);
    FIELD(utf8);
    FIELD(programs);
    FIELD(components);
    FIELD(languages);
    FIELD(bxml_info);
    FIELD(services);
    FIELD(events);
    FIELD(raw_section);
    FIELD(provider_name);
    FIELD(service_name);
    FIELD(descriptors);
    FIELD(extended_event_groups);
    FIELD(payload);
    FIELD(text);
    FIELD(event_name);
    FIELD(extended_text);
    FIELD(extended_items);
    FIELD(content_entries);
    FIELD(series_name);
    FIELD(event_group_references);
    FIELD(dcc_components);
    FIELD(parental_ratings);
    FIELD(ca_contract_info);
    FIELD(component_group_info);
    FIELD(ldt_linkage_info);
    FIELD(data_content_info);
    FIELD(description);
    FIELD(value);
    FIELD(joined_value);
    FIELD(items);
    FIELD(component_tags);
    FIELD(contract_verification);
    FIELD(fee_name);
    FIELD(groups);
    FIELD(ca_units);
    FIELD(entries);
    FIELD(short_events);
    FIELD(extended_fragments);
    FIELD(extended_groups);
    FIELD(fragment_items);
    FIELD(group_items);
    FIELD(genres);
    FIELD(selector_bytes);
    FIELD(component_refs);
    FIELD(selector_info);
    FIELD(carousels);
    FIELD(stored_carousels);
    FIELD(trailing_bytes);
#undef FIELD
  }
  return n;
}
} // namespace

Budget::Budget(const KirinoAnalysisConfig &c)
    : max_wire(c.max_bytes), max_parsed(c.max_parsed_bytes), max_storage(c.max_snapshot_bytes),
      max_handles(c.max_snapshots) {}

void Budget::add(Usage n) {
  std::lock_guard lock(mutex);
  if (n.wire > max_wire - used.wire || n.parsed > max_parsed - used.parsed ||
      n.storage > max_storage - used.storage || n.handles > max_handles - used.handles)
    throw Limit{};
  used.wire += n.wire;
  used.parsed += n.parsed;
  used.storage += n.storage;
  used.handles += n.handles;
}

void Budget::remove(Usage n) noexcept {
  std::lock_guard lock(mutex);
  used.wire -= n.wire;
  used.parsed -= n.parsed;
  used.storage -= n.storage;
  used.handles -= n.handles;
}

Usage Budget::usage() const {
  std::lock_guard lock(mutex);
  return used;
}

Reservation::Reservation(std::shared_ptr<Budget> b, Usage n) : budget(std::move(b)), charge(n) {
  budget->add(n);
}

Reservation::~Reservation() { budget->remove(charge); }

void SectionData::account(const std::shared_ptr<Budget> &budget) {
  size_t parsed_bytes =
      sizeof(SectionData) + 64 + std::visit([](const auto &v) { return heap(v); }, parsed);
  reservation = std::make_unique<Reservation>(
      budget, Usage{raw.capacity(), parsed_bytes, raw.capacity() + parsed_bytes, 0});
}

void Content::account(const std::shared_ptr<Budget> &budget) {
  size_t n = heap(owners) + heap(services) + heap(events);
  n += heap(component_storage) + heap(event_details) + heap(service_details);
  reservation = std::make_unique<Reservation>(budget, Usage{0, n, n + sizeof(Content) + 64, 0});
}

void Roster::account(const std::shared_ptr<Budget> &budget) {
  size_t n = heap(owners) + heap(sections) + heap(tables) + heap(programs);
  reservation = std::make_unique<Reservation>(budget, Usage{0, n, n + sizeof(Roster) + 64, 0});
}
