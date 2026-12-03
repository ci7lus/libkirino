// SPDX-License-Identifier: MPL-2.0
#include "../../support/check.hpp"
#include "../../support/mmt_fixture.hpp"
#include <aribtlv/allocation.hpp>
#include <aribtlv/demuxer.hpp>
#include <memory_resource>
#include <mutex>
#include <optional>

namespace {
struct Refused : std::bad_alloc {};

class TrackedResource final : public std::pmr::memory_resource {
  struct Header {
    void *base;
    size_t bytes;
  };

  const size_t maximum_;
  size_t bytes_ = 0, blocks_ = 0, peak_ = 0;
  mutable std::mutex mutex_;

  void *do_allocate(size_t bytes, size_t alignment) override {
    std::lock_guard lock(mutex_);
    alignment = std::max(alignment, alignof(Header));
    if (alignment > maximum_ || bytes > maximum_ - alignment ||
        sizeof(Header) > maximum_ - alignment - bytes)
      throw Refused{};
    const auto amount = bytes + alignment - 1 + sizeof(Header);
    if (amount > maximum_ - bytes_)
      throw Refused{};
    auto *base = ::operator new(amount);
    const auto pointer =
        (reinterpret_cast<uintptr_t>(base) + sizeof(Header) + alignment - 1) & ~(alignment - 1);
    new (reinterpret_cast<void *>(pointer - sizeof(Header))) Header{base, amount};
    bytes_ += amount;
    ++blocks_;
    peak_ = std::max(peak_, bytes_);
    return reinterpret_cast<void *>(pointer);
  }

  void do_deallocate(void *pointer, size_t, size_t) override {
    std::lock_guard lock(mutex_);
    const auto header = reinterpret_cast<const Header *>(pointer)[-1];
    bytes_ -= header.bytes;
    --blocks_;
    ::operator delete(header.base);
  }

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }

public:
  explicit TrackedResource(size_t maximum) : maximum_(maximum) {}

  ~TrackedResource() {
    if (bytes_ || blocks_)
      std::abort();
  }

  size_t bytes() const {
    std::lock_guard lock(mutex_);
    return bytes_;
  }

  size_t blocks() const {
    std::lock_guard lock(mutex_);
    return blocks_;
  }

  size_t peak() const {
    std::lock_guard lock(mutex_);
    return peak_;
  }
};

struct Sink final : aribtlv::Sink {
  size_t complete_sdt = 0;
  bool retain_service = false;
  std::optional<aribtlv::ServiceInfo> retained;
  aribtlv::Demuxer *nested = nullptr;
  std::shared_ptr<TrackedResource> nested_resource;
  const std::vector<uint8_t> *nested_wire = nullptr;
  size_t nested_bytes = 0;
  bool dispatched = false;

  void onService(const aribtlv::ServiceInfo &service) override {
    if (retain_service && !service.package_id.empty())
      retained = service;
    if (nested && !dispatched) {
      dispatched = true;
      nested->push(nested_wire->data(), nested_wire->size());
      nested_bytes = nested_resource->bytes();
    }
  }

  void onTrack(const aribtlv::TrackInfo &) override {}

  void onAccessUnit(aribtlv::AccessUnit &&) override {}

  void onError(const aribtlv::Error &) override {}

  void onMhSdtSnapshot(const aribtlv::MhSdtSnapshot &) override { ++complete_sdt; }
};

void constructor_is_admitted_before_allocating() {
  Sink sink;
  auto resource = std::make_shared<TrackedResource>(128 * 1024);
  {
    aribtlv::Demuxer parser(sink, {}, resource);
    CHECK_GT(resource->bytes(), 0u);
    CHECK_GT(resource->blocks(), 0u);
  }
  CHECK_EQ(resource->bytes(), 0u);
  CHECK_EQ(resource->blocks(), 0u);
  auto small = std::make_shared<TrackedResource>(512);
  bool refused = false;
  try {
    aribtlv::Demuxer parser(sink, {}, small);
  } catch (const Refused &) {
    refused = true;
  }
  CHECK(refused);
  CHECK_EQ(small->blocks(), 0u);
}

