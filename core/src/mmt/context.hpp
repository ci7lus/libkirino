// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/types.h"
#include <algorithm>
#include <array>
#include <compare>
#include <variant>

namespace kirino::mmt {
struct UdpFlow {
  uint8_t ip_version = 0;
  std::array<uint8_t, 16> source{}, destination{};
  uint16_t source_port = 0, destination_port = 0;
  auto operator<=>(const UdpFlow &) const = default;
};

struct HcfbContext {
  uint16_t cid = 0;
  auto operator<=>(const HcfbContext &) const = default;
};

struct OrdinaryUdpContext {
  UdpFlow flow;
  auto operator<=>(const OrdinaryUdpContext &) const = default;
};

using ContextKey = std::variant<HcfbContext, OrdinaryUdpContext>;

inline KirinoMMTNetworkFlow network_flow(const UdpFlow &flow) noexcept {
  KirinoMMTNetworkFlow view{};
  view.ip_version = flow.ip_version;
  std::copy(flow.source.begin(), flow.source.end(), view.source);
  std::copy(flow.destination.begin(), flow.destination.end(), view.destination);
  view.source_port = flow.source_port;
  view.destination_port = flow.destination_port;
  return view;
}

inline KirinoMMTContextView context_view(const ContextKey &context) noexcept {
  KirinoMMTContextView view{};
  if (const auto cid = std::get_if<HcfbContext>(&context)) {
    view.kind = KIRINO_MMT_CONTEXT_HCFB;
    view.value.hcfb_cid = cid->cid;
  } else {
    view.kind = KIRINO_MMT_CONTEXT_ORDINARY_UDP;
    view.value.ordinary_udp = network_flow(std::get<OrdinaryUdpContext>(context).flow);
  }
  return view;
}

inline bool context_matches(const KirinoMMTContextView &view, const ContextKey &context) noexcept {
  if (const auto cid = std::get_if<HcfbContext>(&context))
    return view.kind == KIRINO_MMT_CONTEXT_HCFB && view.value.hcfb_cid == cid->cid;
  if (view.kind != KIRINO_MMT_CONTEXT_ORDINARY_UDP)
    return false;
  const auto &flow = std::get<OrdinaryUdpContext>(context).flow;
  const auto &other = view.value.ordinary_udp;
  return flow.ip_version == other.ip_version && flow.source_port == other.source_port &&
         flow.destination_port == other.destination_port &&
         std::equal(flow.source.begin(), flow.source.end(), other.source) &&
         std::equal(flow.destination.begin(), flow.destination.end(), other.destination);
}
} // namespace kirino::mmt
