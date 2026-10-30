// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
#include "kirino/input.h"

namespace kirino::analysis {
inline KirinoTransportCapabilities transport_capabilities(KirinoTransport transport) {
  if (transport != KIRINO_TRANSPORT_TS && transport != KIRINO_TRANSPORT_MMT)
    return {};
  const KirinoCapability available{KIRINO_CAPABILITY_AVAILABLE, 0};
  const KirinoCapability bootstrap{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_BOOTSTRAP};
  const KirinoCapability media =
      transport == KIRINO_TRANSPORT_MMT
          ? KirinoCapability{KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_FORMAT}
          : KirinoCapability{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_HEADER};
  return {available, available, media, media, bootstrap};
}

inline KirinoTransportCapabilities transport_capabilities(const KirinoInputInfo &format) {
  if (format.state != KIRINO_INPUT_IDENTIFIED)
    return {};
  auto value =
      transport_capabilities(format.inner == KIRINO_INNER_TS    ? KIRINO_TRANSPORT_TS
                             : format.inner == KIRINO_INNER_MMT ? KIRINO_TRANSPORT_MMT
                                                                : KIRINO_TRANSPORT_UNKNOWN);
  value.identify = {KIRINO_CAPABILITY_AVAILABLE, 0};
  if (format.inner == KIRINO_INNER_MMT &&
      (format.observed_profiles & KIRINO_IDENTIFY_MMTP_V0_UDP)) {
    const KirinoCapability unsupported{KIRINO_CAPABILITY_UNSUPPORTED,
                                       KIRINO_CAPABILITY_REASON_FORMAT};
    value.analyze = value.decode = value.display = value.save = unsupported;
  } else if (format.inner == KIRINO_INNER_UNKNOWN) {
    const KirinoCapability pending{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_HEADER};
    const KirinoCapability unsupported{KIRINO_CAPABILITY_UNSUPPORTED,
                                       KIRINO_CAPABILITY_REASON_FORMAT};
    value.analyze = format.inner_reason & KIRINO_INNER_REASON_PROFILE ? unsupported : pending;
    value.decode = value.display = value.save = value.analyze;
  }
  return value;
}
} // namespace kirino::analysis