void incomplete_sdt_is_bounded_while_repeated_identity_is_reclaimed() {
  Sink sink;
  constexpr size_t maximum = 128 * 1024;
  auto resource = std::make_shared<TrackedResource>(maximum);
  {
    aribtlv::Limits limits;
    limits.max_contexts = limits.max_packet_states = 1;
    limits.collect_application_resources = false;
    aribtlv::Demuxer parser(sink, limits, resource);
    auto message = mmt_fixture::mh_sdt_message();
    message[5 + 7] = 1;
    size_t stable = 0;
    for (uint32_t sequence = 1; sequence <= 500; ++sequence) {
      auto packet = mmt_fixture::signalling_tlv(sequence, 0, message, 0x8004);
      parser.push(packet.data(), packet.size());
      if (sequence == 10)
        stable = resource->bytes();
      if (sequence > 10)
        CHECK_EQ(resource->bytes(), stable);
    }
    bool refused = false;
    size_t accepted = 0;
    for (uint32_t identity = 1; identity < 4000; ++identity) {
      message[5 + 3] = uint8_t(identity >> 8);
      message[5 + 4] = uint8_t(identity);
      auto packet = mmt_fixture::signalling_tlv(500 + identity, 0, message, 0x8004);
      try {
        parser.push(packet.data(), packet.size());
        ++accepted;
      } catch (const Refused &) {
        refused = true;
        break;
      }
    }
    CHECK_GT(accepted, 1u);
    CHECK(refused);
    CHECK_EQ(sink.complete_sdt, 0u);
    CHECK_LE(resource->peak(), maximum);
  }
  CHECK_EQ(resource->blocks(), 0u);
}

void retained_callback_values_keep_the_original_resource_alive() {
  Sink sink;
  sink.retain_service = true;
  std::weak_ptr<TrackedResource> lifetime;
  {
    auto resource = std::make_shared<TrackedResource>(256 * 1024);
    lifetime = resource;
    {
      aribtlv::Limits limits;
      limits.collect_application_resources = false;
      aribtlv::Demuxer parser(sink, limits, resource);
      auto wire = mmt_fixture::discovery_stream();
      parser.push(wire.data(), wire.size());
      std::fill(wire.begin(), wire.end(), 0);
    }
    CHECK(sink.retained);
    CHECK(!sink.retained->package_id.empty());
    CHECK_GT(resource->bytes(), 0u);
  }
  CHECK(!lifetime.expired());
  CHECK(!sink.retained->package_id.empty());
  sink.retained.reset();
  CHECK(lifetime.expired());
}

void nested_independent_instances_restore_their_resource() {
  auto left = std::make_shared<TrackedResource>(256 * 1024);
  auto right = std::make_shared<TrackedResource>(256 * 1024);
  Sink a, b;
  auto wire = mmt_fixture::discovery_stream();
  aribtlv::Limits limits;
  limits.collect_application_resources = false;
  auto second = std::make_unique<aribtlv::Demuxer>(b, limits, right);
  {
    aribtlv::Demuxer first(a, limits, left);
    a.nested = second.get();
    a.nested_wire = &wire;
    a.nested_resource = right;
    first.push(wire.data(), wire.size());
    CHECK(a.dispatched);
    CHECK_EQ(right->bytes(), a.nested_bytes);
  }
  CHECK_EQ(left->blocks(), 0u);
  CHECK_GT(right->blocks(), 0u);
  second.reset();
  CHECK_EQ(right->blocks(), 0u);
}

void moved_from_containers_can_allocate_again() {
  auto resource = std::make_shared<TrackedResource>(32768);
  {
    aribtlv::storage::Scope scope(resource);
    aribtlv::storage::Vector<uint8_t> original(200, 7);
    auto retained = std::move(original);
    original.clear();
    original.push_back(9);
    CHECK_EQ(retained.size(), 200u);
    CHECK_EQ(retained[199], 7);
    CHECK_EQ(original.size(), 1u);
    CHECK_EQ(original[0], 9);
    aribtlv::storage::Vector<uint8_t> assigned;
    assigned = std::move(original);
    original.clear();
    original.push_back(11);
    CHECK_EQ(assigned[0], 9);
    CHECK_EQ(original[0], 11);
  }
  CHECK_EQ(resource->blocks(), 0u);
}
} // namespace

int main() {
  try {
    constructor_is_admitted_before_allocating();
    incomplete_sdt_is_bounded_while_repeated_identity_is_reclaimed();
    retained_callback_values_keep_the_original_resource_alive();
    nested_independent_instances_restore_their_resource();
    moved_from_containers_can_allocate_again();
    std::cout << "PASS bounded MMT allocation and lifetime\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
