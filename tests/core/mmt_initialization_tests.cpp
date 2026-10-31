// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "failing_new.hpp"
#include "hevc_initialization_fixture.hpp"
#include "mmt/initialization.hpp"
#include <algorithm>
#include <bit>
#include <dlfcn.h>
#include <iostream>
#include <string>
#include <type_traits>
extern "C" {
#include <libavcodec/bsf.h>
#include <libavutil/sha.h>
}
using namespace kirino::mmt;
using Reason = HEVCHeaderVerificationReason;
using Bytes = std::vector<uint8_t>;
using Units = std::vector<Bytes>;

static void owned_result_type_contract() {
  std::cerr << "owned result copy_constructible="
            << std::is_copy_constructible_v<HEVCHeaderReferences> << " move_constructible="
            << std::is_move_constructible_v<HEVCHeaderReferences> << '\n';
  CHECK(!std::is_copy_constructible_v<HEVCHeaderReferences>);
  CHECK(!std::is_move_constructible_v<HEVCHeaderReferences>);
  CHECK(!std::is_copy_assignable_v<HEVCHeaderReferences>);
  CHECK(!std::is_move_assignable_v<HEVCHeaderReferences>);
}

namespace observe {
size_t calls = 0;
unsigned fail = 0;
std::atomic<bool> *cancel_after_receive = nullptr;
InitializationWork *expire_after_send = nullptr;
Budget *budget = nullptr;
size_t index_bytes = 0, sample_bytes = 0;

int alloc(const AVBitStreamFilter *filter, AVBSFContext **context) {
  ++calls;
  if (budget) {
    index_bytes = budget->usage(StorageKind::index).bytes;
    sample_bytes = budget->usage(StorageKind::sample).bytes;
  }
  return fail == 1 ? AVERROR(ENOMEM)
                   : reinterpret_cast<decltype(&av_bsf_alloc)>(dlsym(RTLD_NEXT, "av_bsf_alloc"))(
                         filter, context);
}

int initialize(AVBSFContext *context) {
  return fail == 2
             ? AVERROR(ENOMEM)
             : reinterpret_cast<decltype(&av_bsf_init)>(dlsym(RTLD_NEXT, "av_bsf_init"))(context);
}

int packet(AVPacket *packet, int bytes) {
  return fail == 3 ? AVERROR(ENOMEM)
                   : reinterpret_cast<decltype(&av_new_packet)>(dlsym(RTLD_NEXT, "av_new_packet"))(
                         packet, bytes);
}

int send(AVBSFContext *context, AVPacket *packet) {
  const auto status = fail == 4 ? AVERROR(ENOMEM)
                                : reinterpret_cast<decltype(&av_bsf_send_packet)>(
                                      dlsym(RTLD_NEXT, "av_bsf_send_packet"))(context, packet);
  if (expire_after_send)
    expire_after_send->deadline = std::chrono::steady_clock::now();
  return status;
}

int receive(AVBSFContext *context, AVPacket *packet) {
  const auto status = fail == 5 ? AVERROR(ENOMEM)
                                : reinterpret_cast<decltype(&av_bsf_receive_packet)>(
                                      dlsym(RTLD_NEXT, "av_bsf_receive_packet"))(context, packet);
  if (cancel_after_receive)
    cancel_after_receive->store(true);
  return status;
}
} // namespace observe

extern "C" int av_bsf_alloc(const AVBitStreamFilter *filter, AVBSFContext **context) {
  return observe::alloc(filter, context);
}

extern "C" int av_bsf_init(AVBSFContext *context) { return observe::initialize(context); }

extern "C" int av_new_packet(AVPacket *packet, int bytes) { return observe::packet(packet, bytes); }

extern "C" int av_bsf_send_packet(AVBSFContext *context, AVPacket *packet) {
  return observe::send(context, packet);
}

extern "C" int av_bsf_receive_packet(AVBSFContext *context, AVPacket *packet) {
  return observe::receive(context, packet);
}

static Units units(std::span<const uint8_t> bytes) {
  Units result;
  size_t begin = 0;
  for (size_t i = 0; i + 2 < bytes.size(); ++i) {
    if (bytes[i] || bytes[i + 1] || bytes[i + 2] != 1)
      continue;
    if (begin) {
      auto end = i;
      while (end > begin && !bytes[end - 1])
        --end;
      result.emplace_back(bytes.begin() + begin, bytes.begin() + end);
    }
    begin = i + 3;
    i += 2;
  }
  if (begin)
    result.emplace_back(bytes.begin() + begin, bytes.end());
  return result;
}

