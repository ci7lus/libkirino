// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "information.hpp"

namespace kirino::mmt {
uint64_t route_generation(const Information *, const ContextKey &context) noexcept;

struct PackageTarget {
  ContextKey context;
  uint16_t packet = 0;
  bool found = false, ambiguous = false;
};

PackageTarget package_target(const Information &, const PackageRoster &,
                             const PackageRoster::Location &) noexcept;
bool location_matches(const PackageRoster &, const PackageRoster::Location &, const ContextKey &,
                      const UdpFlow *) noexcept;
bool association_candidate(const Information &, TableSource, uint16_t service, KirinoServiceID);
KirinoSIAssociationView associate(const Information &, TableSource, uint16_t service,
                                  uint8_t version, uint8_t section_mask);
} // namespace kirino::mmt
