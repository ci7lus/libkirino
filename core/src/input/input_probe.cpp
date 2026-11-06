// SPDX-License-Identifier: MPL-2.0
#include "input_internal.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <deque>

namespace {
using Bytes = std::span<const uint8_t>;

uint16_t u16(Bytes bytes, size_t p) { return uint16_t(uint16_t(bytes[p]) << 8 | bytes[p + 1]); }

uint32_t u32(Bytes bytes, size_t p) {
  return uint32_t(bytes[p]) << 24 | uint32_t(bytes[p + 1]) << 16 | uint32_t(bytes[p + 2]) << 8 |
         bytes[p + 3];
}

bool ts_packet(Bytes packet) {
  if (packet.size() < 188 || packet[0] != 0x47)
    return false;
  auto adaptation = (packet[3] >> 4) & 3;
  return adaptation && (!(adaptation & 2) || packet[4] <= 183);
}

struct TSEvidence {
  size_t start = 0, packets = 0, usable_headers = 0;

  auto score() const { return std::pair{packets, usable_headers}; }
};

TSEvidence ts_evidence(Bytes bytes, size_t stride, size_t skip) {
  std::array<TSEvidence, 204> phases{};
  TSEvidence best;
  for (size_t start = 0; start <= bytes.size() && stride <= bytes.size() - start; ++start) {
    auto &run = phases[start % stride];
    if (bytes[start + skip] != 0x47) {
      run = {};
      continue;
    }
    if (!run.packets)
      run.start = start;
    ++run.packets;
    run.usable_headers += ts_packet(bytes.subspan(start + skip, 188));
    if (run.score() > best.score())
      best = run;
  }
  return best;
}

bool tlv_type(uint8_t type) {
  return type == 1 || type == 2 || type == 3 || type == 0xfe || type == 0xff;
}

bool mmtp(Bytes bytes) {
  // ARIB STD-B60 1.14-E1, 6.4.1.1 and 6.3.2. Inspect lengths only.
  if (bytes.size() < 12 || bytes[0] >> 6 || ((bytes[0] >> 3) & 3))
    return false;
  auto type = bytes[1] & 0x3f;
  if (type != 0 && type != 2)
    return false;
  size_t offset = 12 + ((bytes[0] & 0x20) ? 4 : 0);
  if (offset > bytes.size())
    return false;
  if (bytes[0] & 2) {
    if (bytes.size() - offset < 4)
      return false;
    size_t length = u16(bytes, offset + 2);
    offset += 4;
    if (length > bytes.size() - offset)
      return false;
    offset += length;
  }
  auto payload = bytes.subspan(offset);
  if (type == 0) {
    if (payload.size() < 8 || u16(payload, 0) != payload.size() - 2)
      return false;
    auto fragment = payload[2] >> 4;
    if (fragment > 2)
      return false;
    if (fragment != 2)
      return payload.size() > 8;
    auto unit_header = (payload[2] & 8) ? 14u : 4u;
    offset = 8;
    if (!(payload[2] & 1))
      return payload.size() - offset > unit_header;
    while (offset < payload.size()) {
      if (payload.size() - offset < 2)
        return false;
      size_t length = u16(payload, offset);
      offset += 2;
      if (length <= unit_header || length > payload.size() - offset)
        return false;
      offset += length;
    }
    return offset > 8;
  }
  if (payload.size() <= 2)
    return false;
  if (!(payload[0] & 1))
    return true;
  size_t length_bytes = (payload[0] & 2) ? 4 : 2;
  offset = 2;
  while (offset < payload.size()) {
    if (payload.size() - offset < length_bytes)
      return false;
    size_t length = length_bytes == 4 ? u32(payload, offset) : u16(payload, offset);
    offset += length_bytes;
    if (!length || length > payload.size() - offset)
      return false;
    offset += length;
  }
  return offset > 2;
}

using Flow = std::array<uint8_t, 37>;

struct Context {
  uint16_t id;
  Flow flow;
};

struct FlowObservation {
  Flow flow;
  unsigned count;
  uint32_t profiles;
};

class InnerProbe {
  std::deque<Context> contexts;
  std::deque<FlowObservation> flows;
  uint32_t observed_profiles = 0;

