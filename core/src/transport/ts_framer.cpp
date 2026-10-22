// SPDX-License-Identifier: MPL-2.0
#include "ts_framer.hpp"
#include "api/status_boundary.hpp"
#include <algorithm>
#include <cstring>

namespace kirino::transport {
void TSFramer::pop(size_t n) {
  size_ -= n;
  std::memmove(bytes_.data(), bytes_.data() + n, size_);
  front_ += n;
}

void TSFramer::pump(bool eof, PacketSink &sink) {
  for (;;) {
    if (skip_) {
      auto n = std::min(skip_, size_);
      pop(n);
      skip_ -= n;
      if (skip_)
        return;
    }
    if (!size_)
      return;
    if (!stride_) {
      if (bytes_[0] != 0x47) {
        pop(1);
        continue;
      }
      for (size_t candidate : {188, 192, 204})
        if (size_ > 2 * candidate && bytes_[candidate] == 0x47 && bytes_[2 * candidate] == 0x47) {
          stride_ = candidate;
          break;
        }
      if (!stride_ && eof && size_ >= 188) {
        for (size_t candidate : {188, 192, 204})
          if (size_ > candidate && bytes_[candidate] == 0x47) {
            stride_ = candidate;
            break;
          }
        if (!stride_ && size_ < 376)
          stride_ = 188;
      }
      if (!stride_) {
        if (size_ < bytes_.size())
          return;
        pop(1);
        continue;
      }
    }
    if (size_ < 188)
      return;
    if (bytes_[0] != 0x47) {
      stride_ = 0;
      sink.gap(front_);
      continue;
    }
    std::array<uint8_t, 188> packet;
    std::copy_n(bytes_.begin(), 188, packet.begin());
    auto offset = front_;
    pop(188);
    skip_ = stride_ - 188;
    sink.packet(packet, offset, stride_);
  }
}

void TSFramer::feed(std::span<const uint8_t> input, uint64_t offset, bool eof, PacketSink &sink) {
  if (input.size() > UINT64_MAX - offset || (started_ && offset != next_))
    throw api::Error{KIRINO_INVALID_DATA};
  if (!started_) {
    front_ = next_ = offset;
    started_ = true;
  }
  while (!input.empty()) {
    auto n = std::min(input.size(), input_capacity());
    std::copy_n(input.begin(), n, bytes_.begin() + size_);
    size_ += n;
    next_ += n;
    input = input.subspan(n);
    pump(false, sink);
  }
  pump(eof, sink);
  if (eof)
    size_ = 0;
}
} // namespace kirino::transport
