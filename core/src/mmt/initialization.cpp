// SPDX-License-Identifier: MPL-2.0
#include "initialization.hpp"
#include "api/status_boundary.hpp"
#include "hevc_nal_bound.h"
#include "reservation_allocator.hpp"
#include <algorithm>
#include <climits>
#include <cstring>
extern "C" {
#include <libavcodec/bsf.h>
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

namespace kirino::mmt {
struct HEVCHeaderReferencesVerifier {
  static std::shared_ptr<const HEVCHeaderReferences>
  create(std::vector<HEVCHeaderFact> facts, std::shared_ptr<const Reservation> owner) {
    return std::shared_ptr<const HEVCHeaderReferences>(
        new HEVCHeaderReferences(std::move(facts), owner),
        std::default_delete<const HEVCHeaderReferences>{},
        ReservationAllocator<HEVCHeaderReferences>{owner});
  }
};

namespace {
using Reason = HEVCHeaderVerificationReason;
using Bytes = std::span<const uint8_t>;

struct Refusal {
  Reason reason;
};

[[noreturn]] void refuse(Reason reason = Reason::invalid_syntax) { throw Refusal{reason}; }

size_t add(size_t a, size_t b) {
  if (b > SIZE_MAX - a)
    refuse(Reason::limit);
  return a + b;
}

size_t multiply(size_t a, size_t b) {
  if (b && a > SIZE_MAX / b)
    refuse(Reason::limit);
  return a * b;
}

class Work {
  const InitializationWork &limits_;
  size_t used_ = 0, next_check_ = 0;

public:
  explicit Work(const InitializationWork &limits) : limits_(limits) { check(); }

  void check() const {
    if ((limits_.cancelled && limits_.cancelled->load(std::memory_order_relaxed)) ||
        (limits_.is_cancelled && limits_.is_cancelled(limits_.cancel_context)))
      refuse(Reason::cancelled);
    if (std::chrono::steady_clock::now() >= limits_.deadline)
      refuse(Reason::deadline);
  }

  void consume(size_t bytes) {
    if (bytes > limits_.max_scan_bytes - used_)
      refuse(Reason::limit);
    used_ += bytes;
    if (limits_.consumed_scan_bytes)
      *limits_.consumed_scan_bytes = used_;
    if (used_ >= next_check_) {
      check();
      next_check_ = add(used_, 4096);
    }
  }
};

class Nals {
  Bytes bytes_;
  Work &work_;
  size_t position_ = 0;

  bool start(size_t i) const { return bytes_[i] == 0 && bytes_[i + 1] == 0 && bytes_[i + 2] == 1; }

public:
  Nals(Bytes bytes, Work &work) : bytes_(bytes), work_(work) {}

  bool next(Bytes &nal, size_t &offset) {
    auto i = position_;
    while (i + 2 < bytes_.size() && !start(i)) {
      work_.consume(1);
      if (bytes_[i++])
        refuse();
    }
    if (i + 2 >= bytes_.size()) {
      for (; i < bytes_.size(); ++i) {
        work_.consume(1);
        if (bytes_[i])
          refuse();
      }
      return false;
    }
    offset = i + 3;
    i = offset;
    while (i + 2 < bytes_.size() && !start(i)) {
      work_.consume(1);
      ++i;
    }
    if (i + 2 >= bytes_.size())
      i = bytes_.size();
    position_ = i;
    while (i > offset && bytes_[i - 1] == 0) {
      work_.consume(1);
      --i;
    }
    if (i - offset < 2)
      refuse();
    nal = bytes_.subspan(offset, i - offset);
    return true;
  }
};

class Bits {
  Bytes bytes_;
  Work &work_;
  size_t at_ = 2;
  unsigned zeros_ = 0, left_ = 0, byte_ = 0;

public:
  Bits(Bytes bytes, Work &work) : bytes_(bytes), work_(work) {}

  uint32_t bit() {
    if (!left_) {
      if (at_ >= bytes_.size())
        refuse();
      work_.consume(1);
      byte_ = bytes_[at_++];
      if (zeros_ >= 2 && byte_ == 3) {
        if (at_ >= bytes_.size() || bytes_[at_] > 3)
          refuse();
        work_.consume(1);
        byte_ = bytes_[at_++];
        zeros_ = 0;
      }
      zeros_ = byte_ == 0 ? zeros_ + 1 : 0;
      left_ = 8;
    }
    return (byte_ >> --left_) & 1;
  }

  uint32_t u(unsigned count) {
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i)
      value = (value << 1) | bit();
    return value;
  }

  void skip(unsigned count) {
    for (unsigned i = 0; i < count; ++i)
      (void)bit();
  }

  uint32_t ue(uint32_t maximum) {
    unsigned width = 0;
    while (!bit())
      if (++width > 31)
        refuse();
    const auto value = (uint64_t{1} << width) - 1 + u(width);
    if (value > maximum)
      refuse();
    return static_cast<uint32_t>(value);
  }
};

bool required(unsigned type) { return type <= 34; }

uint8_t profile(Bits &bits, unsigned sublayers, bool &unsupported) {
  auto read_profile = [&] {
    const auto space = bits.u(2), tier = bits.bit(), id = bits.u(5);
    unsupported |= space != 0 || tier != 0 || (id != 1 && id != 2);
    bits.skip(80);
    return static_cast<uint8_t>(id);
  };
  const auto id = read_profile();
  bits.skip(8);
  std::array<bool, 7> profiles{}, levels{};
  for (unsigned i = 0; i < sublayers; ++i) {
    profiles[i] = bits.bit();
    levels[i] = bits.bit();
  }
  if (sublayers)
    bits.skip(2 * (8 - sublayers));
  for (unsigned i = 0; i < sublayers; ++i) {
    if (profiles[i])
      (void)read_profile();
    if (levels[i])
      bits.skip(8);
  }
  return id;
}

struct Prefix {
  uint8_t id = 0, reference = 0, profile = 0;
  size_t hrd = 0;
  bool first_slice = false;
};

Prefix prefix(Bytes nal, unsigned type, Work &work, bool &unsupported) {
  Bits bits(nal, work);
  Prefix value;
  if (type == 32) {
    value.id = bits.u(4);
    bits.skip(2);
    unsupported |= bits.u(6) != 0;
    const auto sublayers = bits.u(3);
    if (sublayers > 6)
      refuse();
    bits.skip(1);
    if (bits.u(16) != 65535)
      refuse();
    value.profile = profile(bits, sublayers, unsupported);
    const auto ordering = bits.bit();
    for (unsigned i = ordering ? 0 : sublayers; i <= sublayers; ++i) {
      const auto dpb = bits.ue(15);
      bits.ue(dpb);
      bits.ue(UINT32_MAX - 1);
    }
    const auto layer = bits.u(6), sets = bits.ue(1023);
    for (unsigned i = 0; i < sets; ++i)
      bits.skip(layer + 1);
    if (bits.bit()) {
      unsupported = true; // ARIB STD-B32 v3.5 Part1 section 5.1.3.1.
      if (!bits.u(32) || !bits.u(32))
        refuse();
      if (bits.bit())
        bits.ue(UINT32_MAX - 1);
      value.hrd = bits.ue(sets + 1);
    }
  } else if (type == 33) {
    value.reference = bits.u(4);
    const auto sublayers = bits.u(3);
    if (sublayers > 6)
      refuse();
    bits.skip(1);
    value.profile = profile(bits, sublayers, unsupported);
    value.id = bits.ue(15);
  } else if (type == 34) {
    value.id = bits.ue(63);
    value.reference = bits.ue(15);
  } else {
    const auto first = bits.bit();
    if (type >= 16 && type <= 21)
      bits.skip(1);
    value.reference = bits.ue(63);
    value.first_slice = first;
  }
  return value;
}

struct Picture {
  uint8_t type, pps, temporal;
  bool operator==(const Picture &) const = default;
};

struct Shape {
  size_t nals = 0, projected = 0, parameters = 0, epbs = 0;
  size_t vps = 0, sps = 0, pps = 0, slices = 0, hrd = 0;
  size_t canonical = 0, max_write = 0, metadata = 0, media = 0, facts = 0;
  bool unsupported = false;
  std::optional<Picture> picture;
};

Shape scan(Bytes bytes, Work &work) {
  if (bytes.size() > 32 * 1024 * 1024)
    refuse(Reason::limit);
  Shape shape;
  Nals nals(bytes, work);
  Bytes nal;
  size_t offset;
  while (nals.next(nal, offset)) {
    const unsigned type = (nal[0] >> 1) & 63;
    if ((nal[0] & 128) || !(nal[1] & 7))
      refuse();
    if (!required(type))
      continue;
    // H.265 (08/2021) 7.4.2.2 requires TemporalId zero for VPS/SPS/IRAP.
    if ((type == 32 || type == 33 || (type >= 16 && type <= 21)) && (nal[1] & 7) != 1)
      refuse();
    if ((nal[0] & 1) || (nal[1] >> 3))
      refuse(Reason::unsupported_profile);
    if (type < 32 && !(type <= 9 || (type >= 16 && type <= 21)))
      refuse(Reason::unsupported_profile);
    const auto value = prefix(nal, type, work, shape.unsupported);
    if (type < 32) {
      const Picture picture{static_cast<uint8_t>(type), value.reference,
                            static_cast<uint8_t>(nal[1] & 7)};
      if (!shape.picture) {
        if (type < 16 || type > 21 || !value.first_slice)
          refuse();
        shape.picture = picture;
      } else if (value.first_slice || picture != *shape.picture)
        refuse();
      ++shape.slices;
    }
    shape.nals = add(shape.nals, 1);
    shape.projected = add(shape.projected, add(4, nal.size()));
    if (type == 32)
      ++shape.vps;
    if (type == 33)
      ++shape.sps;
    if (type == 34)
      ++shape.pps;
    shape.hrd = add(shape.hrd, value.hrd);
    if (type >= 32)
      shape.parameters = add(shape.parameters, nal.size());
    const auto write = add(nal.size(), type == 32   ? add(549376, multiply(18432, value.hrd))
                                       : type == 33 ? 131072
                                                    : 65536);
    shape.canonical = add(shape.canonical, write);
    shape.max_write = std::max(shape.max_write, write);
    size_t epbs = 0, zeros = 0;
    for (const auto byte : nal) {
      work.consume(1);
      if (zeros >= 2 && byte == 3) {
        ++epbs;
        zeros = 0;
      } else
        zeros = byte == 0 ? zeros + 1 : 0;
    }
    // 1024 overbounds min(1024, remaining_extract_length/3+1).
    size_t capacity = 1024;
    while (capacity < epbs)
      capacity = multiply(capacity, 2);
    shape.epbs = add(shape.epbs, capacity);
  }
  if (!shape.slices)
    refuse();
  size_t descriptors = 0;
  while (descriptors < shape.nals)
    descriptors = add(multiply(descriptors, 2), 1);
  auto grow = [](size_t bytes) { return add(add(bytes, bytes / 16), 32); };
  const auto n = shape.nals, parameters = add(add(shape.vps, shape.sps), shape.pps);
  size_t metadata = 4096;
  for (const auto charge :
       {multiply(shape.vps, 68136), multiply(shape.sps, 19520), multiply(shape.pps, 7856),
        multiply(shape.slices, 11808), multiply(n, 64), multiply(descriptors, 128),
        multiply(grow(multiply(n, KIRINO_HEVC_NAL_BYTES)), 2), multiply(shape.epbs, 8),
        multiply(shape.hrd, 7672), multiply(shape.vps, 64), shape.parameters,
        multiply(parameters, 64), multiply(add(multiply(n, 16), 64), 128),
        multiply(add(96, multiply(n, 64)), 256)})
    metadata = add(metadata, charge);
  size_t scratch = 1024 * 1024;
  while (scratch < add(shape.max_write, 16))
    scratch = multiply(scratch, 2);
  metadata = add(metadata, scratch == 1024 * 1024 ? scratch : add(scratch, scratch / 2));
  shape.facts = add(multiply(n, sizeof(HEVCHeaderFact)), sizeof(HEVCHeaderReferences) + 1024);
  shape.metadata = add(metadata, shape.facts);
  const auto assembly = add(multiply(n, 4), multiply(shape.canonical, 3) / 2);
  shape.media = add(add(bytes.size(), 64), add(shape.projected, 64));
  shape.media = add(shape.media, add(multiply(add(shape.projected, 64), 17) / 16, 32));
  shape.media = add(shape.media, add(shape.canonical, multiply(n, 64)));
  shape.media = add(shape.media, multiply(add(assembly, 64), 2));
  if (shape.metadata > 2 * 1024 * 1024 || shape.projected > INT_MAX)
    refuse(Reason::limit);
  if (shape.unsupported)
    refuse(Reason::unsupported_profile);
  return shape;
}

struct Filter {
  AVBSFContext *context = nullptr;
  AVPacket *input = nullptr, *output = nullptr;
  AVSHA *sha = nullptr;

  ~Filter() {
    av_packet_free(&output);
    av_packet_free(&input);
    av_bsf_free(&context);
    av_free(sha);
  }
};

void checked(int status) {
  if (status >= 0)
    return;
  if (status == AVERROR(ENOMEM))
    refuse(Reason::no_memory);
  if (status == AVERROR_PATCHWELCOME || status == AVERROR(ENOSYS))
    refuse(Reason::unsupported_profile);
  refuse();
}

HEVCHeaderVerificationResult verify(Budget &budget, Bytes bytes, AccessUnitExtent extent,
                                    const InitializationWork &limits) {
  Work work(limits);
  if (extent != AccessUnitExtent::complete)
    refuse(Reason::incomplete_access_unit);
  const auto shape = scan(bytes, work);
  if (shape.metadata > limits.max_metadata_bytes)
    refuse(Reason::limit);
  // Pinned FFmpeg 9.0.2 arm64 allocation envelope. Metadata includes requested
  // capacities, hidden controls, realloc overlaps and 256 bytes per event.
  // This is the repository's conservative charge policy, not a libc/RSS bound.
  auto metadata = budget.reserve(StorageKind::index, shape.metadata - shape.facts);
  auto facts_owner = budget.reserve(StorageKind::index, shape.facts);
  auto media = budget.reserve(StorageKind::sample, shape.media);
  work.check();
  const auto *filter = av_bsf_get_by_name("hevc_metadata");
  if (!filter || av_sha_size > 256)
    refuse(Reason::dependency_unavailable);
  Filter operation;
  checked(av_bsf_alloc(filter, &operation.context));
  work.check();
  operation.context->par_in->codec_id = AV_CODEC_ID_HEVC;
  operation.context->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
  checked(av_bsf_init(operation.context));
  work.check();
  operation.input = av_packet_alloc();
  operation.output = av_packet_alloc();
  operation.sha = av_sha_alloc();
  if (!operation.input || !operation.output || !operation.sha)
    refuse(Reason::no_memory);
  checked(av_new_packet(operation.input, static_cast<int>(shape.projected)));
  work.check();
  std::vector<HEVCHeaderFact> facts;
  facts.reserve(shape.nals);
  Nals nals(bytes, work);
  Bytes nal;
  size_t offset, destination = 0;
  bool unsupported = false;
  while (nals.next(nal, offset)) {
    const unsigned type = (nal[0] >> 1) & 63;
    if (!required(type))
      continue;
    const auto value = prefix(nal, type, work, unsupported);
    HEVCHeaderFact fact;
    fact.au_offset = offset;
    fact.size = nal.size();
    fact.nal_type = type;
    fact.first_slice = value.first_slice;
    fact.temporal_id_plus1 = nal[1] & 7;
    fact.id = value.id;
    fact.reference_id = value.reference;
    fact.profile_idc = value.profile;
    checked(av_sha_init(operation.sha, 256));
    const uint8_t start[] = {0, 0, 0, 1};
    std::memcpy(operation.input->data + destination, start, 4);
    destination += 4;
    for (size_t i = 0; i < nal.size();) {
      const auto count = std::min<size_t>(4096, nal.size() - i);
      work.consume(count * 2);
      std::memcpy(operation.input->data + destination, nal.data() + i, count);
      av_sha_update(operation.sha, nal.data() + i, count);
      destination += count;
      i += count;
    }
    av_sha_final(operation.sha, fact.sha256.data());
    facts.push_back(fact);
  }
  work.check();
  checked(av_bsf_send_packet(operation.context, operation.input));
  work.check();
  checked(av_bsf_receive_packet(operation.context, operation.output));
  work.check();
  av_packet_unref(operation.output);
  checked(av_bsf_send_packet(operation.context, nullptr));
  work.check();
  if (av_bsf_receive_packet(operation.context, operation.output) != AVERROR_EOF)
    refuse();
  work.check();
  auto result = HEVCHeaderReferencesVerifier::create(std::move(facts), std::move(facts_owner));
  work.check();
  return {Reason::acquired, std::move(result)};
}
} // namespace

HEVCHeaderVerificationResult
verify_hevc_header_references(Budget &budget, Bytes bytes, AccessUnitExtent extent,
                              const InitializationWork &work) noexcept {
  try {
    return verify(budget, bytes, extent, work);
  } catch (const Refusal &error) {
    return {error.reason, {}};
  } catch (const api::Error &error) {
    return {error.status == KIRINO_LIMIT ? Reason::limit : Reason::invalid_syntax, {}};
  } catch (const std::bad_alloc &) {
    return {Reason::no_memory, {}};
  }
}
} // namespace kirino::mmt
