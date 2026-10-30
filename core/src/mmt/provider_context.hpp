// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "context.hpp"
#include <aribtlv/types.hpp>

namespace kirino::mmt {
inline UdpFlow from_provider(const aribtlv::UdpFlow &flow) {
  if (flow.ip_version != 4 && flow.ip_version != 6)
    throw api::Error{KIRINO_INVALID_DATA};
  UdpFlow result{flow.ip_version, flow.source, flow.destination, flow.source_port,
                 flow.destination_port};
  if (flow.ip_version == 4) {
    std::fill(result.source.begin() + 4, result.source.end(), 0);
    std::fill(result.destination.begin() + 4, result.destination.end(), 0);
  }
  return result;
}

inline ContextKey from_provider(const aribtlv::TransportContext &context) {
  if (const auto cid = std::get_if<aribtlv::HcfbContext>(&context)) {
    if (cid->cid > 4095)
      throw api::Error{KIRINO_INVALID_DATA};
    return HcfbContext{cid->cid};
  }
  return OrdinaryUdpContext{from_provider(std::get<aribtlv::OrdinaryUdpContext>(context).flow)};
}
} // namespace kirino::mmt
