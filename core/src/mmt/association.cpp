// SPDX-License-Identifier: MPL-2.0
#include "association.hpp"
#include <algorithm>

namespace kirino::mmt {
uint64_t route_generation(const Information *root, uint32_t context) noexcept {
  if (root)
    for (const auto &binding : root->flows)
      if (binding->context_id == context)
        return binding->generation;
  return 0;
}

namespace {
bool current(const Information &root, const ScopeReceipt &receipt) {
  return receipt.route_generation &&
         receipt.route_generation == route_generation(&root, receipt.subject.source.context_id);
}

bool same_scope(const TableSource &a, const TableSource &b) {
  return a.original_network_id == b.original_network_id && a.tlv_stream_id == b.tlv_stream_id;
}

struct Target {
  uint32_t context = 0;
  uint16_t packet = 0;
  bool found = false, ambiguous = false;
};

Target target(const Information &root, const PackageRoster &roster,
              const PackageRoster::Location &location) {
  if (location.type == 0 && location.packet_id)
    return {roster.context_id, *location.packet_id, true, false};
  const size_t width = location.type == 1 ? 4 : location.type == 2 ? 16 : 0;
  if (!width || location.bytes.size() != 1 + 2 * width + 4)
    return {};
  const auto &bytes = location.bytes;
  const auto port = uint16_t((bytes[1 + 2 * width] << 8) | bytes[2 + 2 * width]);
  const auto packet = uint16_t((bytes[3 + 2 * width] << 8) | bytes[4 + 2 * width]);
  Target result;
  for (const auto &binding : root.flows) {
    const auto &flow = binding->flow;
    if (flow.ip_version != (width == 4 ? 4 : 6) || flow.destination_port != port ||
        !std::equal(bytes.begin() + 1, bytes.begin() + 1 + width, flow.source.begin()) ||
        !std::equal(bytes.begin() + 1 + width, bytes.begin() + 1 + 2 * width,
                    flow.destination.begin()))
      continue;
    if (result.found)
      result.ambiguous = true;
    else {
      result.context = binding->context_id;
      result.packet = packet;
      result.found = true;
    }
  }
  return result;
}
} // namespace

KirinoSIAssociationView associate(const Information &root, TableSource source, uint16_t sid,
                                  uint8_t version, uint8_t mask) {
  if (source.table_id != 0x8b && source.table_id != 0x9f)
    return {};
  const ProgramSubject key{source, uint16_t(source.table_id == 0x9f ? 0 : sid)};
  const bool received =
      std::any_of(root.scope_receipts.begin(), root.scope_receipts.end(), [&](const auto &receipt) {
        return receipt.subject == key && receipt.version == version &&
               (receipt.section_mask & mask) == mask && current(root, receipt);
      });
  if (!received || !root.inventory)
    return {};
  KirinoSIAssociationView result{};
  const std::vector<uint8_t> *advertised_package = nullptr;
  Target advertised_route;
  bool unresolved = false;
  for (const auto &roster : root.rosters) {
    if (!roster->route_generation ||
        roster->route_generation != route_generation(&root, roster->context_id))
      continue;
    const TableSource *scope = nullptr;
    bool conflicting = false, compatible = false;
    for (const auto &receipt : root.scope_receipts) {
      const auto &candidate = receipt.subject.source;
      if (candidate.context_id != roster->context_id || !current(root, receipt))
        continue;
      compatible |= same_scope(candidate, source);
      if (scope && !same_scope(*scope, candidate))
        conflicting = true;
      else
        scope = &candidate;
    }
    if (!compatible)
      continue;
    if (conflicting)
      return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
    for (const auto &location : roster->packages) {
      const auto &package = location.package;
      if (package.size() < 2 ||
          uint16_t((package[package.size() - 2] << 8) | package.back()) != sid)
        continue;
      if (advertised_package && *advertised_package != package)
        return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
      advertised_package = &package;
      const auto route = target(root, *roster, location);
      if (route.ambiguous)
        return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
      if (!route.found) {
        unresolved = true;
        continue;
      }
      if (advertised_route.found &&
          (advertised_route.context != route.context || advertised_route.packet != route.packet))
        return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
      advertised_route = route;
      const auto generation = route_generation(&root, route.context);
      for (const auto &service : root.inventory->services) {
        if (!service.mpt_acquired || service.transport.context != route.context ||
            service.transport.package != package || service.mpt_source_packet != route.packet)
          continue;
        const bool proven = std::any_of(
            root.mpt_evidence.begin(), root.mpt_evidence.end(), [&](const auto &evidence) {
              return evidence->id.value == service.id.value &&
                     evidence->route_generation == generation && generation &&
                     evidence->source_packet_id == route.packet;
            });
        if (!proven)
          continue;
        if (result.state == KIRINO_SI_ASSOCIATION_BOUND && result.service.value != service.id.value)
          return {KIRINO_SI_ASSOCIATION_AMBIGUOUS, {}};
        result = {KIRINO_SI_ASSOCIATION_BOUND, service.id};
      }
    }
  }
  return unresolved ? KirinoSIAssociationView{} : result;
}
} // namespace kirino::mmt
