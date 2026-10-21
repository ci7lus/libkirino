// SPDX-License-Identifier: MPL-2.0
#include "detail/storage_cost.hpp"
#include "si_internal.hpp"
using kirino::storage::heap;
using namespace kirino::analysis;

Budget::Budget(const KirinoAnalysisConfig &c)
    : max_wire(c.max_bytes), max_parsed(c.max_parsed_bytes), max_storage(c.max_snapshot_bytes),
      max_handles(c.max_snapshots) {}

void Budget::add(Usage n) {
  std::lock_guard lock(mutex);
  if (n.wire > max_wire - used.wire || n.parsed > max_parsed - used.parsed ||
      n.storage > max_storage - used.storage || n.handles > max_handles - used.handles)
    throw Limit{};
  used.wire += n.wire;
  used.parsed += n.parsed;
  used.storage += n.storage;
  used.handles += n.handles;
}

void Budget::remove(Usage n) noexcept {
  std::lock_guard lock(mutex);
  used.wire -= n.wire;
  used.parsed -= n.parsed;
  used.storage -= n.storage;
  used.handles -= n.handles;
}

Usage Budget::usage() const {
  std::lock_guard lock(mutex);
  return used;
}

Reservation::Reservation(std::shared_ptr<Budget> b, Usage n) : budget(std::move(b)), charge(n) {
  budget->add(n);
}

Reservation::~Reservation() { budget->remove(charge); }

void SectionData::account(const std::shared_ptr<Budget> &budget) {
  size_t parsed_bytes =
      sizeof(SectionData) + 64 + std::visit([](const auto &v) { return heap(v); }, parsed);
  reservation = std::make_unique<Reservation>(
      budget, Usage{raw.capacity(), parsed_bytes, raw.capacity() + parsed_bytes, 0});
}

void Content::account(const std::shared_ptr<Budget> &budget) {
  size_t n = heap(owners) + heap(services) + heap(events);
  n += heap(component_storage) + heap(event_details) + heap(service_details);
  reservation = std::make_unique<Reservation>(budget, Usage{0, n, n + sizeof(Content) + 64, 0});
}

void Roster::account(const std::shared_ptr<Budget> &budget) {
  size_t n = heap(owners) + heap(sections) + heap(tables) + heap(programs);
  reservation = std::make_unique<Reservation>(budget, Usage{0, n, n + sizeof(Roster) + 64, 0});
}
