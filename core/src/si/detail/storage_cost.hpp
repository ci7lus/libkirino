// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>

namespace kirino::storage {
// Shared owners carry their own reservation and are not traversed here.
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
    FIELD(name);
    FIELD(broadcasters);
    FIELD(network_descriptors);
    FIELD(terrestrial_descriptors);
    FIELD(affiliation_ids);
    FIELD(affiliation_broadcasters);
    FIELD(private_bytes);
    FIELD(sections);
    FIELD(terrestrial);
    FIELD(affiliations);
    FIELD(network);
    FIELD(bytes);
    FIELD(program_descriptors);
#undef FIELD
  }
  return n;
}
} // namespace kirino::storage