static Bytes annex(const Units &units) {
  Bytes bytes;
  for (const auto &unit : units) {
    bytes.insert(bytes.end(), {0, 0, 0, 1});
    bytes.insert(bytes.end(), unit.begin(), unit.end());
  }
  return bytes;
}

static std::string rbsp(const Bytes &nal) {
  std::string bits;
  unsigned zeros = 0;
  for (size_t i = 2; i < nal.size(); ++i) {
    const auto byte = nal[i];
    if (zeros >= 2 && byte == 3) {
      zeros = 0;
      continue;
    }
    for (int bit = 7; bit >= 0; --bit)
      bits += (byte >> bit) & 1 ? '1' : '0';
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return bits;
}

static Bytes encoded(unsigned type, std::string bits) {
  bits.append((8 - bits.size() % 8) % 8, '0');
  Bytes nal{static_cast<uint8_t>(type << 1), 1};
  unsigned zeros = 0;
  for (size_t i = 0; i < bits.size(); i += 8) {
    const auto byte = static_cast<uint8_t>(std::stoul(bits.substr(i, 8), nullptr, 2));
    if (zeros >= 2 && byte <= 3) {
      nal.push_back(3);
      zeros = 0;
    }
    nal.push_back(byte);
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return nal;
}

static Bytes vps_with_extension_bits(const Bytes &vps, const std::string &extension_bits) {
  auto prefix = rbsp(vps);
  prefix.resize(prefix.find_last_of('1'));
  prefix.back() = '1';
  return encoded(32, prefix + extension_bits + '1');
}

static std::string u(uint32_t value, unsigned width) {
  std::string bits;
  for (unsigned i = width; i; --i)
    bits += (value >> (i - 1)) & 1 ? '1' : '0';
  return bits;
}

static std::string ue(uint32_t value) {
  auto width = 32u - static_cast<unsigned>(std::countl_zero(value + 1));
  return std::string(width - 1, '0') + u(value + 1, width);
}

static HEVCHeaderVerificationResult verify(Budget &budget, const Units &value,
                                           const InitializationWork &work = {}) {
  return verify_hevc_header_references(budget, annex(value), AccessUnitExtent::complete, work);
}

static void refusal(Budget &budget, const Units &value, Reason reason, bool no_library = false) {
  const auto before = budget.usage();
  observe::calls = 0;
  auto result = verify(budget, value);
  if (result.reason != reason)
    throw std::runtime_error("expected refusal reason=" + std::to_string(int(reason)) +
                             " received=" + std::to_string(int(result.reason)));
  CHECK(!result.references);
  CHECK_EQ(budget.usage().bytes, before.bytes);
  CHECK_EQ(budget.usage().objects, before.objects);
  if (no_library)
    CHECK_EQ(observe::calls, 0u);
}

static int stock(const Units &value) {
  AVBSFContext *context = nullptr;
  CHECK_EQ(av_bsf_alloc(av_bsf_get_by_name("hevc_metadata"), &context), 0);
  context->par_in->codec_id = AV_CODEC_ID_HEVC;
  context->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
  CHECK_EQ(av_bsf_init(context), 0);
  auto *packet = av_packet_alloc();
  auto bytes = annex(value);
  CHECK_EQ(av_new_packet(packet, static_cast<int>(bytes.size())), 0);
  std::copy(bytes.begin(), bytes.end(), packet->data);
  CHECK_EQ(av_bsf_send_packet(context, packet), 0);
  const auto result = av_bsf_receive_packet(context, packet);
  av_packet_free(&packet);
  av_bsf_free(&context);
  return result;
}

static void same_picture_controls() {
  Budget budget;
  const auto original = units(hevc_fixture::multislice);
  CHECK_EQ(original.back()[0] >> 1, 20);
  auto mixed = original;
  mixed.back()[0] = 19 << 1;
  CHECK_EQ(stock(mixed), 0);
  refusal(budget, mixed, Reason::invalid_syntax, true);
  mixed = original;
  mixed.back()[1] = 2;
  CHECK_EQ(stock(mixed), 0);
  refusal(budget, mixed, Reason::invalid_syntax, true);
  std::array<Reason, 3> reasons;
  std::array<size_t, 3> calls;
  for (unsigned control = 0; control < 3; ++control) {
    mixed = original;
    if (!control) {
      for (auto &nal : mixed)
        if ((nal[0] >> 1) < 32)
          nal[1] = 2;
    } else
      mixed[control - 1][1] = 2;
    const auto status = stock(mixed);
    CHECK_EQ(status, 0);
    observe::calls = 0;
    auto result = verify(budget, mixed);
    reasons[control] = result.reason;
    calls[control] = observe::calls;
    std::cerr << "temporal control=" << control << " stock_receive=" << status
              << " wrapper_reason=" << int(result.reason) << " calls=" << observe::calls << '\n';
  }
  for (unsigned i = 0; i < reasons.size(); ++i) {
    CHECK_EQ(reasons[i], Reason::invalid_syntax);
    CHECK_EQ(calls[i], 0u);
  }
  mixed = original;
  mixed[2][1] = 2;
  CHECK_EQ(stock(mixed), 0);
  CHECK_EQ(verify(budget, mixed).reason, Reason::acquired); // PPS may have a higher TemporalId.
  mixed = original;
  auto bits = rbsp(mixed.back());
  bits.replace(2, 1, ue(1));
  mixed.back() = encoded(20, bits);
  refusal(budget, mixed, Reason::invalid_syntax, true);
}

static void complete_owned_facts() {
  Budget budget;
  for (auto bytes : {std::span<const uint8_t>(hevc_fixture::main),
                     std::span<const uint8_t>(hevc_fixture::main10)}) {
    auto result = verify_hevc_header_references(budget, bytes, AccessUnitExtent::complete);
    CHECK_EQ(result.reason, Reason::acquired);
    CHECK(result.references);
    const auto &facts = result.references->headers;
    CHECK_EQ(facts.size(), 4u);
    CHECK_EQ(facts[0].nal_type, 32);
    CHECK_EQ(facts[1].nal_type, 33);
    CHECK_EQ(facts[2].nal_type, 34);
    CHECK_EQ(facts[3].reference_id, facts[2].id);
    CHECK_EQ(facts[2].reference_id, facts[1].id);
    CHECK_EQ(facts[1].reference_id, facts[0].id);
    CHECK_EQ(facts[0].profile_idc, bytes.size() == hevc_fixture::main.size() ? 1 : 2);
    for (const auto &fact : facts) {
      CHECK_LE(fact.au_offset + fact.size, bytes.size());
      CHECK_EQ((bytes[fact.au_offset] >> 1) & 63, fact.nal_type);
    }
    CHECK_GT(budget.usage(StorageKind::index).bytes, facts.size() * sizeof(HEVCHeaderFact));
    CHECK_EQ(budget.usage(StorageKind::sample).bytes, 0u);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
  auto owned = verify(budget, units(hevc_fixture::main));
  const auto facts = owned.references->headers;
  auto retained_owner = owned.references;
  const auto retained_charge = budget.usage().bytes;
  std::weak_ptr<const HEVCHeaderReferences> retained_control = owned.references;
  owned = {};
  CHECK_EQ(retained_owner->headers, facts);
  CHECK_EQ(budget.usage().bytes, retained_charge);
  retained_owner.reset();
  CHECK_GT(budget.usage().bytes, 0u);
  retained_control.reset();
  CHECK_EQ(budget.usage().bytes, 0u);
  CHECK_EQ(facts.size(), 4u);
  auto multi =
      verify_hevc_header_references(budget, hevc_fixture::multislice, AccessUnitExtent::complete);
  CHECK_EQ(multi.reason, Reason::acquired);
  CHECK_EQ(multi.references->headers.size(), 5u);
  auto extension = units(hevc_fixture::main);
  extension[0] = vps_with_extension_bits(extension[0], "10101");
  auto extended = verify(budget, extension);
  CHECK_EQ(extended.reason, Reason::acquired);
  auto omitted = units(hevc_fixture::main);
  omitted.insert(omitted.begin() + 3, Bytes{70, 1, 0x80});
  omitted.insert(omitted.begin() + 4, Bytes{78, 1, 0xff});
  auto projected = verify(budget, omitted);
  CHECK_EQ(projected.reason, Reason::acquired);
  CHECK_EQ(projected.references->headers.size(), 4u);
}

static void malformed_and_reference_controls() {
  Budget budget;
  const auto original = units(hevc_fixture::main10);
  for (size_t parameter = 0; parameter < 3; ++parameter) {
    auto missing = original;
    missing.erase(missing.begin() + parameter);
    refusal(budget, missing, Reason::invalid_syntax);
    auto truncated = original;
    truncated[parameter].resize(3);
    refusal(budget, truncated, Reason::invalid_syntax);
    auto replacement = original;
    replacement.insert(replacement.begin() + 3, truncated[parameter]);
    refusal(budget, replacement, Reason::invalid_syntax);
    auto tail = original;
    tail[parameter].pop_back();
    refusal(budget, tail, Reason::invalid_syntax);
    auto unrelated = original;
    auto bits = rbsp(unrelated[parameter]);
    if (parameter == 0)
      bits.replace(0, 4, "0001");
    if (parameter == 1)
      bits.replace(104, 1, ue(1));
    if (parameter == 2)
      bits.replace(0, 1, ue(1));
    unrelated[parameter] = encoded(32 + parameter, bits);
    refusal(budget, unrelated, Reason::invalid_syntax);
  }
  auto no_slice = original;
  no_slice.pop_back();
  CHECK_EQ(stock(no_slice), 0); // Stock success cannot certify a RAP.
  refusal(budget, no_slice, Reason::invalid_syntax, true);
  auto short_slice = original;
  short_slice.back().resize(3);
  refusal(budget, short_slice, Reason::invalid_syntax);
  auto later_slice = original;
  auto invalid = original.back();
  invalid.resize(3);
  invalid[2] &= 0x7f;
  later_slice.push_back(invalid);
  refusal(budget, later_slice, Reason::invalid_syntax);
  auto changed = original;
  auto bits = rbsp(changed[0]);
  bits.replace(120, 8, u(60, 8));
  changed[0] = encoded(32, bits);
  auto old = verify(budget, original), next = verify(budget, changed);
  CHECK_EQ(next.reason, Reason::acquired);
  CHECK(old.references->headers != next.references->headers);
  const auto old_facts = old.references->headers;
  refusal(budget, short_slice, Reason::invalid_syntax);
  CHECK(old.references->headers == old_facts);
  auto repeated = original;
  repeated.insert(repeated.begin() + 1, changed[0]);
  auto versions = verify(budget, repeated);
  CHECK_EQ(versions.reason, Reason::acquired);
  CHECK_EQ(versions.references->headers.size(), 5u);
}

static void unsupported_and_work_controls() {
  Budget budget;
  const auto original = units(hevc_fixture::main);
  auto bad = original;
  bad.back()[1] |= 8;
  refusal(budget, bad, Reason::unsupported_profile, true);
  bad = original;
  bad.back()[0] = 22 << 1;
  refusal(budget, bad, Reason::unsupported_profile, true);
  bad = original;
  bad.back()[1] &= 248;
  refusal(budget, bad, Reason::invalid_syntax, true);
  bad = original;
  bad[0][0] |= 128;
  refusal(budget, bad, Reason::invalid_syntax, true);
  bad = original;
  auto bits = rbsp(bad[0]);
  bits[34] = '1';
  bad[0] = encoded(32, bits);
  refusal(budget, bad, Reason::unsupported_profile, true);
  bad = original;
  bits = rbsp(bad[0]);
  bits.replace(35, 5, u(3, 5));
  bad[0] = encoded(32, bits);
  refusal(budget, bad, Reason::unsupported_profile, true);
  observe::calls = 0;
  CHECK_EQ(verify_hevc_header_references(budget, hevc_fixture::main, AccessUnitExtent::incomplete)
               .reason,
           Reason::incomplete_access_unit);
  std::atomic<bool> cancelled{true};
  InitializationWork work;
  work.cancelled = &cancelled;
  CHECK_EQ(verify(budget, original, work).reason, Reason::cancelled);
  work.cancelled = nullptr;
  work.deadline = std::chrono::steady_clock::now();
  CHECK_EQ(verify(budget, original, work).reason, Reason::deadline);
  work = {};
  work.max_scan_bytes = 1;
  CHECK_EQ(verify(budget, original, work).reason, Reason::limit);
  CHECK_EQ(observe::calls, 0u);
  CHECK_EQ(budget.usage().bytes, 0u);
  work = {};
  cancelled = false;
  work.cancelled = &cancelled;
  observe::cancel_after_receive = &cancelled;
  CHECK_EQ(verify(budget, original, work).reason, Reason::cancelled);
  observe::cancel_after_receive = nullptr;
  work = {};
  observe::expire_after_send = &work;
  CHECK_EQ(verify(budget, original, work).reason, Reason::deadline);
  observe::expire_after_send = nullptr;
  CHECK_EQ(budget.usage().bytes, 0u);
  bad = original;
  auto overflow = rbsp(bad[1]).substr(0, 104) + std::string(33, '0') + '1';
  bad[1] = encoded(33, overflow);
  refusal(budget, bad, Reason::invalid_syntax, true);
  bad = original;
  bad[0] = {64, 1, 0, 0, 0, 0, 0, 0, 0, 0};
  refusal(budget, bad, Reason::invalid_syntax, true);
}

// Complete generic HEVC HRD syntax, deliberately outside broadcast's timing=0.
static Bytes hrd_vps(const Bytes &original, unsigned count) {
  auto bits = rbsp(original).substr(0, 128);
  bits += "0" + ue(0) + ue(0) + ue(0) + u(0, 6) + ue(count - 1);
  bits += std::string(count - 1, '1');
  bits += "1" + u(1001, 32) + u(60000, 32) + "0" + ue(count);
  for (unsigned i = 0; i < count; ++i)
    bits += ue(0) + (i ? "1" : "") + "001" + ue(0) + ue(0);
  bits += "01";
  return encoded(32, bits);
}

static void admission_and_cleanup() {
  const auto original = units(hevc_fixture::main);
  Budget budget;
  auto repeated = original;
  repeated.insert(repeated.begin(), 31, original[0]);
  refusal(budget, repeated, Reason::limit, true);
  auto hrd = original;
  hrd[0] = hrd_vps(original[0], 300);
  CHECK_EQ(stock(hrd), 0);
  refusal(budget, hrd, Reason::limit, true);
  Bytes oversized(32 * 1024 * 1024 + 1);
  observe::calls = 0;
  CHECK_EQ(verify_hevc_header_references(budget, oversized, AccessUnitExtent::complete).reason,
           Reason::limit);
  CHECK_EQ(observe::calls, 0u);
  auto large_extension = original;
  large_extension[0] = vps_with_extension_bits(original[0], std::string(2 * 1024 * 1024 * 8, '1'));
  refusal(budget, large_extension, Reason::limit, true);
  Limits small;
  small.index.bytes = 1024;
  Budget index_limited(small);
  refusal(index_limited, original, Reason::limit, true);
  small = {};
  small.samples.bytes = 1024;
  Budget sample_limited(small);
  refusal(sample_limited, original, Reason::limit, true);
  auto parent = std::make_shared<kirino::storage::RetainedBudget>(16 * 1024 * 1024);
  Budget shared({}, parent);
  auto old = verify(shared, original);
  CHECK_EQ(old.reason, Reason::acquired);
  observe::budget = &shared;
  {
    auto measured = verify(shared, original);
    CHECK_EQ(measured.reason, Reason::acquired);
  }
  CHECK_GT(observe::calls, 0u);
  std::cerr << "admission index=" << observe::index_bytes << " sample=" << observe::sample_bytes
            << " retained=" << shared.usage().bytes << "\n";
  const auto needed = observe::index_bytes + observe::sample_bytes - shared.usage().bytes;
  auto pressure =
      std::make_unique<kirino::storage::RetainedLease>(parent, parent->available() - needed + 1);
  const auto retained = parent->usage().bytes;
  refusal(shared, original, Reason::limit, true);
  CHECK_EQ(parent->usage().bytes, retained);
  pressure.reset();
  {
    auto retry = verify(shared, original);
    CHECK_EQ(retry.reason, Reason::acquired);
  }
  CHECK(old.references);
  observe::budget = nullptr;
  old = {};
  CHECK_EQ(parent->usage().bytes, 0u);
  for (unsigned failure = 1; failure <= 5; ++failure) {
    observe::fail = failure;
    refusal(budget, original, Reason::no_memory);
  }
  observe::fail = 0;
  allocation_failure::arm(4 * sizeof(HEVCHeaderFact));
  refusal(budget, original, Reason::no_memory);
  CHECK_GT(allocation_failure::match_count.load(), 0u);
  allocation_failure::arm(0);
  {
    auto retry = verify(budget, original);
    CHECK_EQ(retry.reason, Reason::acquired);
  }
  CHECK_EQ(budget.usage().bytes, 0u);
}

int main() {
  try {
    owned_result_type_contract();
    same_picture_controls();
    complete_owned_facts();
    malformed_and_reference_controls();
    unsupported_and_work_controls();
    admission_and_cleanup();
    std::cout << "PASS bounded HEVC initialization syntax, ownership, refusal and retry controls\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