  void observe(const Flow &flow, Bytes payload, uint32_t profile) {
    if (payload.size() >= 2 && ((payload[0] >> 6) || ((payload[0] >> 3) & 3) ||
                                ((payload[1] & 0x3f) != 0 && (payload[1] & 0x3f) != 2))) {
      reason |= KIRINO_INNER_REASON_PROFILE;
      return;
    }
    if (!mmtp(payload)) {
      reason |= KIRINO_INNER_REASON_INVALID;
      return;
    }
    auto found = std::find_if(flows.begin(), flows.end(),
                              [&](const auto &item) { return item.flow == flow; });
    if (found == flows.end()) {
      if (flows.size() == 16)
        flows.pop_front();
      flows.push_back({flow, 1, profile});
    } else {
      found->profiles |= profile;
      if (++found->count >= 2)
        observed_profiles |= found->profiles;
    }
  }

  void remember(uint16_t id, const Flow &flow) {
    std::erase_if(contexts, [&](const auto &c) { return c.id == id; });
    if (contexts.size() == 16)
      contexts.pop_front();
    contexts.push_back({id, flow});
  }

public:
  uint32_t reason = KIRINO_INNER_REASON_INSUFFICIENT;

  bool mmt() const { return observed_profiles != 0; }

  uint32_t profiles() const { return observed_profiles; }

  void packet(uint8_t type, Bytes bytes) {
    Flow flow{};
    size_t header = 0;
    if (type == 1 || type == 2) {
      if (type == 1) {
        if (bytes.size() < 20 || bytes[0] >> 4 != 4 || (bytes[0] & 15) < 5) {
          reason |= KIRINO_INNER_REASON_INVALID;
          return;
        }
        header = size_t(bytes[0] & 15) * 4;
        if (header > bytes.size() || u16(bytes, 2) != bytes.size()) {
          reason |= KIRINO_INNER_REASON_INVALID;
          return;
        }
        if (bytes[9] != 17 || (u16(bytes, 6) & 0x3fff)) {
          reason |= KIRINO_INNER_REASON_PROFILE;
          return;
        }
        flow[0] = 4;
        std::copy_n(bytes.begin() + 12, 8, flow.begin() + 1);
      } else {
        if (bytes.size() < 40 || bytes[0] >> 4 != 6 || size_t(u16(bytes, 4)) + 40 != bytes.size()) {
          reason |= KIRINO_INNER_REASON_INVALID;
          return;
        }
        if (bytes[6] != 17) {
          reason |= KIRINO_INNER_REASON_PROFILE;
          return;
        }
        header = 40;
        flow[0] = 6;
        std::copy_n(bytes.begin() + 8, 32, flow.begin() + 1);
      }
      if (bytes.size() - header < 8 || u16(bytes, header + 4) != bytes.size() - header) {
        reason |= KIRINO_INNER_REASON_INVALID;
        return;
      }
      std::copy_n(bytes.begin() + header, 4, flow.begin() + (type == 1 ? 9 : 33));
      observe(flow, bytes.subspan(header + 8), KIRINO_IDENTIFY_MMTP_V0_UDP);
    } else if (type == 3) {
      // ARIB STD-B32 3.5, Part 3, 3.7(1). Context is bounded to 16.
      if (bytes.size() < 3) {
        reason |= KIRINO_INNER_REASON_INVALID;
        return;
      }
      uint16_t id = u16(bytes, 0) >> 4;
      uint8_t header_type = bytes[2];
      bytes = bytes.subspan(3);
      if (header_type == 0x20 || header_type == 0x60) {
        header = header_type == 0x20 ? 20 : 42;
        if (bytes.size() < header) {
          reason |= KIRINO_INNER_REASON_INVALID;
          return;
        }
        if (header_type == 0x20) {
          if (bytes[0] != 0x45 || bytes[7] != 17 || (u16(bytes, 4) & 0x3fff)) {
            reason |= KIRINO_INNER_REASON_PROFILE;
            return;
          }
          flow[0] = 4;
          std::copy_n(bytes.begin() + 8, 12, flow.begin() + 1);
        } else {
          if (bytes[0] >> 4 != 6 || bytes[4] != 17) {
            reason |= KIRINO_INNER_REASON_PROFILE;
            return;
          }
          flow[0] = 6;
          std::copy_n(bytes.begin() + 6, 36, flow.begin() + 1);
        }
        remember(id, flow);
      } else if (header_type == 0x21 || header_type == 0x61) {
        auto found = std::find_if(contexts.begin(), contexts.end(),
                                  [&](const auto &c) { return c.id == id; });
        if (found == contexts.end()) {
          reason |= KIRINO_INNER_REASON_CONTEXT_MISSING;
          return;
        }
        flow = found->flow;
        header = header_type == 0x21 ? 2 : 0;
        if (bytes.size() < header || (header_type == 0x21 ? flow[0] != 4 : flow[0] != 6)) {
          reason |= KIRINO_INNER_REASON_PROFILE;
          return;
        }
      } else {
        reason |= KIRINO_INNER_REASON_PROFILE;
        return;
      }
      observe(flow, bytes.subspan(header), KIRINO_IDENTIFY_MMTP_V0_HCFB);
    }
  }
};
} // namespace

