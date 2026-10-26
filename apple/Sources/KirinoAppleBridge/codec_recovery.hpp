// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <kirino/types.h>
#include <limits>
#include <optional>

namespace kirino::apple {
enum class CodecOperation { receive, send, drain };
enum class CodecEvent { none, frame, packet, end, drain };

struct CodecCallResult {
  KirinoStatus status;
  std::chrono::nanoseconds elapsed{};
};

struct CodecStep {
  KirinoStatus status;
  CodecEvent event = CodecEvent::none;
};

class CodecRecovery {
  bool input_first_ = false, recovering_ = false;
  unsigned no_progress_calls_ = 0;
  uint64_t recovery_bytes_ = 0;
  std::chrono::nanoseconds active_time_{};
  static constexpr unsigned max_no_progress_codec_calls = 256;

  KirinoStatus observe(CodecOperation op, CodecCallResult result, uint64_t bytes,
                       uint64_t max_bytes, std::chrono::milliseconds max_time) {
    if (result.status != KIRINO_OK && result.status != KIRINO_AGAIN &&
        result.status != KIRINO_END && result.status != KIRINO_INVALID_DATA)
      return result.status;
    if (result.status == KIRINO_INVALID_DATA)
      recovering_ = true;
    if (recovering_) {
      recovery_bytes_ += std::min(bytes, UINT64_MAX - recovery_bytes_);
      if (result.elapsed > std::chrono::nanoseconds::zero())
        active_time_ += std::min(result.elapsed, std::chrono::nanoseconds::max() - active_time_);
    }
    const bool frame = op == CodecOperation::receive && result.status == KIRINO_OK;
    const bool consumed = op == CodecOperation::send && result.status != KIRINO_AGAIN;
    if (frame) {
      recovering_ = false;
      recovery_bytes_ = 0;
      active_time_ = {};
    }
    if (frame || consumed)
      no_progress_calls_ = 0;
    else if (recovering_ && (result.status == KIRINO_INVALID_DATA ||
                             (op != CodecOperation::receive && result.status == KIRINO_AGAIN)))
      ++no_progress_calls_;
    if (recovering_ && (no_progress_calls_ >= max_no_progress_codec_calls ||
                        recovery_bytes_ >= max_bytes || active_time_ >= max_time))
      return KIRINO_LIMIT;
    return result.status;
  }

public:
  bool drain_sent = false, ended = false;

  template <class Call>
  CodecStep advance(std::optional<uint64_t> packet_bytes, bool closed, uint64_t max_bytes,
                    std::chrono::milliseconds max_time, Call &&call) {
    if (!ended && !input_first_) {
      auto result = call(CodecOperation::receive);
      auto status = observe(CodecOperation::receive, result, 0, max_bytes, max_time);
      if (status == KIRINO_OK)
        return {status, CodecEvent::frame};
      if (status == KIRINO_END) {
        ended = true;
        return {status, CodecEvent::end};
      }
      if (result.status == KIRINO_INVALID_DATA)
        input_first_ = !drain_sent;
      if (status != KIRINO_AGAIN)
        return {status};
    }
    if (packet_bytes) {
      auto result = call(CodecOperation::send);
      if (result.status == KIRINO_CANCELLED)
        return {result.status};
      input_first_ = false;
      const bool consumed = result.status != KIRINO_AGAIN;
      auto status =
          observe(CodecOperation::send, result, consumed ? *packet_bytes : 0, max_bytes, max_time);
      return {status, consumed ? CodecEvent::packet : CodecEvent::none};
    }
    if (closed && !drain_sent) {
      auto result = call(CodecOperation::drain);
      if (result.status == KIRINO_CANCELLED)
        return {result.status};
      input_first_ = false;
      auto status = observe(CodecOperation::drain, result, 0, max_bytes, max_time);
      if (result.status == KIRINO_OK || result.status == KIRINO_END) {
        drain_sent = true;
        return {status == KIRINO_OK || status == KIRINO_END ? KIRINO_AGAIN : status,
                CodecEvent::drain};
      }
      if (status != KIRINO_AGAIN)
        return {status};
    }
    return {KIRINO_AGAIN};
  }
};
} // namespace kirino::apple
