// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "information.hpp"

namespace kirino::mmt {
uint64_t route_generation(const Information *, uint32_t context) noexcept;
KirinoSIAssociationView associate(const Information &, TableSource, uint16_t service,
                                  uint8_t version, uint8_t section_mask);
} // namespace kirino::mmt
