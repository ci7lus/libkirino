// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "bit_parser.hpp"
#include "budget.hpp"
#include "si/si_internal.hpp"
#include <kirino/broadcast.h>
#include <map>

namespace kirino::broadcast {
using CatalogParsed =
    std::variant<ProgramAssociationSection, ProgramMapSection, si::SdtSnapshot, TSBITParsedSection>;

struct CatalogSection {
  std::shared_ptr<const analysis::SectionData> receipt;
  std::vector<std::byte> wire;
  CatalogParsed parsed;
  KirinoServiceID service{};
  std::unique_ptr<BroadcastLease> lease;

  template <class T> const T &get() const {
    if constexpr (!std::is_same_v<T, TSBITParsedSection>)
      if (receipt)
        return std::get<T>(receipt->parsed);
    return std::get<T>(parsed);
  }
};

struct CatalogTable {
  std::map<uint8_t, std::shared_ptr<const CatalogSection>> published, pending;
  uint8_t version = 0, pending_version = 0, last = 0;
  bool conflict = false, invalid = false;
  std::set<uint8_t> reobserved;
};

struct ServiceContent {
  std::vector<std::shared_ptr<const CatalogSection>> sections;
  std::vector<KirinoBroadcastComponentView> components;
  std::vector<std::vector<KirinoBroadcastDescriptorView>> descriptors;
  std::vector<std::vector<KirinoBroadcastCarouselView>> carousels;
  std::vector<KirinoBroadcastDescriptorView> program_descriptors;
  KirinoBroadcastServiceView view{};
  std::unique_ptr<BroadcastLease> lease;
};

struct BITContent {
  std::vector<std::shared_ptr<const CatalogSection>> sections;
  std::vector<KirinoBroadcastBroadcasterView> broadcasters;
  std::vector<std::vector<KirinoBroadcastDescriptorView>> descriptors;
  std::vector<KirinoBroadcastDescriptorView> network;
  std::vector<std::vector<KirinoBroadcastBITServiceView>> services;
  std::vector<std::vector<KirinoBroadcastTerrestrialView>> terrestrial;
  std::vector<std::vector<KirinoBroadcastAffiliationView>> affiliations;
  KirinoBroadcastBITView view{};
  std::unique_ptr<BroadcastLease> lease;
};

struct CatalogContent {
  std::map<uint16_t, std::shared_ptr<const ServiceContent>> service_index;
  std::map<uint16_t, std::shared_ptr<const BITContent>> bit_index;
  std::vector<KirinoBroadcastServiceView> services;
  std::vector<KirinoBroadcastBITView> bits;
  std::vector<uint16_t> pids, pmt_pids;
  size_t component_count = 0;
  std::unique_ptr<BroadcastLease> lease;
};

struct CatalogRequest {
  uint32_t mask = 0;
  std::vector<uint16_t> services, raw_pids;
  std::vector<uint8_t> components;
};

class Catalog {
  using Key = std::tuple<uint16_t, uint8_t, uint16_t>;
  std::map<Key, CatalogTable> tables_;
  std::shared_ptr<BroadcastBudget> budget_;
  KirinoBroadcastLimits limits_;
  CatalogRequest request_;
  std::map<uint16_t, uint16_t> routes_;
  std::map<uint16_t, uint16_t> onids_;
  std::optional<uint16_t> tsid_;
  bool pat_complete_ = false;
  bool dirty_ = false, lost_ = false;
  uint32_t lost_reasons_ = 0;
  uint64_t evaluated_revision_ = UINT64_MAX;
  std::shared_ptr<const ServiceContent> service_content(uint16_t, const CatalogTable &);
  std::shared_ptr<const BITContent> bit_content(uint16_t, const CatalogTable &);

public:
  std::shared_ptr<const CatalogContent> content;
  KirinoAcquisitionItem state{};
  uint64_t revision = 0, state_revision = 0;
  Catalog(std::shared_ptr<BroadcastBudget>, KirinoBroadcastLimits, CatalogRequest);
  TSSectionStatus accept(const TSSectionObservation &, std::shared_ptr<const analysis::SectionData>,
                         KirinoServiceID);
  bool requested_service(uint16_t) const;
  bool current_service(uint16_t) const;
  bool current_components() const;
  bool requested_component(uint8_t) const;
  void publish();
  void gap(uint32_t reasons = KIRINO_ACQUISITION_REASON_LIMIT);
};
} // namespace kirino::broadcast