namespace kirino {
InputClassification classify_input(std::span<const uint8_t> bytes, ProbeBoundary boundary) {
  InputClassification result;
  uint32_t complete = 0;
  auto identify = [&](KirinoInputOuter outer, KirinoInputInner inner, uint32_t mask,
                      uint32_t profiles, size_t start, size_t count) {
    complete |= mask;
    if (std::popcount(complete) == 1) {
      result.outer = outer;
      result.inner = inner;
      result.observed_profiles = profiles;
      result.leading_bytes = start;
      result.packets = count;
    } else {
      result.outer = KIRINO_OUTER_UNKNOWN;
      result.inner = KIRINO_INNER_UNKNOWN;
      result.observed_profiles = 0;
    }
  };
  TSEvidence best;
  uint32_t ts_winners = 0;
  KirinoInputOuter ts_outer = KIRINO_OUTER_UNKNOWN;
  for (auto [stride, skip, outer, mask] :
       {std::tuple{188u, 0u, KIRINO_OUTER_TS188, KIRINO_CANDIDATE_TS188},
        std::tuple{192u, 4u, KIRINO_OUTER_TS192, KIRINO_CANDIDATE_TS192},
        std::tuple{204u, 0u, KIRINO_OUTER_TS204, KIRINO_CANDIDATE_TS204}}) {
    auto evidence = ts_evidence(bytes, stride, skip);
    if (evidence.packets)
      result.candidates |= mask;
    const auto threshold = boundary == ProbeBoundary::finite_end ? 4u : 5u;
    if (evidence.packets < threshold || !evidence.usable_headers)
      continue;
    if (evidence.score() > best.score()) {
      best = evidence;
      ts_winners = mask;
      ts_outer = outer;
    } else if (evidence.score() == best.score()) {
      ts_winners |= mask;
    }
  }
  if (std::popcount(ts_winners) == 1)
    identify(ts_outer, KIRINO_INNER_TS, ts_winners, KIRINO_IDENTIFY_TS_WRAPPERS, best.start,
             best.packets);
  else
    complete |= ts_winners;
  InnerProbe inner;
  auto walk = [&](size_t &cursor) {
    size_t count = 0;
    while (cursor + 4 <= bytes.size() && bytes[cursor] == 0x7f && tlv_type(bytes[cursor + 1])) {
      size_t length = u16(bytes, cursor + 2);
      if (length > bytes.size() - cursor - 4)
        break;
      auto payload = bytes.subspan(cursor + 4, length);
      uint8_t type = bytes[cursor + 1];
      if (type == 0xff &&
          !std::all_of(payload.begin(), payload.end(), [](uint8_t b) { return b == 0xff; }))
        break;
      inner.packet(type, payload);
      ++count;
      cursor += 4 + length;
    }
    return count;
  };
  for (size_t start = 0; start + 4 <= bytes.size(); ++start) {
    if (bytes[start] != 0x7f || !tlv_type(bytes[start + 1]))
      continue;
    size_t cursor = start;
    inner = InnerProbe{};
    const auto count = walk(cursor);
    if (count)
      result.candidates |= KIRINO_CANDIDATE_TLV;
    if (count >= 3) {
      // Damage inside the stream breaks one run. Later runs keep the
      // same contexts, so a context sent after the break still counts.
      for (size_t next = cursor + 1; !inner.mmt() && next + 4 <= bytes.size(); ++next) {
        if (bytes[next] != 0x7f || !tlv_type(bytes[next + 1]))
          continue;
        size_t resumed = next;
        if (walk(resumed))
          next = resumed - 1;
      }
      result.inner_reason = inner.mmt() ? 0 : inner.reason;
      identify(KIRINO_OUTER_TLV, inner.mmt() ? KIRINO_INNER_MMT : KIRINO_INNER_UNKNOWN,
               KIRINO_CANDIDATE_TLV, KIRINO_IDENTIFY_TLV | inner.profiles(), start, count);
      break;
    }
  }
  return result;
}
} // namespace kirino
