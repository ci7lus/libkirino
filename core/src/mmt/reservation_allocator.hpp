// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <memory>

namespace kirino::mmt {
class Reservation;

template <class T> struct ReservationAllocator {
  using value_type = T;
  std::shared_ptr<const Reservation> control_reservation;

  explicit ReservationAllocator(std::shared_ptr<const Reservation> value)
      : control_reservation(std::move(value)) {}

  template <class U>
  ReservationAllocator(const ReservationAllocator<U> &other)
      : control_reservation(other.control_reservation) {}

  T *allocate(size_t count) {
    if (count > 256 / sizeof(T))
      throw api::Error{KIRINO_LIMIT};
    return std::allocator<T>{}.allocate(count);
  }

  void deallocate(T *pointer, size_t count) noexcept {
    std::allocator<T>{}.deallocate(pointer, count);
  }

  template <class U> bool operator==(const ReservationAllocator<U> &other) const noexcept {
    return control_reservation == other.control_reservation;
  }
};
} // namespace kirino::mmt
